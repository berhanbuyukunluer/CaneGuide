#pragma once

// Optional hardware features. Enable after the corresponding modules are soldered.
#define ENABLE_VL53L0X 1
#define ENABLE_OLED 1
#define ENABLE_MOTOR 1
#define ENABLE_BUTTON 1
#define ENABLE_AUDIO_OUT 1
#define ENABLE_MIC_IN 1

// OV2640 camera GPIO map.
#define CAM_XCLK 15
#define CAM_SDA 4
#define CAM_SCL 5
#define CAM_Y9 16
#define CAM_Y8 17
#define CAM_Y7 18
#define CAM_Y6 12
#define CAM_Y5 10
#define CAM_Y4 8
#define CAM_Y3 9
#define CAM_Y2 11
#define CAM_VSYNC 6
#define CAM_HREF 7
#define CAM_PCLK 13
#define CAM_PWDN -1
#define CAM_RESET -1

// Shared external I2C bus (VL53L0X and SSD1306).
#define I2C_SDA 1
#define I2C_SCL 2

#define MOTOR_PIN 47
#define BUTTON_PIN 14

// MAX98357A I2S output.
#define I2S_OUT_BCLK 41
#define I2S_OUT_LRC 42
#define I2S_OUT_DIN 21

// INMP441 I2S input.
#define I2S_IN_SCK 3
#define I2S_IN_WS 45
#define I2S_IN_SD 46

// Navigation and interaction timing.
#define DISTANCE_POLL_MS 100
#define OBSTACLE_NEAR_MM 600
#define OBSTACLE_CLEAR_MM 700
#define MOTOR_ON_MS 200
#define MOTOR_OFF_MS 500
#define WIFI_CONNECT_TIMEOUT_MS 12000
#define HTTP_REQUEST_TIMEOUT_MS 20000
#define BUTTON_DEBOUNCE_MS 35
#define SERIAL_RECORD_MS 3000
#define MAX_RECORD_MS 10000

// 16 kHz * 16 bit * mono, with a 44-byte PCM WAV header.
#define AUDIO_SAMPLE_RATE 16000
#define AUDIO_BYTES_PER_SAMPLE 2
#define MAX_AUDIO_DATA_BYTES (AUDIO_SAMPLE_RATE * AUDIO_BYTES_PER_SAMPLE * MAX_RECORD_MS / 1000)
#define MAX_WAV_BYTES (44 + MAX_AUDIO_DATA_BYTES)

