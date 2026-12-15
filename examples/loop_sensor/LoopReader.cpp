#include "LoopReader.h"

// NAMUR NE43 limits
#define LOOP_OPEN_BELOW_MA    1.0f    // no current: broken wire, no loop power
#define LOOP_UNDER_BELOW_MA   3.6f
#define LOOP_OVER_ABOVE_MA    21.0f

void LoopReader::begin() {
  pinMode(LOOP_PIN_BOOST_EN, OUTPUT);
  digitalWrite(LOOP_PIN_BOOST_EN, LOW);
#if LOOP_PIN_LOOP_EN >= 0
  pinMode(LOOP_PIN_LOOP_EN, OUTPUT);
  digitalWrite(LOOP_PIN_LOOP_EN, LOW);
#endif
  analogReadResolution(12);
  analogSetPinAttenuation(LOOP_PIN_ADC, ADC_11db);   // ~0..3.1 V, best linearity 0.15..2.5 V
  _state = IDLE;
}

bool LoopReader::start() {
  if (_state != IDLE) return false;
  digitalWrite(LOOP_PIN_BOOST_EN, HIGH);
  _t = millis();
  _state = BOOST_ON;
  return true;
}

void LoopReader::powerOff() {
#if LOOP_PIN_LOOP_EN >= 0
  digitalWrite(LOOP_PIN_LOOP_EN, LOW);
#endif
  digitalWrite(LOOP_PIN_BOOST_EN, LOW);
  _state = IDLE;
}

void LoopReader::sample() {
  uint32_t sum = 0;
  for (int i = 0; i < LOOP_SAMPLES; i++) {
    sum += analogReadMilliVolts(LOOP_PIN_ADC);   // eFuse-calibrated
  }
  float mv = (float)sum / LOOP_SAMPLES;
  float mA = (mv / cfg.shunt_ohms) * cfg.cal_gain + cfg.cal_offset;   // mV / ohm = mA

  _last.valid  = true;
  _last.adc_mv = (uint32_t)(mv + 0.5f);
  _last.mA     = mA;
  _last.value  = cfg.range_lo + (mA - 4.0f) * (cfg.range_hi - cfg.range_lo) / 16.0f;
  if (mA < LOOP_OPEN_BELOW_MA)       _last.status = LOOP_OPEN;
  else if (mA < LOOP_UNDER_BELOW_MA) _last.status = LOOP_UNDER;
  else if (mA > LOOP_OVER_ABOVE_MA)  _last.status = LOOP_OVER;
  else                               _last.status = LOOP_OK;
}

bool LoopReader::poll() {
  switch (_state) {
    case BOOST_ON:
      if (millis() - _t >= LOOP_BOOST_SETTLE_MS) {
#if LOOP_PIN_LOOP_EN >= 0
        digitalWrite(LOOP_PIN_LOOP_EN, HIGH);
#endif
        _t = millis();
        _state = LOOP_ON;
      }
      break;
    case LOOP_ON:
      if (millis() - _t >= cfg.settle_ms) {
        sample();
        powerOff();
        return true;
      }
      break;
    default:
      break;
  }
  return false;
}

bool LoopReader::readBlocking() {
  start();   // no-op if one is already running
  unsigned long t0 = millis();
  while (!poll()) {
    if (millis() - t0 > LOOP_BOOST_SETTLE_MS + cfg.settle_ms + 500) { powerOff(); return false; }
    delay(2);
  }
  return true;
}

const char* LoopReader::statusName(Status s) {
  switch (s) {
    case LOOP_OK:    return "OK";
    case LOOP_OPEN:  return "FAULT: open loop";
    case LOOP_UNDER: return "FAULT: under-range";
    case LOOP_OVER:  return "FAULT: over-range";
  }
  return "?";
}

void LoopReader::format(char* dest, size_t size, bool with_adc) const {
  char adc[24] = "";
  if (with_adc) snprintf(adc, sizeof(adc), "adc %lu mV", (unsigned long)_last.adc_mv);
  if (!_last.valid) {
    snprintf(dest, size, "no reading yet");
  } else if (_last.status == LOOP_OK) {
    snprintf(dest, size, "%.1f %s (%.2f mA%s%s) OK", _last.value, cfg.units, _last.mA, with_adc ? ", " : "", adc);
  } else if (with_adc) {
    snprintf(dest, size, "%.2f mA (%s) %s", _last.mA, adc, statusName(_last.status));
  } else {
    snprintf(dest, size, "%.2f mA %s", _last.mA, statusName(_last.status));
  }
}
