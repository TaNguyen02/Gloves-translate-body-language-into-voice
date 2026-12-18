// One-hand sensor capture for Arduino-ESP32 / ESP32-S3.
// No third-party sensor library, Wi-Fi, or Bluetooth is required.
#include <Arduino.h>
#include <Wire.h>
#include <esp_timer.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "board_config.h"
#include "flex_filter.h"

#if !defined(CONFIG_IDF_TARGET_ESP32S3)
#error "This starter targets ESP32-S3. Select the exact S3 board in Arduino IDE."
#endif

#if GLOVE_ENABLE_INFERENCE
#include "model.h"
#include "gesture_gate.h"
static_assert(glove_model::kChannels == 11, "Model must have 11 one-hand channels.");
static_assert(glove_model::kWindowSize == 50, "This starter expects a 50-frame window.");
static_assert(glove_model::kHopSize == 25, "This starter expects a 25-frame hop.");
#endif

namespace {
constexpr size_t kChannels = 11;
constexpr uint64_t kPeriodUs = 1000000ULL / SAMPLE_RATE_HZ;
static_assert(SAMPLE_RATE_HZ == 50, "The flex filter and model require 50 Hz output.");
constexpr uint64_t kFlexPeriodUs = kPeriodUs / 2;
constexpr float kGravity = 9.80665f;
constexpr float kRadiansPerDegree = 0.017453292519943295f;
uint64_t nextSampleUs = 0;
bool midpointPending = true;
uint64_t sequence = 0;
enum class Display { Csv, Monitor, Noise, Preview, Wrist };
Display display = Display::Csv;
FlexFilter flexFilters[5];
FlexPair middlePair(60.f), ringPair(24.f);
uint8_t flexQuality() {
  return (middlePair.suspect() ? 1 : 0) | (ringPair.suspect() ? 2 : 0);
}
bool studioStatus = false;
enum class MpuStage { Waiting, Resetting, Settling, Ready };
MpuStage mpuStage = MpuStage::Waiting;
bool wireStarted = false;
uint64_t nextMpuActionUs = 0;
constexpr uint64_t kMpuRetryUs = 2000000;
uint16_t rawFlex[5];
uint16_t filteredFlex[5];
int previewAccel[3];  // mm/s^2 from the last full IMU acquisition.
bool havePreviewAccel = false;
constexpr char kFilterInfo[] = "# flex_filter=trim8_median3_100hz_v4_all11_pair34";
constexpr char kCsvHeader[] =
    "seq,timestamp_us,flex_thumb,flex_index,flex_middle,flex_ring,flex_pinky,ax,ay,az,gx,gy,gz";

bool studioMode() {
  return display == Display::Wrist && studioStatus;
}

void reportOffline() {
  if (mpuStage != MpuStage::Ready && !studioMode()) {
    Serial.println("# ERROR: MPU6050 offline. Capture paused. Retrying. Send s for flex diagnostics.");
  }
}

void readDisplayCommand() {
  while (Serial.available() > 0) {
    const int key = Serial.read();
    if (key == 'v' || key == 'w' || key == 's') {
      studioStatus = key == 's';
      display = key == 'v' ? Display::Preview : Display::Wrist;
      havePreviewAccel = false;
      reportOffline();
      Serial.println(kFilterInfo);
    } else if (key == 'p') {
      // A host can bound clock offset using the send/receive times of this echo.
      Serial.printf("#p,%" PRIu64 "\n", static_cast<uint64_t>(esp_timer_get_time()));
    } else if (key == 'h') {
      display = Display::Monitor;
      reportOffline();
    } else if (key == 'n') {
      display = Display::Noise;
      reportOffline();
      Serial.println("# noise,seq,raw1,raw2,raw3,raw4,raw5,filtered1,filtered2,filtered3,filtered4,filtered5");
    } else if (key == 'c') {
      display = Display::Csv;
      reportOffline();
      Serial.println(kFilterInfo);
      Serial.println(kCsvHeader);
    }
  }
}

// Register addresses and scale factors are from the InvenSense MPU-6000/6050
// register map, revision 4.2. Temperature bytes are read but not exported.
constexpr uint8_t kSampleRateDivider = 0x19;
constexpr uint8_t kConfig = 0x1A;
constexpr uint8_t kGyroConfig = 0x1B;
constexpr uint8_t kAccelConfig = 0x1C;
constexpr uint8_t kAccelOut = 0x3B;
constexpr uint8_t kPowerManagement1 = 0x6B;
constexpr uint8_t kPowerManagement2 = 0x6C;
constexpr uint8_t kWhoAmI = 0x75;

void haltCapture(const char* message) {
  Serial.print("# FATAL: ");
  Serial.println(message);
  Serial.println("# Capture stopped. Fix the cause, then reset the board; do not use an incomplete trial.");
  // Reserved for configuration or output faults that require intervention.
  for (;;) {
    delay(1000);
  }
}

bool validateConfiguration() {
  if (!BOARD_CONFIGURED) {
    return false;
  }
  if ((strcmp(HAND_ID, "right") != 0 && strcmp(HAND_ID, "left") != 0) ||
      (MPU_ADDRESS != 0x68 && MPU_ADDRESS != 0x69)) {
    return false;
  }
  // S3 ADC inputs are GPIO1..20. This does NOT certify that a pin is exposed,
  // free of board peripherals, or suitable on the user's exact module/board.
  for (size_t i = 0; i < 5; ++i) {
    if (FLEX_PINS[i] < 1 || FLEX_PINS[i] > 20 ||
        FLEX_PINS[i] == MPU_SDA_PIN || FLEX_PINS[i] == MPU_SCL_PIN) {
      return false;
    }
    for (size_t j = 0; j < i; ++j) {
      if (FLEX_PINS[i] == FLEX_PINS[j]) {
        return false;
      }
    }
  }
  // GPIO validity is only a first check; board-reserved pins need manual review.
  const auto validS3Gpio = [](int pin) {
    return (pin >= 0 && pin <= 21) || (pin >= 26 && pin <= 48);
  };
  return validS3Gpio(MPU_SDA_PIN) && validS3Gpio(MPU_SCL_PIN) &&
         MPU_SDA_PIN != MPU_SCL_PIN;
}

bool writeRegister(uint8_t reg, uint8_t value) {
  Wire.beginTransmission(MPU_ADDRESS);
  if (Wire.write(reg) != 1 || Wire.write(value) != 1) {
    return false;
  }
  return Wire.endTransmission(true) == 0;
}

bool readRegisters(uint8_t reg, uint8_t* out, uint8_t length) {
  Wire.beginTransmission(MPU_ADDRESS);
  if (Wire.write(reg) != 1 || Wire.endTransmission(false) != 0) {
    return false;
  }
  const size_t received = Wire.requestFrom(
      static_cast<uint8_t>(MPU_ADDRESS), length, static_cast<uint8_t>(true));
  if (received != length) {
    while (Wire.available()) {
      Wire.read();
    }
    return false;
  }
  for (uint8_t i = 0; i < length; ++i) {
    const int value = Wire.read();
    if (value < 0) {
      return false;
    }
    out[i] = static_cast<uint8_t>(value);
  }
  return true;
}

bool writeAndVerify(uint8_t reg, uint8_t value) {
  uint8_t actual = 0xFF;
  return writeRegister(reg, value) && readRegisters(reg, &actual, 1) && actual == value;
}

bool startMpuReset() {
  if (!wireStarted) {
    wireStarted = Wire.begin(MPU_SDA_PIN, MPU_SCL_PIN, I2C_CLOCK_HZ);
    if (!wireStarted) {
      Serial.println("# MPU I2C controller initialization failed.");
      return false;
    }
    Wire.setTimeOut(I2C_TIMEOUT_MS);
  }
  uint8_t identity;
  // WHO_AM_I is 0x68 even when the I2C address is selected as 0x69.
  if (!readRegisters(kWhoAmI, &identity, 1)) {
    Serial.printf("# MPU WHO_AM_I read failed at 0x%02X. Check SDA, SCL, power and ground.\n", MPU_ADDRESS);
    const uint8_t alternate = MPU_ADDRESS ^ 1;
    Wire.beginTransmission(alternate);
    if (Wire.endTransmission(true) == 0) {
      Serial.printf("# Device acknowledged 0x%02X. Check AD0 and MPU_ADDRESS.\n", alternate);
    }
    return false;
  }
  if (identity != 0x68) {
    Serial.printf("# MPU WHO_AM_I=0x%02X; expected 0x68\n", identity);
    return false;
  }
  if (!writeRegister(kPowerManagement1, 0x80)) {  // Device reset.
    Serial.println("# MPU reset command failed.");
    return false;
  }
  return true;
}

bool configureMpu() {
  if (!writeAndVerify(kPowerManagement1, 0x01) ||  // Awake; PLL X gyro clock.
      !writeAndVerify(kPowerManagement2, 0x00) ||  // Enable all six axes.
      !writeAndVerify(kConfig, 0x04) ||           // DLPF ~21 Hz.
      !writeAndVerify(kGyroConfig, 0x00) ||       // +/-250 deg/s: 131 LSB/(deg/s).
      !writeAndVerify(kAccelConfig, 0x00) ||      // +/-2g: 16384 LSB/g.
      !writeAndVerify(kSampleRateDivider, 0x09)) {// Sensor ODR 100 Hz; host reads 50 Hz.
    Serial.println("# MPU configuration or register readback failed.");
    return false;
  }
  return true;
}

int16_t signedBigEndian(const uint8_t* bytes) {
  const uint16_t raw = (static_cast<uint16_t>(bytes[0]) << 8) | bytes[1];
  // Explicit sign extension avoids relying on an out-of-range unsigned cast.
  return static_cast<int16_t>(raw < 0x8000 ? raw : static_cast<int32_t>(raw) - 65536);
}

float readFlex(size_t index) {
  const int pin = FLEX_PINS[index];
  analogRead(pin);  // Discard the first conversion after changing ADC channels.
  constexpr int count = 8;
  uint32_t sum = 0;
  uint16_t low = 4095, high = 0;
  for (int n = 0; n < count; ++n) {
    const uint16_t value = analogRead(pin);
    if (n == 0) rawFlex[index] = value;
    if (value < low) low = value;
    if (value > high) high = value;
    sum += value;
  }
  const float trimmed = static_cast<float>(sum - low - high) / (count - 2);
  float clean = trimmed;
  if (index == 2) clean = middlePair.update(trimmed);
  if (index == 3) clean = ringPair.update(trimmed);
  filteredFlex[index] = flexFilters[index].update(clean);
  return filteredFlex[index];
}

// A distinct, shorter packet makes it impossible to mistake an offline IMU
// for six valid zero measurements. Only Studio requests this diagnostic.
void emitFlexOnly(uint64_t slot) {
  if (!studioMode()) return;
  for (size_t i = 0; i < 5; ++i) readFlex(i);
  const uint64_t adcUs = esp_timer_get_time();
  Serial.printf("#f,%" PRIu64 ",%" PRIu64 ",%u,%u,%u,%u,%u,%u\n",
                slot, adcUs, filteredFlex[0], filteredFlex[1], filteredFlex[2],
                filteredFlex[3], filteredFlex[4], flexQuality());
}

// Preview rows are diagnostics, never training rows. Timestamp at the end of
// the ADC scan in both slots so the host can measure transport and UI time.
void emitPreview(uint64_t slot) {
  const uint64_t adcUs = esp_timer_get_time();
  Serial.printf("#v,%" PRIu64 ",%" PRIu64 ",%u,%u,%u,%u,%u,%d,%d,%d\n",
                slot, adcUs, filteredFlex[0], filteredFlex[1], filteredFlex[2],
                filteredFlex[3], filteredFlex[4], previewAccel[0], previewAccel[1], previewAccel[2]);
}

// Each wrist packet contains one complete fresh scan. Integer mm/s^2 and
// mrad/s keep the packet short at 115200 baud. CSV remains at 50 Hz.
void emitWrist(uint64_t slot, const float* sample) {
  const uint64_t adcUs = esp_timer_get_time();
  int imu[6];
  for (size_t axis = 0; axis < 6; ++axis) {
    imu[axis] = static_cast<int>(lroundf(sample[5 + axis] * 1000.f));
  }
  // Studio appends a bit mask (1 Middle, 2 Ring). Classic #w stays compatible.
  constexpr const char* status[] = {",0", ",1", ",2", ",3"};
  Serial.printf("#%c,%" PRIu64 ",%" PRIu64 ",%u,%u,%u,%u,%u,%d,%d,%d,%d,%d,%d%s\n",
                studioStatus ? 's' : 'w', slot, adcUs, filteredFlex[0], filteredFlex[1],
                filteredFlex[2], filteredFlex[3], filteredFlex[4],
                imu[0], imu[1], imu[2], imu[3], imu[4], imu[5],
                studioStatus ? status[flexQuality()] : "");
}

bool acquireSample(float* sample) {
  uint8_t imu[14];
  // Read all MPU values in a single burst, then read the five ADC channels.
  if (!readRegisters(kAccelOut, imu, sizeof(imu))) {
    return false;
  }
  for (size_t i = 0; i < 5; ++i) {
    sample[i] = readFlex(i);
  }
  for (size_t axis = 0; axis < 3; ++axis) {
    sample[5 + axis] = signedBigEndian(&imu[2 * axis]) * (kGravity / 16384.0f);
    sample[8 + axis] = signedBigEndian(&imu[8 + 2 * axis]) * (kRadiansPerDegree / 131.0f);
  }
  return true;
}

#if GLOVE_ENABLE_INFERENCE
float ring[glove_model::kWindowSize][kChannels] = {};
float ordered[glove_model::kWindowSize * kChannels] = {};
float features[glove_model::kFeatureCount] = {};
float probabilities[glove_model::kClassCount] = {};
size_t ringNext = 0;
size_t ringCount = 0;
size_t sincePrediction = 0;
uint64_t previousSampleUs = 0;
GestureGate gestureGate;

void resetInferenceWindow() {
  gestureGate.reset();
  ringNext = 0;
  ringCount = 0;
  sincePrediction = 0;
  previousSampleUs = 0;
}

void updateInference(const float* sample, uint64_t timestampUs) {
  // A broken/late stream is not a continuous 50 Hz model window.
  const uint64_t deltaUs = timestampUs - previousSampleUs;
  if (previousSampleUs != 0 &&
      (deltaUs < kPeriodUs * 7 / 10 || deltaUs > kPeriodUs * 13 / 10)) {
    resetInferenceWindow();
    Serial.println("# inference_window_reset,timing_gap");
  }
  previousSampleUs = timestampUs;
  memcpy(ring[ringNext], sample, sizeof(float) * kChannels);
  ringNext = (ringNext + 1) % glove_model::kWindowSize;
  if (ringCount < glove_model::kWindowSize) {
    ++ringCount;
    if (ringCount < glove_model::kWindowSize) {
      return;
    }
    sincePrediction = glove_model::kHopSize;
  } else {
    ++sincePrediction;
  }
  if (sincePrediction < glove_model::kHopSize) {
    return;
  }
  sincePrediction = 0;
  for (size_t row = 0; row < glove_model::kWindowSize; ++row) {
    memcpy(&ordered[row * kChannels], ring[(ringNext + row) % glove_model::kWindowSize],
           sizeof(float) * kChannels);
  }
  const uint64_t startUs = esp_timer_get_time();
  glove_model::extractFeatures(ordered, features);
  const int predicted = glove_model::predict(features, probabilities);
  const uint64_t inferenceUs = esp_timer_get_time() - startUs;
  if (predicted < 0 || predicted >= static_cast<int>(glove_model::kClassCount)) {
    haltCapture("Model returned an invalid class index.");
  }
  Serial.printf("# prediction,%s,%.6f,%" PRIu64 "\n", glove_model::kLabels[predicted],
                probabilities[predicted], inferenceUs);
  if (gestureGate.update(glove_model::kLabels[predicted], probabilities[predicted])) {
    Serial.printf("# gesture,%s\n", glove_model::kLabels[predicted]);
  }
}
#endif

void resetAcquisition() {
  for (auto& filter : flexFilters) filter.reset();
  middlePair.reset();
  ringPair.reset();
  havePreviewAccel = false;
#if GLOVE_ENABLE_INFERENCE
  resetInferenceWindow();
#endif
}

void suspendMpu() {
  // Keep filtering consecutive diagnostic scans across failed retry probes.
  if (mpuStage == MpuStage::Ready) resetAcquisition();
  mpuStage = MpuStage::Waiting;
  nextMpuActionUs = esp_timer_get_time() + kMpuRetryUs;
  reportOffline();
}

void serviceMpu() {
  if (mpuStage == MpuStage::Ready ||
      static_cast<uint64_t>(esp_timer_get_time()) < nextMpuActionUs) return;
  // Split reset and settling into timed phases. Neither 100 ms wait blocks
  // flex diagnostics or incoming serial commands during a reconnect.
  if (mpuStage == MpuStage::Waiting) {
    if (!startMpuReset()) return suspendMpu();
    mpuStage = MpuStage::Resetting;
  } else if (mpuStage == MpuStage::Resetting) {
    if (!configureMpu()) return suspendMpu();
    mpuStage = MpuStage::Settling;
  } else {
    resetAcquisition();
    mpuStage = MpuStage::Ready;
    return;
  }
  nextMpuActionUs = esp_timer_get_time() + 100000;
}

void emitSample(const float* sample, uint64_t timestampUs) {
  char line[256];
  const int length = snprintf(
      line, sizeof(line),
      "%" PRIu64 ",%" PRIu64 ",%u,%u,%u,%u,%u,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f\n",
      sequence, timestampUs,
      static_cast<unsigned>(sample[0]), static_cast<unsigned>(sample[1]),
      static_cast<unsigned>(sample[2]), static_cast<unsigned>(sample[3]),
      static_cast<unsigned>(sample[4]), sample[5], sample[6], sample[7],
      sample[8], sample[9], sample[10]);
  if (length <= 0 || static_cast<size_t>(length) >= sizeof(line)) {
    haltCapture("CSV formatting overflow.");
  }
  if (Serial.write(reinterpret_cast<const uint8_t*>(line), static_cast<size_t>(length)) !=
      static_cast<size_t>(length)) {
    haltCapture("Serial write incomplete; discard the interrupted trial.");
  }
  // Do not flush each row: it blocks on UART output and can disrupt sampling.
}
}  // namespace

