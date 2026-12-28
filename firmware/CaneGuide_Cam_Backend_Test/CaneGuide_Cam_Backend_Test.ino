#include <Arduino.h>
#include <limits.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <esp_camera.h>
#include <esp_system.h>

#include "secrets.h"

// Verified ESP32-S3 + OV2640 wiring supplied for this prototype.
static constexpr int CAM_XCLK = 15;
static constexpr int CAM_SDA = 4;
static constexpr int CAM_SCL = 5;
static constexpr int CAM_Y9 = 16;
static constexpr int CAM_Y8 = 17;
static constexpr int CAM_Y7 = 18;
static constexpr int CAM_Y6 = 12;
static constexpr int CAM_Y5 = 10;
static constexpr int CAM_Y4 = 8;
static constexpr int CAM_Y3 = 9;
static constexpr int CAM_Y2 = 11;
static constexpr int CAM_VSYNC = 6;
static constexpr int CAM_HREF = 7;
static constexpr int CAM_PCLK = 13;
static constexpr int CAM_PWDN = -1;
static constexpr int CAM_RESET = -1;

static constexpr char DEVICE_ID[] = "esp32-s3-proto-01";
static constexpr char UTC_CAPTURE_TIME[] = "2026-12-12T21:30:00Z";
static constexpr char TEXT_OVERRIDE[] = "Önümde ne var?";

// HTTPClient streams this multipart body directly; the JPEG is never copied
// into a second, full-size request buffer.
class MultipartStream final : public Stream {
 public:
  MultipartStream(const String& prefix, const uint8_t* jpeg, size_t jpegLength,
                  const String& suffix)
      : prefix_(prefix), jpeg_(jpeg), jpegLength_(jpegLength), suffix_(suffix), position_(0) {}

  size_t contentLength() const {
    return prefix_.length() + jpegLength_ + suffix_.length();
  }

  int available() override {
    const size_t left = contentLength() - position_;
    return left > static_cast<size_t>(INT_MAX) ? INT_MAX : static_cast<int>(left);
  }

  int read() override {
    uint8_t value = 0;
    return readBytes(&value, 1) == 1 ? value : -1;
  }

  int peek() override {
    if (position_ >= contentLength()) return -1;
    return byteAt(position_);
  }

  size_t readBytes(uint8_t* destination, size_t length) override {
    size_t count = 0;
    while (count < length && position_ < contentLength()) {
      destination[count++] = byteAt(position_++);
    }
    return count;
  }

  size_t write(uint8_t) override { return 0; }

 private:
  uint8_t byteAt(size_t index) const {
    if (index < prefix_.length()) return static_cast<uint8_t>(prefix_[index]);
    index -= prefix_.length();
    if (index < jpegLength_) return jpeg_[index];
    index -= jpegLength_;
    return static_cast<uint8_t>(suffix_[index]);
  }

  String prefix_;
  const uint8_t* jpeg_;
  size_t jpegLength_;
  String suffix_;
  size_t position_;
};

String normalizedBaseUrl() {
  String base = SERVER_BASE_URL;
  while (base.endsWith("/")) base.remove(base.length() - 1);
  return base;
}

String makeRequestId() {
  const uint64_t mac = ESP.getEfuseMac();
  char id[48];
  snprintf(id, sizeof(id), "esp32-%04X%08X-%lu",
           static_cast<uint16_t>(mac >> 32), static_cast<uint32_t>(mac),
           static_cast<unsigned long>(millis()));
  return String(id);
}

bool connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return true;

  Serial.printf("Wi-Fi baglaniyor: %s\n", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  const unsigned long startedAt = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - startedAt < 30000UL) {
    delay(400);
    Serial.print('.');
  }
  Serial.println();

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("Wi-Fi baglantisi kurulamadi.");
    return false;
  }
  Serial.print("Wi-Fi baglandi, IP: ");
  Serial.println(WiFi.localIP());
  return true;
}

bool initializeCamera() {
  camera_config_t config = {};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer = LEDC_TIMER_0;
  config.pin_d0 = CAM_Y2;
  config.pin_d1 = CAM_Y3;
  config.pin_d2 = CAM_Y4;
  config.pin_d3 = CAM_Y5;
  config.pin_d4 = CAM_Y6;
  config.pin_d5 = CAM_Y7;
  config.pin_d6 = CAM_Y8;
  config.pin_d7 = CAM_Y9;
  config.pin_xclk = CAM_XCLK;
  config.pin_pclk = CAM_PCLK;
  config.pin_vsync = CAM_VSYNC;
  config.pin_href = CAM_HREF;
  config.pin_sccb_sda = CAM_SDA;
  config.pin_sccb_scl = CAM_SCL;
  config.pin_pwdn = CAM_PWDN;
  config.pin_reset = CAM_RESET;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG;
  config.frame_size = FRAMESIZE_VGA;
  config.jpeg_quality = 12;
  config.fb_count = 1;
  config.grab_mode = CAMERA_GRAB_WHEN_EMPTY;
  config.fb_location = CAMERA_FB_IN_PSRAM;

  const esp_err_t error = esp_camera_init(&config);
  if (error != ESP_OK) {
    Serial.printf("Kamera baslatilamadi: 0x%x\n", error);
    return false;
  }

  sensor_t *s = esp_camera_sensor_get();
  if (s != nullptr) {
    s->set_vflip(s, 1);
    s->set_hmirror(s, 1);
    s->set_brightness(s, 1);
    s->set_ae_level(s, 1);
  } else {
    Serial.println("Kamera sensor ayarlari alinamadi.");
  }

  Serial.println("OV2640 kamera hazir (VGA/JPEG/PSRAM).");
  return true;
}

