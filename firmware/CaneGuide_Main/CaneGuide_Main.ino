#include <Arduino.h>
#include <limits.h>
#include <string.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <esp_camera.h>
#include <esp_heap_caps.h>
#include <time.h>

#include "config.h"
#include "secrets.h"

#ifndef MIC_DIGITAL_GAIN
#define MIC_DIGITAL_GAIN 8.0f
#endif

#if ENABLE_VL53L0X || ENABLE_OLED
#include <Wire.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#endif

#if ENABLE_VL53L0X
#include <Adafruit_VL53L0X.h>
#endif

#if ENABLE_OLED
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#endif

#if ENABLE_MIC_IN || ENABLE_AUDIO_OUT
#include <driver/i2s.h>
#include <math.h>
#endif

enum class DeviceState : uint8_t { IDLE, RECORDING, UPLOADING, PLAYING };

static volatile DeviceState g_state = DeviceState::IDLE;
static volatile bool g_serverOffline = true;
static volatile uint16_t g_distanceMm = 0xFFFF;
static bool g_cameraReady = false;
static bool g_micReady = false;
static bool g_audioOutReady = false;
static String g_lastRequestId;

#if ENABLE_VL53L0X || ENABLE_OLED
static SemaphoreHandle_t g_i2cMutex = nullptr;
#endif

#if ENABLE_VL53L0X
static Adafruit_VL53L0X g_tof;
static volatile bool g_obstacleActive = false;
static TaskHandle_t g_safetyTaskHandle = nullptr;
#endif

#if ENABLE_OLED
static Adafruit_SSD1306 g_display(128, 64, &Wire, -1);
static TaskHandle_t g_oledTaskHandle = nullptr;
#endif

#if ENABLE_MIC_IN
static uint8_t* g_recordBuffer = nullptr;  // Allocated in PSRAM, including WAV header.
static int32_t* g_rawStereoBuffer = nullptr;  // Post-warm-up, interleaved I2S_NUM_0 frames in PSRAM.
static size_t g_recordLength = 44;
static size_t g_framesDiscarded = 0;
static size_t g_framesWritten = 0;
static size_t g_rawFrameCount = 0;
static int g_chosenSlot = -1;
static uint32_t g_recordStartedAt = 0;
static uint32_t g_serialRecordDeadline = 0;
static bool g_recordStartedByButton = false;
static const char* g_recordTrigger = "unknown";
static int g_recordStartButtonLevel = -1;
static constexpr size_t MIC_WARMUP_FRAMES = AUDIO_SAMPLE_RATE * 200UL / 1000UL;
static constexpr size_t MAX_CAPTURE_FRAMES = AUDIO_SAMPLE_RATE * MAX_RECORD_MS / 1000UL;
static constexpr size_t MAX_RAW_STEREO_BYTES = MAX_CAPTURE_FRAMES * 2 * sizeof(int32_t);
#endif

class MultipartBodyStream final : public Stream {
 public:
  MultipartBodyStream(const String& prefix, const uint8_t* audio, size_t audioLength,
                      const String& afterAudio, const uint8_t* image, size_t imageLength,
                      const String& suffix)
      : prefix_(prefix), audio_(audio), audioLength_(audioLength), afterAudio_(afterAudio),
        image_(image), imageLength_(imageLength), suffix_(suffix), position_(0) {}

  size_t contentLength() const {
    return prefix_.length() + audioLength_ + afterAudio_.length() + imageLength_ + suffix_.length();
  }
  int available() override {
    const size_t remaining = contentLength() - position_;
    return remaining > static_cast<size_t>(INT_MAX) ? INT_MAX : static_cast<int>(remaining);
  }
  int read() override {
    uint8_t value = 0;
    return readBytes(&value, 1) == 1 ? value : -1;
  }
  int peek() override { return position_ < contentLength() ? byteAt(position_) : -1; }
  size_t readBytes(uint8_t* buffer, size_t length) override {
    size_t count = 0;
    while (count < length && position_ < contentLength()) buffer[count++] = byteAt(position_++);
    return count;
  }
  size_t write(uint8_t) override { return 0; }

 private:
  uint8_t byteAt(size_t index) const {
    if (index < prefix_.length()) return static_cast<uint8_t>(prefix_[index]);
    index -= prefix_.length();
    if (index < audioLength_) return audio_[index];
    index -= audioLength_;
    if (index < afterAudio_.length()) return static_cast<uint8_t>(afterAudio_[index]);
    index -= afterAudio_.length();
    if (index < imageLength_) return image_[index];
    index -= imageLength_;
    return static_cast<uint8_t>(suffix_[index]);
  }

  String prefix_;
  const uint8_t* audio_;
  size_t audioLength_;
  String afterAudio_;
  const uint8_t* image_;
  size_t imageLength_;
  String suffix_;
  size_t position_;
};

static String baseUrl() {
  String value = SERVER_BASE_URL;
  while (value.endsWith("/")) value.remove(value.length() - 1);
  return value;
}

static const char* stateLabel(DeviceState state) {
  switch (state) {
    case DeviceState::RECORDING: return "DINLIYOR";
    case DeviceState::UPLOADING: return "ISLENIYOR";
    case DeviceState::PLAYING: return "KONUSUYOR";
    case DeviceState::IDLE: default: return "HAZIR";
  }
}

static String makeRequestId() {
  const uint64_t mac = ESP.getEfuseMac();
  char id[48];
  snprintf(id, sizeof(id), "esp32-%04X%08X-%lu",
           static_cast<uint16_t>(mac >> 32), static_cast<uint32_t>(mac),
           static_cast<unsigned long>(millis()));
  return String(id);
}

