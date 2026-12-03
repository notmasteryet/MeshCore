#pragma once

#include <Arduino.h>
#include <SPI.h>
#include <helpers/ESP32Board.h>

#ifndef WS_VBAT_MULT
  #define WS_VBAT_MULT 2.07f   // 1M:1M divider; 2.07 calibrated in the Meshtastic port (4.20 V read as 4.06 V at 2.0)
#endif

// Waveshare ESP32-C6-LCD-1.47 + SX1262, pocket build.
// Pin map from the Meshtastic port: notmasteryet/firmware, branch esp32c6-lcd147, variants/esp32c6/ws_lcd147.
// The display (CS 14) and the SX1262 (CS 4) share SPI2 (SCK 7, MOSI 6, MISO 5).
class WSC6Board : public ESP32Board {
public:
  void begin() {
    ESP32Board::begin();
    // Start the shared bus before the display claims it (same order as Meshtastic), and park both CS lines high.
    pinMode(P_LORA_NSS, OUTPUT);  digitalWrite(P_LORA_NSS, HIGH);
    pinMode(PIN_TFT_CS, OUTPUT);  digitalWrite(PIN_TFT_CS, HIGH);
    SPI.begin(P_LORA_SCLK, P_LORA_MISO, P_LORA_MOSI);
#ifdef PIN_NEOPIXEL
    neopixelWrite(PIN_NEOPIXEL, 0, 0, 0);
#endif
#ifdef MESH_DEBUG
    Serial.printf("WSC6: battery %u mV\n", getBattMilliVolts());
#endif
  }

  uint16_t getBattMilliVolts() override {
    analogReadResolution(12);
    analogReadMilliVolts(PIN_VBAT_ADC);   // discard first sample (high-impedance divider)
    uint32_t raw = 0;
    for (int i = 0; i < 16; i++) raw += analogReadMilliVolts(PIN_VBAT_ADC);
    return (uint16_t)((raw / 16) * WS_VBAT_MULT);
  }

  const char* getManufacturerName() const override {
    return "WS C6 LCD1.47";
  }
};
