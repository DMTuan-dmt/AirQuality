#include <Arduino.h>
#include <MQUnifiedsensor.h>
#include <Wire.h>
#include <Adafruit_Sensor.h>
#include <Adafruit_BME280.h>
#include <WiFi.h>
#include <NTPClient.h>
#include <WiFiUdp.h>
#include <SPI.h>
#include <SD.h>
#include <PubSubClient.h> // Thư viện MQTT

// --- CẤU HÌNH WIFI & NTP ---
const char* WIFI_SSID = "Duong Minh Tuan";
const char* WIFI_PASSWORD = "tuan1234";
WiFiUDP ntpUDP;
NTPClient timeClient(ntpUDP, "pool.ntp.org", 25200, 60000); 

// --- CẤU HÌNH MQTT BROKER ---
const char* mqtt_server = "broker.emqx.io"; // Server MQTT public miễn phí
WiFiClient espClient;
PubSubClient client(espClient);

// --- TÊN CÁC TOPIC MQTT (Kênh dữ liệu) ---
const char* topic_aqi = "tuan_iot/aqi";
const char* topic_pm25 = "tuan_iot/pm25";
const char* topic_temp = "tuan_iot/nhietdo";
const char* topic_hum = "tuan_iot/doam";
const char* topic_rs = "tuan_iot/rs_norm";

// --- CẤU HÌNH THẺ SD VÀ FILE ---
#define SD_CS_PIN 5
String dataFileName = ""; // Sẽ được tạo tự động trong setup()

// --- CẤU HÌNH CẢM BIẾN ---
Adafruit_BME280 bme; 
#define Board "ESP-32"
#define Pin 34
#define Voltage_Resolution 4.95
#define ADC_Bit_Resolution 12
#define Type "MQ-135"
MQUnifiedsensor MQ135(Board, Voltage_Resolution, ADC_Bit_Resolution, Pin, Type);
const float TEMP_CALIB = 24.62;    //Thông số môi trường tại thời điểm hiệu chuẩn
const float HUM_CALIB = 70.48;    //Thông số môi trường tại thời điểm hiệu chuẩn     

#define PMS_RX_PIN 16
#define PMS_TX_PIN 17
const int NUM_SAMPLES = 10;
int pm10_std_buffer[NUM_SAMPLES], pm25_std_buffer[NUM_SAMPLES], pm100_std_buffer[NUM_SAMPLES];
int sample_index = 0, sample_count = 0;
const float bp_pm25[] = {0, 25, 50, 80, 150, 250, 350, 500};
const float bp_pm10[] = {0, 50, 150, 250, 350, 420, 500, 600};
const float aqi_i[] = {0, 50, 100, 150, 200, 300, 400, 500};

// --- CÁC HÀM PHỤ TRỢ ---
void appendFile(fs::FS &fs, const char * path, const char * message){
    File file = fs.open(path, FILE_APPEND);
    if(file){ file.print(message); file.close(); }
}

float getDatasheetCorrection(float temp, float hum) {
  float temp_effect = -0.015 * (temp - TEMP_CALIB); 
  float hum_effect  = -0.005 * (hum - HUM_CALIB);  
  float cf = 1.0 + temp_effect + hum_effect;
  if (cf < 0.5) cf = 0.5; if (cf > 1.5) cf = 1.5;
  return cf;
}

int calculateVN_AQI(float concentration, const float* bp) {
  if (concentration < 0) return 0;
  if (concentration >= bp[7]) return 500; 
  for (int j = 0; j < 7; j++) {
    if (concentration >= bp[j] && concentration <= bp[j+1]) {
      return round(((aqi_i[j+1] - aqi_i[j]) / (bp[j+1] - bp[j])) * (concentration - bp[j]) + aqi_i[j]);
    }
  } return 0;
}

bool readPMSdata(Stream *s, int &pm10_std, int &pm25_std, int &pm100_std) {
  if (!s->available()) return false;
  if (s->peek() != 0x42) { s->read(); return false; }
  if (s->available() < 32) return false;
  uint8_t buffer[32]; s->readBytes(buffer, 32);
  uint16_t sum = 0; for (uint8_t i = 0; i < 30; i++) sum += buffer[i];
  uint16_t checksum = (buffer[30] << 8) | buffer[31];
  if (sum != checksum) return false;
  pm10_std = (buffer[4] << 8) | buffer[5];   
  pm25_std = (buffer[6] << 8) | buffer[7];   
  pm100_std = (buffer[8] << 8) | buffer[9];  
  return true;
}

// --- HÀM KẾT NỐI LẠI MQTT ---
void reconnectMQTT() {
  // Lặp lại cho đến khi kết nối thành công
  while (!client.connected()) {
    Serial.print("Dang ket noi MQTT...");
    // Tạo client ID ngẫu nhiên để không bị trùng
    String clientId = "ESP32Client-";
    clientId += String(random(0xffff), HEX);
    
    if (client.connect(clientId.c_str())) {
      Serial.println(" Da ket noi MQTT!");
    } else {
      Serial.print(" That bai, ma loi=");
      Serial.print(client.state());
      Serial.println(" Thu lai sau 5 giay");
      delay(5000);
    }
  }
}