void setup() {
#if !ARDUINO_USB_CDC_ON_BOOT
  // Queue the occasional metadata reply without blocking the next ADC read.
  Serial.setTxBufferSize(512);
#endif
  Serial.begin(SERIAL_BAUD);
  const uint32_t serialWaitStartMs = millis();
  while (!Serial && static_cast<uint32_t>(millis() - serialWaitStartMs) < 4000U) {
    delay(10);  // Bounded wait, including when no USB host is connected.
  }
  Serial.println("# glove_capture_v1");
  if (!validateConfiguration()) {
    haltCapture("Edit board_config.h using the exact board pinout and wiring; then set BOARD_CONFIGURED=true.");
  }
  analogReadResolution(12);
  for (size_t i = 0; i < 5; ++i) {
    pinMode(FLEX_PINS[i], INPUT);
    // Bind the channel first. The rebuilt Middle divider saturated at 0 dB.
    analogRead(FLEX_PINS[i]);
    analogSetPinAttenuation(FLEX_PINS[i], ADC_11db);
  }
  serviceMpu();
  while (mpuStage == MpuStage::Resetting || mpuStage == MpuStage::Settling) {
    delay(1);
    serviceMpu();
  }
  Serial.printf("# hand=%s,sample_rate_hz=%lu,flex_unit=adc12,accel_unit=m/s2,gyro_unit=rad/s\n",
                HAND_ID, static_cast<unsigned long>(SAMPLE_RATE_HZ));
  Serial.println("# timestamp_us=ESP32_monotonic_capture_start; independent boards are not synchronized");
  Serial.println("# Send s for Studio, w for glove, v for strips, h for monitor, n for noise, c for CSV.");
  Serial.println(kFilterInfo);
  Serial.println(kCsvHeader);
  nextSampleUs = esp_timer_get_time() + kPeriodUs;
}

