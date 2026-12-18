// Bench test: ESP32-S3, five raw flex channels and up to two MPU6050s.
#include <Arduino.h>
#include <Wire.h>

#if !defined(CONFIG_IDF_TARGET_ESP32S3)
#error Select an ESP32-S3 board in Arduino IDE.
#endif

constexpr uint8_t flexPins[] = {1, 2, 3, 4, 5};
constexpr uint8_t addresses[] = {0x68, 0x69};
constexpr int sdaPin = 9, sclPin = 8;
bool ready[2] = {};

bool readRegs(uint8_t addr, uint8_t reg, uint8_t *buf, size_t n) {
  Wire.beginTransmission(addr);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(addr, n) != n) return false;
  for (size_t i = 0; i < n; ++i) buf[i] = Wire.read();
  return true;
}

bool writeReg(uint8_t addr, uint8_t reg, uint8_t value) {
  Wire.beginTransmission(addr);
  Wire.write(reg);
  Wire.write(value);
  return Wire.endTransmission() == 0;
}

bool startMPU(uint8_t addr) {
  uint8_t id;
  if (!readRegs(addr, 0x75, &id, 1)) {
    Serial.printf("0x%02X: no response\n", addr);
    return false;
  }
  if (id != 0x68) { // WHO_AM_I stays 0x68 even when AD0 is high.
    Serial.printf("0x%02X: unexpected WHO_AM_I=0x%02X\n", addr, id);
    return false;
  }
  if (!writeReg(addr, 0x6B, 0x01)) return false; // wake, PLL clock
  delay(100);
  return writeReg(addr, 0x6C, 0) && writeReg(addr, 0x1B, 0)
      && writeReg(addr, 0x1C, 0); // all axes on, +/-250 deg/s, +/-2 g
}

int16_t axis(const uint8_t *p) {
  return static_cast<int16_t>((uint16_t(p[0]) << 8) | p[1]);
}

void setup() {
  Serial.begin(115200);
  delay(1500);
  analogReadResolution(12);
  for (uint8_t pin : flexPins) {
    pinMode(pin, INPUT);
    analogSetPinAttenuation(pin, ADC_11db);
  }
  if (!Wire.begin(sdaPin, sclPin, 100000)) {
    Serial.println("I2C init failed; flex test still active");
    return;
  }
  Wire.setTimeOut(20);
  for (int i = 0; i < 2; ++i) {
    ready[i] = startMPU(addresses[i]);
    Serial.printf("MPU 0x%02X %s\n", addresses[i], ready[i] ? "READY" : "OFFLINE");
  }
}

void loop() {
  Serial.printf("%lu ms | flex", millis());
  for (uint8_t pin : flexPins) {
    analogRead(pin); // discard first conversion after channel change
    Serial.printf(" F%u=%u", pin, analogRead(pin));
  }
  for (int i = 0; i < 2; ++i) {
    if (!ready[i]) continue;
    uint8_t b[14];
    Serial.printf(" | 0x%02X ", addresses[i]);
    if (!readRegs(addresses[i], 0x3B, b, sizeof(b))) {
      Serial.print("READ_ERROR");
      continue;
    }
    // Accel XYZ, temperature (skipped), then gyro XYZ, all big-endian.
    Serial.printf("a[g]=(%.2f,%.2f,%.2f) w[deg/s]=(%.1f,%.1f,%.1f)",
      axis(b)/16384.0, axis(b+2)/16384.0, axis(b+4)/16384.0,
      axis(b+8)/131.0, axis(b+10)/131.0, axis(b+12)/131.0);
  }
  Serial.println();
  delay(100);
}
