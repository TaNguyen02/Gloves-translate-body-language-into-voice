#include <Arduino.h>

// Each ADC pin connects to the junction: 3.3 V -- flex -- ADC -- 10 kOhm -- GND.
constexpr uint8_t flexPins[] = {1, 2, 3, 4, 5};
uint8_t selectedPin = 0;  // 0 shows all five pins.

void printHeader() {
  Serial.print("time_ms");
  for (uint8_t pin : flexPins) {
    if (selectedPin == 0 || selectedPin == pin) {
      Serial.printf(",gpio%u_raw,gpio%u_mV", pin, pin);
    }
  }
  Serial.println();
}

void setup() {
  Serial.begin(115200);
  analogReadResolution(12);
  for (uint8_t pin : flexPins) {
    pinMode(pin, INPUT);
    analogSetPinAttenuation(pin, ADC_11db);
  }
  printHeader();
}

void loop() {
  // Send 1..5 in Serial Monitor to isolate a pin, or 0 to see all pins.
  while (Serial.available()) {
    int key = Serial.read();
    if (key >= '0' && key <= '5') {
      selectedPin = key - '0';
      printHeader();
    }
  }

  Serial.print(millis());
  for (uint8_t pin : flexPins) {
    if (selectedPin != 0 && selectedPin != pin) continue;
    int raw = analogRead(pin);
    uint32_t millivolts = analogReadMilliVolts(pin);
    Serial.printf(",%d,%lu", raw, static_cast<unsigned long>(millivolts));
  }
  Serial.println();
  delay(200);
}