camera_fb_t* captureSettledFrame() {
  // Two warm-up frames let the OV2640 exposure settle; use the third frame.
  for (int frameNumber = 1; frameNumber <= 3; ++frameNumber) {
    camera_fb_t* frame = esp_camera_fb_get();
    if (frame == nullptr) {
      Serial.printf("Kare %d yakalanamadi.\n", frameNumber);
      return nullptr;
    }
    if (frameNumber < 3) {
      esp_camera_fb_return(frame);
      delay(150);
    } else {
      return frame;
    }
  }
  return nullptr;
}

String multipartPrefix(const String& boundary, const String& requestId) {
  String body;
  body.reserve(512);
  body += "--" + boundary + "\r\n";
  body += "Content-Disposition: form-data; name=\"device_id\"\r\n\r\n";
  body += DEVICE_ID;
  body += "\r\n--" + boundary + "\r\n";
  body += "Content-Disposition: form-data; name=\"request_id\"\r\n\r\n";
  body += requestId;
  body += "\r\n--" + boundary + "\r\n";
  body += "Content-Disposition: form-data; name=\"utc_capture_time\"\r\n\r\n";
  body += UTC_CAPTURE_TIME;
  body += "\r\n--" + boundary + "\r\n";
  body += "Content-Disposition: form-data; name=\"text_override\"\r\n\r\n";
  body += TEXT_OVERRIDE;
  body += "\r\n--" + boundary + "\r\n";
  body += "Content-Disposition: form-data; name=\"image\"; filename=\"frame.jpg\"\r\n";
  body += "Content-Type: image/jpeg\r\n\r\n";
  return body;
}

void postPlayedStatus(const String& requestId) {
  HTTPClient http;
  const String url = normalizedBaseUrl() + "/v1/status";
  if (!http.begin(url)) {
    Serial.println("Status ACK icin HTTP baglantisi baslatilamadi.");
    return;
  }
  http.setTimeout(20000);
  http.addHeader("Content-Type", "application/json");

  String json = "{\"request_id\":\"" + requestId +
                "\",\"state\":\"played\",\"error_code\":null}";
  const int statusCode = http.POST(json);
  Serial.printf("Status ACK HTTP: %d\n", statusCode);
  if (statusCode > 0) {
    Serial.println("Status ACK yaniti:");
    Serial.println(http.getString());
  } else {
    Serial.printf("Status ACK istegi basarisiz: %s\n", http.errorToString(statusCode).c_str());
  }
  http.end();
}

void captureAndSend() {
  if (!connectWiFi()) return;

  camera_fb_t* frame = captureSettledFrame();
  if (frame == nullptr) return;

  const String requestId = makeRequestId();
  const String boundary = "----CaneGuideBoundary" + String(static_cast<unsigned long>(millis()));
  const String prefix = multipartPrefix(boundary, requestId);
  const String suffix = "\r\n--" + boundary + "--\r\n";
  MultipartStream multipart(prefix, frame->buf, frame->len, suffix);

  HTTPClient http;
  const String url = normalizedBaseUrl() + "/v1/query";
  if (!http.begin(url)) {
    Serial.println("Query icin HTTP baglantisi baslatilamadi.");
    esp_camera_fb_return(frame);
    return;
  }
  http.setTimeout(45000);
  http.setReuse(false);
  http.addHeader("X-Device-Token", DEVICE_TOKEN);
  http.addHeader("Content-Type", "multipart/form-data; boundary=" + boundary);

  Serial.printf("JPEG gonderiliyor: request_id=%s, boyut=%u byte\n",
                requestId.c_str(), static_cast<unsigned int>(frame->len));
  const int statusCode = http.sendRequest(
      "POST", &multipart, multipart.contentLength());
  Serial.printf("Query HTTP: %d\n", statusCode);
  String responseBody;
  if (statusCode > 0) {
    responseBody = http.getString();
    Serial.println("Query JSON yaniti:");
    Serial.println(responseBody);
  } else {
    Serial.printf("Query istegi basarisiz: %s\n", http.errorToString(statusCode).c_str());
  }
  http.end();
  esp_camera_fb_return(frame);

  if (statusCode == HTTP_CODE_OK) {
    // The full API JSON above includes answer_text and audio_url.
    postPlayedStatus(requestId);
  }
}

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\nCaneGuide Cam Backend Test basliyor.");

  const bool wifiReady = connectWiFi();
  if (!initializeCamera()) return;

  if (wifiReady) {
    // One initial test request after Wi-Fi and camera initialization.
    captureAndSend();
  } else {
    Serial.println("Wi-Fi baglanamadi; Seri Monitor'den 't' ile tekrar deneyin.");
  }
  Serial.println("Hazir. Yeni tek kare icin Seri Monitor'e 't' gonderin.");
}

void loop() {
  while (Serial.available() > 0) {
    const char command = static_cast<char>(Serial.read());
    if (command == 't' || command == 'T') {
      captureAndSend();
      Serial.println("Hazir. Yeni tek kare icin 't' gonderin.");
    }
  }
  delay(10);
}