void setup() {
  Serial.begin(115200);
  
  // 1. Khởi tạo WiFi
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  while (WiFi.status() != WL_CONNECTED) { delay(500); Serial.print("."); }
  Serial.println("\nWiFi OK!");

  // 2. Cài đặt MQTT Server
  client.setServer(mqtt_server, 1883);

  // 3. Khởi tạo NTP và ÉP lấy thời gian thực để tạo tên File
  timeClient.begin();
  Serial.print("Dang dong bo thoi gian NTP");
  while(!timeClient.update()) {
    timeClient.forceUpdate();
    delay(500);
    Serial.print(".");
  }
  Serial.println("\nDong bo thoi gian thanh cong!");

  // --- LOGIC TẠO TÊN FILE THEO NGÀY THÁNG NĂM ---
  time_t epochTime = timeClient.getEpochTime();
  struct tm *ptm = gmtime ((time_t *)&epochTime);
  int currentDay = ptm->tm_mday;
  int currentMonth = ptm->tm_mon+1;
  int currentYear = ptm->tm_year+1900;
  
  // Nối chuỗi tạo tên file: "/Du_lieu_do_30_4_2026.csv"
  dataFileName = "/Du_lieu_do_" + String(currentDay) + "_" + String(currentMonth) + "_" + String(currentYear) + ".csv";
  Serial.println("Ten file hien tai: " + dataFileName);

  // 4. Khởi tạo SD Card
  delay(1000); 
  if(!SD.begin(SD_CS_PIN)){
    Serial.println("Loi: Khong tim thay the MicroSD.");
    while(1) delay(10);
  }
  
  // Tạo file mới hoặc ghi tiếp
  File file = SD.open(dataFileName);
  if(!file) {
    appendFile(SD, dataFileName.c_str(), "ThoiGian,PM1.0,PM2.5,PM10,NhietDo,DoAm,ApSuat,Rs_Norm,VN_AQI\n");
  } else { file.close(); }

  // 5. Khởi tạo Cảm biến
  Serial2.begin(9600, SERIAL_8N1, PMS_RX_PIN, PMS_TX_PIN);
  Wire.begin(21, 22);
  bme.begin(0x76, &Wire);
  MQ135.setRegressionMethod(1); MQ135.init(); MQ135.setRL(30); 
}

void loop() {
  // Duy trì kết nối MQTT
  if (!client.connected()) {
    reconnectMQTT();
  }
  client.loop(); // Lắng nghe các gói tin MQTT đến/đi
  
  timeClient.update();
  int raw_pm10 = 0, raw_pm25 = 0, raw_pm100 = 0;

  if (readPMSdata(&Serial2, raw_pm10, raw_pm25, raw_pm100)) {
    String timeStamp = timeClient.getFormattedTime();

    pm10_std_buffer[sample_index] = raw_pm10;
    pm25_std_buffer[sample_index] = raw_pm25;
    pm100_std_buffer[sample_index] = raw_pm100;
    sample_index = (sample_index + 1) % NUM_SAMPLES;
    if (sample_count < NUM_SAMPLES) sample_count++;

    long sum10 = 0, sum25 = 0, sum100 = 0;
    for (int i = 0; i < sample_count; i++) {
      sum10 += pm10_std_buffer[i]; sum25 += pm25_std_buffer[i]; sum100 += pm100_std_buffer[i];
    }
    float avg_pm10 = (float)sum10 / sample_count;
    float avg_pm25 = (float)sum25 / sample_count;
    float avg_pm100 = (float)sum100 / sample_count;

    int aqi_pm25 = calculateVN_AQI(avg_pm25, bp_pm25);
    int aqi_pm10 = calculateVN_AQI(avg_pm100, bp_pm10);
    int vn_aqi_total = max(aqi_pm25, aqi_pm10);

    float t = bme.readTemperature();
    float h = bme.readHumidity();
    float p = bme.readPressure() / 100.0F;

    MQ135.update();
    float cf = getDatasheetCorrection(t, h);
    float rs_normalized = MQ135.getRS() / cf;

    // --- 1. GHI VÀO THẺ SD ---
    String dataString = timeStamp + "," + String(avg_pm10, 1) + "," + String(avg_pm25, 1) + "," + 
                        String(avg_pm100, 1) + "," + String(t, 2) + "," + String(h, 2) + "," + 
                        String(p, 2) + "," + String(rs_normalized, 3) + "," + String(vn_aqi_total);
    dataString += "\n";
    appendFile(SD, dataFileName.c_str(), dataString.c_str());

    // --- 2. ĐẨY DỮ LIỆU LÊN SERVER MQTT ---
    // Sử dụng hàm client.publish(topic, payload)
    client.publish(topic_aqi, String(vn_aqi_total).c_str());
    client.publish(topic_pm25, String(avg_pm25, 1).c_str());
    client.publish(topic_temp, String(t, 2).c_str());
    client.publish(topic_hum, String(h, 2).c_str());
    client.publish(topic_rs, String(rs_normalized, 3).c_str());
    
    Serial.println("Da day du lieu len MQTT & SD: " + timeStamp);
  }
}