void loop() {
  readDisplayCommand();
  if (mpuStage != MpuStage::Ready) serviceMpu();
  const uint64_t nowUs = esp_timer_get_time();
  if (nowUs < nextSampleUs) {
    // Update the flex filters halfway between full frames. Skip a late midpoint
    // rather than delaying the next timestamped 11-channel measurement.
    if (midpointPending && nextSampleUs - nowUs <= kFlexPeriodUs) {
      midpointPending = false;
      if (nextSampleUs - nowUs >= kFlexPeriodUs / 2) {
        if (mpuStage != MpuStage::Ready) {
          emitFlexOnly(2 * sequence);
        } else if (display == Display::Wrist) {
          float midpoint[kChannels];
          if (!acquireSample(midpoint)) {
            suspendMpu();
            emitFlexOnly(2 * sequence);
          } else {
            emitWrist(2 * sequence, midpoint);
          }
        } else {
          for (size_t i = 0; i < 5; ++i) readFlex(i);
          if (display == Display::Preview && havePreviewAccel) emitPreview(2 * sequence);
        }
      }
      return;
    }
    delay(1);
    return;
  }
  const uint64_t timestampUs = esp_timer_get_time();
  float sample[kChannels];
  if (mpuStage == MpuStage::Ready && !acquireSample(sample)) suspendMpu();
  if (mpuStage != MpuStage::Ready) {
    emitFlexOnly(2 * sequence + 1);
  } else if (display == Display::Csv) {
    emitSample(sample, timestampUs);
  } else if (display == Display::Wrist) {
    emitWrist(2 * sequence + 1, sample);
  } else if (display == Display::Preview) {
    for (size_t axis = 0; axis < 3; ++axis) {
      previewAccel[axis] = static_cast<int>(lroundf(sample[5 + axis] * 1000.0f));
    }
    havePreviewAccel = true;
    emitPreview(2 * sequence + 1);
  } else if (display == Display::Noise) {
    Serial.printf("# noise,%" PRIu64 ",%u,%u,%u,%u,%u,%.0f,%.0f,%.0f,%.0f,%.0f\n",
                  sequence, rawFlex[0], rawFlex[1], rawFlex[2], rawFlex[3], rawFlex[4],
                  sample[0], sample[1], sample[2], sample[3], sample[4]);
  } else if (sequence % 10 == 0) {
    Serial.printf("# Flex (ADC) | Thumb %4.0f | Index %4.0f | Middle %4.0f | Ring %4.0f | Pinky %4.0f"
                  " || Acceleration (m/s^2) | X %+.2f | Y %+.2f | Z %+.2f\n",
                  sample[0], sample[1], sample[2], sample[3], sample[4],
                  sample[5], sample[6], sample[7]);
  }
#if GLOVE_ENABLE_INFERENCE
  if (mpuStage == MpuStage::Ready) {
    if (flexQuality()) resetInferenceWindow();
    else updateInference(sample, timestampUs);
  }
#endif
  ++sequence;
  nextSampleUs += kPeriodUs;
  midpointPending = true;
  const uint64_t completedUs = esp_timer_get_time();
  if (completedUs >= nextSampleUs) {
    // Never burst out pretend catch-up samples after blocked USB/I2C/inference.
    const uint64_t missed = (completedUs - nextSampleUs) / kPeriodUs + 1;
    sequence += missed;
    nextSampleUs += missed * kPeriodUs;
    resetAcquisition();
    Serial.printf("# missed_ticks,%" PRIu64 "\n", missed);
  }
}