static String captureUtcTime() {
  const time_t now = time(nullptr);
  if (now < 1700000000) return "2026-12-13T00:00:00Z";
  struct tm utc;
  gmtime_r(&now, &utc);
  char text[25];
  strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%SZ", &utc);
  return String(text);
}

static bool connectWiFi(uint32_t timeoutMs = WIFI_CONNECT_TIMEOUT_MS) {
  if (WiFi.status() == WL_CONNECTED) return true;
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  const uint32_t started = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - started < timeoutMs) {
    delay(100);
  }
  return WiFi.status() == WL_CONNECTED;
}

static bool initializeCamera() {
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
  sensor_t* sensor = esp_camera_sensor_get();
  if (sensor != nullptr) {
    sensor->set_vflip(sensor, 1);
    sensor->set_hmirror(sensor, 1);
    sensor->set_brightness(sensor, 1);
    sensor->set_ae_level(sensor, 1);
  }
  return true;
}

#if ENABLE_VL53L0X
static void safetyTask(void*) {
  bool alarmLatched = false;
  uint32_t lastPoll = 0;
  uint32_t lastDistanceLogAt = 0;
  uint16_t lastLoggedDistanceMm = 0;
  bool hasLoggedDistance = false;
  uint32_t pulseCycleStart = millis();
#if ENABLE_MOTOR
  bool motorOutputHigh = false;
  uint16_t currentDistanceMm = 0;
#endif
  for (;;) {
    const uint32_t now = millis();
    if (now - lastPoll >= DISTANCE_POLL_MS) {
      lastPoll = now;
      VL53L0X_RangingMeasurementData_t measurement;
      bool measurementValid = false;
      if (g_i2cMutex == nullptr || xSemaphoreTake(g_i2cMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        g_tof.rangingTest(&measurement, false);
        measurementValid = measurement.RangeStatus == 0;
        if (g_i2cMutex != nullptr) xSemaphoreGive(g_i2cMutex);
      }
      if (measurementValid) {
        const uint16_t distanceMm = measurement.RangeMilliMeter;
        g_distanceMm = distanceMm;
#if ENABLE_MOTOR
        currentDistanceMm = distanceMm;
#endif
        const uint16_t difference = distanceMm > lastLoggedDistanceMm
                                        ? distanceMm - lastLoggedDistanceMm
                                        : lastLoggedDistanceMm - distanceMm;
        if (!hasLoggedDistance || now - lastDistanceLogAt >= 1000 || difference >= 20) {
          Serial.printf("VL53L0X mesafe: %u mm\n", distanceMm);
          lastLoggedDistanceMm = distanceMm;
          lastDistanceLogAt = now;
          hasLoggedDistance = true;
        }
        if (!alarmLatched && measurement.RangeMilliMeter < OBSTACLE_NEAR_MM) alarmLatched = true;
        if (alarmLatched && measurement.RangeMilliMeter > OBSTACLE_CLEAR_MM) alarmLatched = false;
      } else {
        // A failed range read must never leave a previous obstacle pulse latched.
        alarmLatched = false;
        pulseCycleStart = now;
      }
      g_obstacleActive = alarmLatched;
    }

#if ENABLE_MOTOR
    if (alarmLatched) {
      const uint32_t phase = (now - pulseCycleStart) % (MOTOR_ON_MS + MOTOR_OFF_MS);
      const bool shouldBeHigh = phase < MOTOR_ON_MS;
      digitalWrite(MOTOR_PIN, shouldBeHigh ? HIGH : LOW);
      if (shouldBeHigh != motorOutputHigh) {
        if (shouldBeHigh) Serial.printf("Motor: AKTIF (mesafe=%u mm)\n", currentDistanceMm);
        else Serial.println("Motor: DURDU");
        motorOutputHigh = shouldBeHigh;
      }
    } else {
      digitalWrite(MOTOR_PIN, LOW);
      if (motorOutputHigh) Serial.println("Motor: DURDU");
      motorOutputHigh = false;
      pulseCycleStart = now;
    }
#endif
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}
#endif

#if ENABLE_OLED
static void oledTask(void*) {
  for (;;) {
    const DeviceState state = g_state;
    const bool offline = WiFi.status() != WL_CONNECTED || g_serverOffline;
    if (g_i2cMutex == nullptr || xSemaphoreTake(g_i2cMutex, pdMS_TO_TICKS(30)) == pdTRUE) {
      g_display.clearDisplay();
      g_display.setTextColor(SSD1306_WHITE);
      g_display.setTextSize(1);
      g_display.setCursor(0, 0);
      g_display.print("CaneGuide  ");
      g_display.println(offline ? "CEVRIMDISI" : "ONLINE");
      g_display.print("Durum: ");
      g_display.println(stateLabel(state));
      g_display.print("Mesafe: ");
      const uint16_t distance = g_distanceMm;
      if (distance == 0xFFFF) g_display.println("--- mm");
      else {
        g_display.print(distance);
        g_display.println(" mm");
      }
      g_display.print("Wi-Fi: ");
      g_display.println(WiFi.status() == WL_CONNECTED ? "BAGLI" : "YOK");
      g_display.display();
      if (g_i2cMutex != nullptr) xSemaphoreGive(g_i2cMutex);
    }
    vTaskDelay(pdMS_TO_TICKS(300));
  }
}
#endif

#if ENABLE_MIC_IN
static bool initializeMicrophone() {
  if (!psramFound()) {
    Serial.println("Mikrofon kaydi icin PSRAM bulunamadi.");
    return false;
  }
  i2s_config_t config = {};
  config.mode = static_cast<i2s_mode_t>(I2S_MODE_MASTER | I2S_MODE_RX);
  config.sample_rate = AUDIO_SAMPLE_RATE;
  config.bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT;  // INMP441 delivers 24-bit samples in 32-bit slots.
  config.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;
  config.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  config.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  config.dma_buf_count = 8;
  config.dma_buf_len = 256;
  config.use_apll = false;
  config.tx_desc_auto_clear = false;
  config.fixed_mclk = 0;
  if (i2s_driver_install(I2S_NUM_0, &config, 0, nullptr) != ESP_OK) return false;

  i2s_pin_config_t pins = {};
  pins.bck_io_num = I2S_IN_SCK;
  pins.ws_io_num = I2S_IN_WS;
  pins.data_out_num = I2S_PIN_NO_CHANGE;
  pins.data_in_num = I2S_IN_SD;
  if (i2s_set_pin(I2S_NUM_0, &pins) != ESP_OK) return false;
  i2s_zero_dma_buffer(I2S_NUM_0);
  return true;
}

static void writeLe16(uint8_t* target, uint16_t value) {
  target[0] = static_cast<uint8_t>(value);
  target[1] = static_cast<uint8_t>(value >> 8);
}
static void writeLe32(uint8_t* target, uint32_t value) {
  target[0] = static_cast<uint8_t>(value);
  target[1] = static_cast<uint8_t>(value >> 8);
  target[2] = static_cast<uint8_t>(value >> 16);
  target[3] = static_cast<uint8_t>(value >> 24);
}

static void finalizeWaveHeader() {
  const uint32_t dataBytes = static_cast<uint32_t>((g_recordLength - 44) & ~static_cast<size_t>(1));
  g_recordLength = 44 + dataBytes;
  memcpy(g_recordBuffer, "RIFF", 4);
  writeLe32(g_recordBuffer + 4, 36 + dataBytes);
  memcpy(g_recordBuffer + 8, "WAVEfmt ", 8);
  writeLe32(g_recordBuffer + 16, 16);
  writeLe16(g_recordBuffer + 20, 1);
  writeLe16(g_recordBuffer + 22, 1);
  writeLe32(g_recordBuffer + 24, AUDIO_SAMPLE_RATE);
  writeLe32(g_recordBuffer + 28, AUDIO_SAMPLE_RATE * AUDIO_BYTES_PER_SAMPLE);
  writeLe16(g_recordBuffer + 32, AUDIO_BYTES_PER_SAMPLE);
  writeLe16(g_recordBuffer + 34, 16);
  memcpy(g_recordBuffer + 36, "data", 4);
  writeLe32(g_recordBuffer + 40, dataBytes);
}

static int currentButtonLevel() {
#if ENABLE_BUTTON
  return digitalRead(BUTTON_PIN);
#else
  return -1;
#endif
}

static bool startRecording(bool buttonHeld) {
  if (!g_micReady) {
    Serial.println("Mikrofon hazir degil; sorgu gonderilmedi.");
    return false;
  }
  if (g_recordBuffer == nullptr) {
    g_recordBuffer = static_cast<uint8_t*>(heap_caps_malloc(MAX_WAV_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  }
  if (g_recordBuffer == nullptr) {
    Serial.println("PSRAM ses tamponu ayrilamadi.");
    return false;
  }
  if (g_rawStereoBuffer == nullptr) {
    g_rawStereoBuffer = static_cast<int32_t*>(
        heap_caps_malloc(MAX_RAW_STEREO_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  }
  if (g_rawStereoBuffer == nullptr) {
    Serial.println("PSRAM mikrofon tamponu ayrilamadi.");
    return false;
  }
  g_recordLength = 44;
  g_framesDiscarded = 0;
  g_framesWritten = 0;
  g_rawFrameCount = 0;
  g_chosenSlot = -1;
  g_recordStartedAt = millis();
  g_recordStartedByButton = buttonHeld;
  g_recordTrigger = buttonHeld ? "button" : "serial";
  g_recordStartButtonLevel = currentButtonLevel();
  g_serialRecordDeadline = buttonHeld ? 0 : g_recordStartedAt + SERIAL_RECORD_MS;
  i2s_zero_dma_buffer(I2S_NUM_0);
  g_state = DeviceState::RECORDING;
  Serial.printf("record_start trigger=%s start_btn_level=%d\n",
                g_recordTrigger, g_recordStartButtonLevel);
  return true;
}

static bool appendMicrophoneSamples() {
  int32_t input[512];  // Up to 256 interleaved left/right 32-bit frames.
  size_t bytesRead = 0;
  const esp_err_t result = i2s_read(
      I2S_NUM_0, input, sizeof(input), &bytesRead, pdMS_TO_TICKS(50));
  if (bytesRead == 0) return result == ESP_OK || result == ESP_ERR_TIMEOUT;
  if (result != ESP_OK) return false;

  // Process complete RIGHT_LEFT stereo frames only; never reuse stale words.
  const size_t frameCount = bytesRead / (2 * sizeof(int32_t));
  if (frameCount == 0) return true;

  size_t frameOffset = 0;
  const size_t warmupRemaining = MIC_WARMUP_FRAMES - min(g_framesDiscarded, MIC_WARMUP_FRAMES);
  const size_t discardNow = min(frameCount, warmupRemaining);
  g_framesDiscarded += discardNow;
  frameOffset += discardNow;

  const size_t framesAvailable = frameCount - frameOffset;
  const size_t framesToStore = min(framesAvailable, MAX_CAPTURE_FRAMES - g_rawFrameCount);
  if (framesToStore > 0) {
    memcpy(g_rawStereoBuffer + (g_rawFrameCount * 2), input + (frameOffset * 2),
           framesToStore * 2 * sizeof(int32_t));
    g_rawFrameCount += framesToStore;
  }
  return true;
}

static void processCapturedFrames() {
  g_framesWritten = g_rawFrameCount;
  g_recordLength = 44;
  float previousX[2] = {0.0f, 0.0f};
  float previousY[2] = {0.0f, 0.0f};
  double dcSum[2] = {0.0, 0.0};
  double hpfSquareSum[2] = {0.0, 0.0};
  float hpfPeak[2] = {0.0f, 0.0f};
  for (size_t frame = 0; frame < g_rawFrameCount; ++frame) {
    for (size_t slot = 0; slot < 2; ++slot) {
      const int32_t sample = g_rawStereoBuffer[frame * 2 + slot];
      const float x = static_cast<float>(sample) / 65536.0f;
      const float y = (x - previousX[slot]) + 0.99f * previousY[slot];
      previousX[slot] = x;
      previousY[slot] = y;
      dcSum[slot] += x;
      hpfSquareSum[slot] += static_cast<double>(y) * y;
      hpfPeak[slot] = max(hpfPeak[slot], fabsf(y));
    }
  }

  const double rms[2] = {g_rawFrameCount == 0 ? 0.0 : sqrt(hpfSquareSum[0] / g_rawFrameCount),
                         g_rawFrameCount == 0 ? 0.0 : sqrt(hpfSquareSum[1] / g_rawFrameCount)};
  g_chosenSlot = g_rawFrameCount == 0 ? -1 : (rms[1] > rms[0] ? 1 : 0);

  // Re-run the independent HPFs and emit the globally stronger RMS slot.
  if (g_rawFrameCount > 0) {
    previousX[0] = previousX[1] = 0.0f;
    previousY[0] = previousY[1] = 0.0f;
    int16_t* output = reinterpret_cast<int16_t*>(g_recordBuffer + 44);
    for (size_t frame = 0; frame < g_rawFrameCount; ++frame) {
      float selectedY = 0.0f;
      for (size_t slot = 0; slot < 2; ++slot) {
        const float x = static_cast<float>(g_rawStereoBuffer[frame * 2 + slot]) / 65536.0f;
        const float y = (x - previousX[slot]) + 0.99f * previousY[slot];
        previousX[slot] = x;
        previousY[slot] = y;
        if (static_cast<int>(slot) == g_chosenSlot) selectedY = y;
      }
      float pcmValue = selectedY * MIC_DIGITAL_GAIN;
      if (pcmValue < -32768.0f) pcmValue = -32768.0f;
      if (pcmValue > 32767.0f) pcmValue = 32767.0f;
      output[frame] = static_cast<int16_t>(lroundf(pcmValue));
    }
    g_recordLength = 44 + g_framesWritten * sizeof(int16_t);
  }

  Serial.printf("frames_discarded=%u frames_written=%u wav_data_bytes=%u\n",
                static_cast<unsigned>(g_framesDiscarded),
                static_cast<unsigned>(g_framesWritten),
                static_cast<unsigned>(g_framesWritten * sizeof(int16_t)));
  Serial.printf(
      "slot0_dc_mean=%.3f slot1_dc_mean=%.3f slot0_hpf_rms=%.3f slot1_hpf_rms=%.3f "
      "slot0_hpf_peak=%.3f slot1_hpf_peak=%.3f chosen_slot=%d\n",
      g_rawFrameCount == 0 ? 0.0 : dcSum[0] / g_rawFrameCount,
      g_rawFrameCount == 0 ? 0.0 : dcSum[1] / g_rawFrameCount,
      rms[0], rms[1], hpfPeak[0], hpfPeak[1], g_chosenSlot);

  const size_t diagnosticCount = min(static_cast<size_t>(6), g_rawFrameCount);
  const size_t diagnosticStart = (g_rawFrameCount - diagnosticCount) / 2;
  Serial.print("raw_mid_frames");
  for (size_t i = 0; i < diagnosticCount; ++i) {
    const size_t frame = diagnosticStart + i;
    Serial.printf(" f%u=0x%08lX/0x%08lX", static_cast<unsigned>(i),
                  static_cast<unsigned long>(static_cast<uint32_t>(g_rawStereoBuffer[frame * 2])),
                  static_cast<unsigned long>(static_cast<uint32_t>(g_rawStereoBuffer[frame * 2 + 1])));
  }
  Serial.println();
}

static void stopRecording(const char* stopReason) {
  const uint32_t durationMs = millis() - g_recordStartedAt;
  const int endButtonLevel = currentButtonLevel();
  Serial.printf(
      "record_end trigger=%s start_btn_level=%d end_btn_level=%d duration_ms=%lu stop_reason=%s\n",
      g_recordTrigger, g_recordStartButtonLevel, endButtonLevel,
      static_cast<unsigned long>(durationMs), stopReason);
  processCapturedFrames();
  finalizeWaveHeader();
  const uint32_t dataSize = static_cast<uint32_t>(g_recordLength - 44);
  Serial.printf("WAV header sample_rate=%u channels=1 bits_per_sample=16 byte_rate=%u block_align=2 data_size=%u\n",
                AUDIO_SAMPLE_RATE, AUDIO_SAMPLE_RATE * AUDIO_BYTES_PER_SAMPLE, dataSize);
  g_recordStartedByButton = false;
  g_serialRecordDeadline = 0;
  if (g_recordLength <= 44) {
    Serial.println("Ses kaydi bos.");
    g_state = DeviceState::IDLE;
    return;
  }
  g_state = DeviceState::UPLOADING;
}
#endif

static camera_fb_t* captureFrame() {
  if (!g_cameraReady) return nullptr;
  for (int i = 0; i < 2; ++i) {
    camera_fb_t* warmup = esp_camera_fb_get();
    if (warmup == nullptr) return nullptr;
    esp_camera_fb_return(warmup);
    delay(100);
  }
  return esp_camera_fb_get();
}

static String buildMultipartPrefix(const String& boundary, const String& requestId,
                                   const String& utcTime, bool includeAudio) {
  String prefix;
  prefix.reserve(600);
  auto field = [&prefix, &boundary](const char* name, const String& value) {
    prefix += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"";
    prefix += name;
    prefix += "\"\r\n\r\n";
    prefix += value;
    prefix += "\r\n";
  };
  field("device_id", "esp32-s3-proto-01");
  field("request_id", requestId);
  field("utc_capture_time", utcTime);
#if ENABLE_MIC_IN
  if (includeAudio) {
    prefix += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"audio\"; filename=\"request.wav\"\r\n";
    prefix += "Content-Type: audio/wav\r\n\r\n";
  }
#else
  (void)includeAudio;
#endif
  if (!includeAudio) field("text_override", "Önümde ne var?");
  return prefix;
}

static String buildImagePartHeader(const String& boundary, bool followsAudio) {
  String header = followsAudio ? "\r\n--" + boundary : "--" + boundary;
  header += "\r\nContent-Disposition: form-data; name=\"image\"; filename=\"frame.jpg\"\r\n";
  header += "Content-Type: image/jpeg\r\n\r\n";
  return header;
}

static int postQuery(camera_fb_t* frame, const String& requestId, const String& utcTime,
                     const uint8_t* audioData, size_t audioLength, String& responseBody) {
  const bool includeAudio = audioData != nullptr && audioLength > 44;
  const String boundary = "----CaneGuide" + String(static_cast<unsigned long>(millis()));
  const String prefix = buildMultipartPrefix(boundary, requestId, utcTime, includeAudio);
  const String imageHeader = buildImagePartHeader(boundary, includeAudio);
  const String suffix = "\r\n--" + boundary + "--\r\n";
  MultipartBodyStream body(prefix, includeAudio ? audioData : nullptr,
                           includeAudio ? audioLength : 0, imageHeader,
                           frame->buf, frame->len, suffix);
  const size_t expectedContentLength = prefix.length() +
      (includeAudio ? audioLength : 0) + imageHeader.length() + frame->len + suffix.length();
  const size_t contentLength = body.contentLength();
  if (contentLength != expectedContentLength) {
    Serial.println("Multipart Content-Length hesaplamasi uyusmuyor.");
    return HTTPC_ERROR_SEND_PAYLOAD_FAILED;
  }

  HTTPClient http;
  const String url = baseUrl() + "/v1/query";
  if (!http.begin(url)) return HTTPC_ERROR_CONNECTION_REFUSED;
  http.setConnectTimeout(5000);
  http.setTimeout(HTTP_REQUEST_TIMEOUT_MS);
  http.setReuse(false);
  http.addHeader("X-Device-Token", DEVICE_TOKEN);
  http.addHeader("Content-Type", "multipart/form-data; boundary=" + boundary);
  Serial.printf("Multipart Content-Length: %u byte\n", static_cast<unsigned>(contentLength));
  const int code = http.sendRequest("POST", &body, contentLength);
  if (code > 0) responseBody = http.getString();
  http.end();
  return code;
}

static bool playAudioResponse(const String& requestId) {
#if ENABLE_AUDIO_OUT
  if (!g_audioOutReady || !connectWiFi(3000)) return false;
  HTTPClient http;
  if (!http.begin(baseUrl() + "/v1/audio/" + requestId + ".wav")) return false;
  http.setConnectTimeout(5000);
  http.setTimeout(HTTP_REQUEST_TIMEOUT_MS);
  http.addHeader("X-Device-Token", DEVICE_TOKEN);
  const int code = http.GET();
  if (code != HTTP_CODE_OK) {
    Serial.printf("Ses indirme HTTP hatasi: %d\n", code);
    http.end();
    return false;
  }

  NetworkClient* stream = http.getStreamPtr();
  auto readExact = [stream](uint8_t* buffer, size_t length) {
    size_t received = 0;
    while (received < length) {
      const size_t count = stream->readBytes(buffer + received, length - received);
      if (count == 0) return false;
      received += count;
    }
    return true;
  };
  auto readLe16 = [](const uint8_t* bytes) -> uint16_t {
    return static_cast<uint16_t>(bytes[0]) | (static_cast<uint16_t>(bytes[1]) << 8);
  };
  auto readLe32 = [](const uint8_t* bytes) -> uint32_t {
    return static_cast<uint32_t>(bytes[0]) |
           (static_cast<uint32_t>(bytes[1]) << 8) |
           (static_cast<uint32_t>(bytes[2]) << 16) |
           (static_cast<uint32_t>(bytes[3]) << 24);
  };
  auto skipBytes = [&readExact](uint32_t length) {
    uint8_t discard[128];
    while (length > 0) {
      const size_t count = min(static_cast<uint32_t>(sizeof(discard)), length);
      if (!readExact(discard, count)) return false;
      length -= static_cast<uint32_t>(count);
    }
    return true;
  };

  uint8_t riffHeader[12];
  if (!readExact(riffHeader, sizeof(riffHeader)) || memcmp(riffHeader, "RIFF", 4) != 0 ||
      memcmp(riffHeader + 8, "WAVE", 4) != 0) {
    Serial.println("Sunucudan gecerli PCM WAV basligi alinmadi.");
    http.end();
    return false;
  }

  uint16_t audioFormat = 0;
  uint16_t numChannels = 0;
  uint16_t bitsPerSample = 0;
  uint32_t sampleRate = 0;
  uint32_t dataRemaining = 0;
  bool haveFormat = false;
  bool haveData = false;
  while (http.connected()) {
    uint8_t chunkHeader[8];
    if (!readExact(chunkHeader, sizeof(chunkHeader))) break;
    const uint32_t chunkSize = readLe32(chunkHeader + 4);
    if (memcmp(chunkHeader, "fmt ", 4) == 0) {
      if (chunkSize < 16) break;
      uint8_t formatBytes[16];
      if (!readExact(formatBytes, sizeof(formatBytes))) break;
      audioFormat = readLe16(formatBytes);
      numChannels = readLe16(formatBytes + 2);
      sampleRate = readLe32(formatBytes + 4);
      const uint32_t byteRate = readLe32(formatBytes + 8);
      const uint16_t blockAlign = readLe16(formatBytes + 12);
      bitsPerSample = readLe16(formatBytes + 14);
      haveFormat = true;
      Serial.printf(
          "WAV format: format=%u sample_rate=%lu channels=%u bits_per_sample=%u "
          "byte_rate=%lu block_align=%u\n",
          audioFormat, static_cast<unsigned long>(sampleRate), numChannels, bitsPerSample,
          static_cast<unsigned long>(byteRate), blockAlign);
      const uint32_t extraBytes = chunkSize - sizeof(formatBytes);
      if (!skipBytes(extraBytes + (chunkSize & 1U))) break;
    } else if (memcmp(chunkHeader, "data", 4) == 0) {
      if (!haveFormat) break;
      dataRemaining = chunkSize;
      haveData = true;
      break;
    } else {
      if (!skipBytes(chunkSize + (chunkSize & 1U))) break;
    }
  }

  if (!haveFormat || !haveData || audioFormat != 1 || numChannels != 1 ||
      bitsPerSample != 16 || sampleRate != AUDIO_SAMPLE_RATE) {
    Serial.printf("Desteklenmeyen WAV: PCM mono 16-bit %u Hz bekleniyor.\n", AUDIO_SAMPLE_RATE);
    http.end();
    return false;
  }

  static uint8_t monoChunk[2048];  // 1024 mono 16-bit PCM samples.
  static int16_t stereoChunk[2048];  // Duplicate each mono sample into left/right slots.
  size_t totalI2sBytesWritten = 0;
  const uint32_t startedAt = millis();
  bool ok = true;
  while (dataRemaining > 0 && ok) {
    if (millis() - startedAt > HTTP_REQUEST_TIMEOUT_MS) { ok = false; break; }
    const size_t toRead = min(static_cast<size_t>(dataRemaining), sizeof(monoChunk));
    const size_t received = stream->readBytes(monoChunk, toRead);
    if (received == 0 || (received & 1U) != 0) { ok = false; break; }
    dataRemaining -= static_cast<uint32_t>(received);

    const size_t sampleCount = received / sizeof(int16_t);
    for (size_t i = 0; i < sampleCount; ++i) {
      const uint16_t sampleBits = static_cast<uint16_t>(monoChunk[i * 2]) |
                                  (static_cast<uint16_t>(monoChunk[i * 2 + 1]) << 8);
      const int16_t sample = static_cast<int16_t>(sampleBits);
      float scaledSample = static_cast<float>(sample) * 0.35f;
      if (scaledSample < -32768.0f) scaledSample = -32768.0f;
      if (scaledSample > 32767.0f) scaledSample = 32767.0f;
      const int16_t outputSample = static_cast<int16_t>(scaledSample);
      stereoChunk[i * 2] = outputSample;
      stereoChunk[i * 2 + 1] = outputSample;
    }

    const uint8_t* stereoBytes = reinterpret_cast<const uint8_t*>(stereoChunk);
    const size_t stereoLength = sampleCount * 2 * sizeof(int16_t);
    size_t offset = 0;
    while (offset < stereoLength) {
      size_t written = 0;
      const esp_err_t writeResult = i2s_write(
          I2S_NUM_1, stereoBytes + offset, stereoLength - offset, &written, pdMS_TO_TICKS(1000));
      Serial.printf("i2s_write result=%d bytes=%u/%u\n", static_cast<int>(writeResult),
                    static_cast<unsigned>(written), static_cast<unsigned>(stereoLength - offset));
      if (writeResult != ESP_OK || written == 0) {
        ok = false;
        break;
      }
      offset += written;
      totalI2sBytesWritten += written;
    }
  }
  Serial.printf("WAV playback I2S total bytes=%u result=%s\n",
                static_cast<unsigned>(totalI2sBytesWritten), ok ? "OK" : "ERROR");
  http.end();
  return ok && dataRemaining == 0;
#else
  (void)requestId;
  return true;
#endif
}

static bool postStatus(const String& requestId, bool played, const char* errorCode) {
  if (!connectWiFi(3000)) return false;
  HTTPClient http;
  if (!http.begin(baseUrl() + "/v1/status")) return false;
  http.setConnectTimeout(5000);
  http.setTimeout(HTTP_REQUEST_TIMEOUT_MS);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-Device-Token", DEVICE_TOKEN);
  String json = "{\"request_id\":\"" + requestId + "\",\"state\":\"";
  json += played ? "played" : "failed";
  json += "\",\"error_code\":";
  json += errorCode == nullptr ? "null" : String("\"") + errorCode + "\"";
  json += "}";
  const int code = http.POST(json);
  if (code > 0) {
    Serial.printf("Status ACK HTTP %d: ", code);
    Serial.println(http.getString());
  } else {
    Serial.printf("Status ACK hatasi: %s\n", http.errorToString(code).c_str());
  }
  http.end();
  return code >= 200 && code < 300;
}

static void processQuery(const uint8_t* audioData = nullptr, size_t audioLength = 0) {
  g_state = DeviceState::UPLOADING;
  if (!connectWiFi()) {
    g_serverOffline = true;
    Serial.println("CEVRIMDISI: Wi-Fi baglantisi yok.");
    g_state = DeviceState::IDLE;
    return;
  }
  camera_fb_t* frame = captureFrame();
  if (frame == nullptr) {
    g_serverOffline = true;
    Serial.println("Kamera JPEG karesi alamadi.");
    g_state = DeviceState::IDLE;
    return;
  }

  const String requestId = makeRequestId();
  g_lastRequestId = requestId;
  String responseBody;
  g_state = DeviceState::UPLOADING;
  Serial.printf("POST /v1/query request_id=%s, JPEG=%u byte\n", requestId.c_str(), static_cast<unsigned>(frame->len));
  const int code = postQuery(frame, requestId, captureUtcTime(), audioData, audioLength, responseBody);
  esp_camera_fb_return(frame);
  Serial.printf("Query HTTP: %d\n", code);
  if (responseBody.length()) {
    Serial.println("Sunucu JSON yaniti:");
    Serial.println(responseBody);
  }
  if (code != HTTP_CODE_OK) {
    g_serverOffline = true;
    postStatus(requestId, false, code < 0 ? "QUERY_HTTP_ERROR" : "QUERY_REJECTED");
    g_state = DeviceState::IDLE;
    return;
  }
  g_serverOffline = false;

  g_state = DeviceState::PLAYING;
  const bool played = playAudioResponse(requestId);
  postStatus(requestId, played, played ? nullptr : "AUDIO_PLAYBACK_FAILED");
  g_state = DeviceState::IDLE;
}

static void startQueryFromInput(bool buttonHeld) {
#if ENABLE_MIC_IN
  startRecording(buttonHeld);
#else
  (void)buttonHeld;
  g_state = DeviceState::RECORDING;
  g_state = DeviceState::UPLOADING;
  processQuery();
#endif
}

static void setupLocalSafetyAndDisplay() {
#if ENABLE_MOTOR
  pinMode(MOTOR_PIN, OUTPUT);
  digitalWrite(MOTOR_PIN, LOW);
#endif
#if ENABLE_BUTTON
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  Serial.print("boot_btn_level=");
  Serial.println(digitalRead(BUTTON_PIN));
#endif

#if ENABLE_VL53L0X || ENABLE_OLED
  Wire.begin(I2C_SDA, I2C_SCL);
  g_i2cMutex = xSemaphoreCreateMutex();
#endif

#if ENABLE_VL53L0X
  if (g_tof.begin()) {
    xTaskCreatePinnedToCore(safetyTask, "local-obstacle-safety", 4096, nullptr,
                            configMAX_PRIORITIES - 2, &g_safetyTaskHandle, 1);
    Serial.println("VL53L0X yerel guvenlik gorevi basladi.");
  } else {
    Serial.println("VL53L0X baslatilamadi; yerel mesafe uyarisi kullanilamiyor.");
  }
#endif

#if ENABLE_OLED
  if (g_display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    xTaskCreatePinnedToCore(oledTask, "caneguide-oled", 3072, nullptr, 1, &g_oledTaskHandle, 1);
  } else {
    Serial.println("SSD1306 OLED baslatilamadi.");
  }
#endif
}

static void setupAudio() {
#if ENABLE_MIC_IN
  g_micReady = initializeMicrophone();
  Serial.println(g_micReady ? "INMP441 kaydi hazir." : "INMP441 baslatilamadi.");
#endif
#if ENABLE_AUDIO_OUT
  i2s_config_t outputConfig = {};
  outputConfig.mode = static_cast<i2s_mode_t>(I2S_MODE_MASTER | I2S_MODE_TX);
  outputConfig.sample_rate = AUDIO_SAMPLE_RATE;
  outputConfig.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
  outputConfig.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;
  outputConfig.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  outputConfig.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  outputConfig.dma_buf_count = 8;
  outputConfig.dma_buf_len = 512;
  outputConfig.use_apll = false;
  outputConfig.tx_desc_auto_clear = true;
  outputConfig.fixed_mclk = 0;
  bool ok = i2s_driver_install(I2S_NUM_1, &outputConfig, 0, nullptr) == ESP_OK;
  if (ok) {
    i2s_pin_config_t pins = {};
    pins.bck_io_num = I2S_OUT_BCLK;
    pins.ws_io_num = I2S_OUT_LRC;
    pins.data_out_num = I2S_OUT_DIN;
    pins.data_in_num = I2S_PIN_NO_CHANGE;
    ok = i2s_set_pin(I2S_NUM_1, &pins) == ESP_OK;
    i2s_zero_dma_buffer(I2S_NUM_1);
  }
  g_audioOutReady = ok;
  Serial.println(ok ? "MAX98357A ses cikisi hazir." : "MAX98357A baslatilamadi.");
  if (ok) {
    constexpr size_t totalSamples = AUDIO_SAMPLE_RATE;
    constexpr size_t chunkSamples = 256;
    constexpr size_t totalBytes = totalSamples * 2 * sizeof(int16_t);
    constexpr float twoPi = 6.2831853071795864769f;
    int16_t tone[chunkSamples * 2];
    size_t sampleOffset = 0;
    size_t totalBytesWritten = 0;
    bool writeOk = true;

    while (sampleOffset < totalSamples && writeOk) {
      const size_t count = min(chunkSamples, totalSamples - sampleOffset);
      for (size_t i = 0; i < count; ++i) {
        const float phase = twoPi * 440.0f * static_cast<float>(sampleOffset + i) /
                            static_cast<float>(AUDIO_SAMPLE_RATE);
        const int16_t sample = static_cast<int16_t>(lroundf(15000.0f * sinf(phase)));
        tone[i * 2] = sample;
        tone[i * 2 + 1] = sample;
      }

      const uint8_t* bytes = reinterpret_cast<const uint8_t*>(tone);
      const size_t chunkBytes = count * 2 * sizeof(int16_t);
      size_t chunkBytesWritten = 0;
      while (chunkBytesWritten < chunkBytes) {
        size_t written = 0;
        const esp_err_t writeError = i2s_write(
            I2S_NUM_1, bytes + chunkBytesWritten, chunkBytes - chunkBytesWritten,
            &written, pdMS_TO_TICKS(1000));
        if (writeError != ESP_OK || written == 0) {
          writeOk = false;
          break;
        }
        chunkBytesWritten += written;
        totalBytesWritten += written;
      }
      sampleOffset += count;
    }

    delay(200);
const esp_err_t drainError = ESP_OK;
    Serial.printf("440 Hz I2S baslangic testi: %u/%u byte yazildi%s\n",
                  static_cast<unsigned>(totalBytesWritten),
                  static_cast<unsigned>(totalBytes),
                  (writeOk && drainError == ESP_OK) ? "" : " (I2S yazma hatasi)");
  }
#endif
}

void setup() {
  Serial.begin(115200);
  delay(250);
  Serial.println("\nCaneGuide Main basliyor.");

  setupLocalSafetyAndDisplay();  // Start local obstacle monitoring before any network work.
  g_cameraReady = initializeCamera();
  setupAudio();
  if (!g_cameraReady) Serial.println("Kamera kullanilamaz; diger yerel islevler devam ediyor.");

  if (connectWiFi()) {
    configTime(0, 0, "pool.ntp.org", "time.nist.gov");
    const uint32_t waitStarted = millis();
    while (time(nullptr) < 1700000000 && millis() - waitStarted < 4000) delay(100);
    g_serverOffline = false;
    Serial.print("Wi-Fi baglandi: ");
    Serial.println(WiFi.localIP());
  } else {
    g_serverOffline = true;
    Serial.println("CEVRIMDISI: Wi-Fi yok; yerel guvenlik gorevi calismaya devam ediyor.");
  }
  Serial.println("Seri Monitorden 't' gonderin veya soru butonuna basin.");
}

void loop() {
  static uint32_t lastWifiRetryAt = 0;
#if ENABLE_BUTTON
  static int lastRawButton = HIGH;
  static int stableButton = HIGH;
  static uint32_t rawChangedAt = 0;
  const int rawButton = digitalRead(BUTTON_PIN);
  if (rawButton != lastRawButton) {
    lastRawButton = rawButton;
    rawChangedAt = millis();
  }
  if (millis() - rawChangedAt >= BUTTON_DEBOUNCE_MS && stableButton != rawButton) {
    stableButton = rawButton;
    if (stableButton == LOW && g_state == DeviceState::IDLE) startQueryFromInput(true);
#if ENABLE_MIC_IN
    if (stableButton == HIGH && g_state == DeviceState::RECORDING && g_recordStartedByButton) {
      stopRecording("button_release");
    }
#endif
  }
#endif

  while (Serial.available() > 0) {
    const char command = static_cast<char>(Serial.read());
    if ((command == 't' || command == 'T') && g_state == DeviceState::IDLE) startQueryFromInput(false);
  }

#if ENABLE_MIC_IN
  if (g_state == DeviceState::RECORDING) {
    if (!appendMicrophoneSamples()) {
      stopRecording("i2s_error");
    } else if (g_state == DeviceState::RECORDING &&
               millis() - g_recordStartedAt >= MAX_RECORD_MS) {
      stopRecording("max_duration_10s");
    } else if (g_state == DeviceState::RECORDING && g_serialRecordDeadline != 0 &&
               static_cast<int32_t>(millis() - g_serialRecordDeadline) >= 0) {
      stopRecording("serial_timeout_3s");
    }
  }
  if (g_state == DeviceState::UPLOADING && g_recordLength > 44) {
    processQuery(g_recordBuffer, g_recordLength);
  }
#endif

  if (g_state == DeviceState::IDLE && WiFi.status() != WL_CONNECTED) {
    g_serverOffline = true;
    if (millis() - lastWifiRetryAt >= 5000) {
      lastWifiRetryAt = millis();
      if (connectWiFi(1000)) {
        g_serverOffline = false;
        configTime(0, 0, "pool.ntp.org", "time.nist.gov");
      }
    }
  }
  delay(2);
}

