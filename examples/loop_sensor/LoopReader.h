#pragma once

// Reads a 2-wire 4-20 mA transmitter powered from a switched boost converter.
//
//   GPIO LOOP_PIN_BOOST_EN -> boost EN (100k pull-down, boost off by default)
//   GPIO LOOP_PIN_LOOP_EN  -> NPN base (10k), NPN pulls PNP high-side loop switch on
//   GPIO LOOP_PIN_ADC      <- top of low-side shunt, via 1k + 100nF to GND
//
// Non-blocking: start() powers up, poll() advances the state machine and
// returns true once a reading is complete (power is already off by then).

#include <Arduino.h>

#ifndef LOOP_PIN_ADC
  #define LOOP_PIN_ADC          2      // ADC1_CH1
#endif
#ifndef LOOP_PIN_BOOST_EN
  #define LOOP_PIN_BOOST_EN     5
#endif
#ifndef LOOP_PIN_LOOP_EN
  #define LOOP_PIN_LOOP_EN      6      // -1 if one GPIO drives both boost EN and loop switch
#endif
#ifndef LOOP_SHUNT_OHMS
  #define LOOP_SHUNT_OHMS       120.0f
#endif
#ifndef LOOP_BOOST_SETTLE_MS
  #define LOOP_BOOST_SETTLE_MS  10     // boost output rise before closing the loop
#endif
#ifndef LOOP_SETTLE_MS
  #define LOOP_SETTLE_MS        1000   // transmitter warm-up, check its datasheet
#endif
#ifndef LOOP_SAMPLES
  #define LOOP_SAMPLES          64
#endif
#ifndef LOOP_CAL_GAIN
  #define LOOP_CAL_GAIN         1.0f   // trim against a meter: true_mA / reported_mA
#endif
#ifndef LOOP_CAL_OFFSET_MA
  #define LOOP_CAL_OFFSET_MA    0.0f
#endif
// engineering units: 4 mA -> LOOP_RANGE_LO, 20 mA -> LOOP_RANGE_HI
#ifndef LOOP_RANGE_LO
  #define LOOP_RANGE_LO         0.0f
#endif
#ifndef LOOP_RANGE_HI
  #define LOOP_RANGE_HI         100.0f
#endif
#ifndef LOOP_UNITS
  #define LOOP_UNITS            "%"
#endif

// runtime settings (defaults from the build flags above; main.cpp persists and edits them)
struct LoopConfig {
  float    shunt_ohms   = LOOP_SHUNT_OHMS;
  float    cal_gain     = LOOP_CAL_GAIN;
  float    cal_offset   = LOOP_CAL_OFFSET_MA;
  float    range_lo     = LOOP_RANGE_LO;
  float    range_hi     = LOOP_RANGE_HI;
  uint32_t settle_ms    = LOOP_SETTLE_MS;
  char     units[8]     = LOOP_UNITS;
};

class LoopReader {
public:
  LoopConfig cfg;

  enum Status : uint8_t { LOOP_OK, LOOP_OPEN, LOOP_UNDER, LOOP_OVER };

  struct Reading {
    bool     valid;
    float    mA;
    float    value;     // scaled to LOOP_RANGE_LO..HI
    uint32_t adc_mv;
    Status   status;
  };

  void begin();
  bool start();                      // false if a reading is already in progress
  bool poll();                       // true when a new reading just completed
  bool readBlocking();               // start (or finish the running) reading and wait for it, ~LOOP_SETTLE_MS
  bool busy() const { return _state != IDLE; }
  const Reading& last() const { return _last; }
  void format(char* dest, size_t size, bool with_adc = false) const;   // "52.3 psi (12.37 mA) OK"; with_adc: "(12.37 mA, adc 1484 mV)"

  static const char* statusName(Status s);

private:
  enum State : uint8_t { IDLE, BOOST_ON, LOOP_ON } _state = IDLE;
  unsigned long _t = 0;
  Reading _last = {};

  void powerOff();
  void sample();
};
