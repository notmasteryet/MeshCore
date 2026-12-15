// 4-20 mA loop sensor, built on examples/simple_sensor (SensorMesh).
//
// Pull model: the sensor never posts readings on its own. A client's telemetry
// request (app: Telemetry / REQ_TYPE_GET_TELEMETRY_DATA) powers the loop, takes a
// fresh reading (~LOOP_SETTLE_MS) and returns it in the reply as LPP analog
// inputs: ch 2 = mA, ch 3 = engineering units (LOOP_UNITS).
// Every LOOP_SAMPLE_INTERVAL_SECS a background reading feeds the min/max/avg history
// (also pulled by the app) and is checked against the alert limits.
// Push only for alerts: crossing below 'alert lo' / above 'alert hi' (engineering
// units, with LOOP_ALERT_HYST hysteresis) or a loop fault sends one message, and
// one more when it returns to normal. 'alert.to' picks where: the hashtag channel
// (flood, no ACK) and/or the contacts with alert permission (stock SensorMesh
// alert DMs: ACKed, retried; admins get them by default, see 'setperm').
// The PRG button takes a reading shown on serial only.
// Settings: CLI 'loop config' / 'loop set <key> <value>' (serial or remote admin),
// saved to flash; the build flags are only the defaults. The same settings are also
// stock sensor custom vars ('sensor list' / 'sensor get' / 'sensor set', keys loop.* and
// alert.*), listed after the board's own vars. 'telemetry' prints "> <LPP hex>", the
// bytes a telemetry request returns (fresh reading), for USB readers such as MeshSyd.
// Stock SensorMesh behaviour is unchanged (battery alerts to admins, subscriptions).

#include "SensorMesh.h"
#include "LoopReader.h"
#include <esp_sleep.h>
#include <driver/gpio.h>

// light sleep between events; the radio stays in RX and wakes the MCU on a packet
#ifndef LOOP_POWERSAVE
  #define LOOP_POWERSAVE              1
#endif
#ifndef LOOP_AWAKE_AFTER_BOOT_SECS
  #define LOOP_AWAKE_AFTER_BOOT_SECS  60     // serial CLI window after reset (opening the port resets the board)
#endif
#ifndef LOOP_AWAKE_AFTER_SERIAL_SECS
  #define LOOP_AWAKE_AFTER_SERIAL_SECS 60
#endif
#ifndef LOOP_SLEEP_MAX_MS
  #define LOOP_SLEEP_MAX_MS           10000  // wake at least this often for mesh housekeeping
#endif

#ifndef LOOP_SAMPLE_INTERVAL_SECS
  #define LOOP_SAMPLE_INTERVAL_SECS   300    // silent background reading for history; 0 = only on request
#endif
#ifndef LOOP_PIN_BTN
  #define LOOP_PIN_BTN                0      // Heltec V3 PRG button (active LOW)
#endif
#ifndef LOOP_CHANNEL
  #define LOOP_CHANNEL                "#mysens"   // hashtag channel for alerts: key = sha256(name)[0..15]
#endif
#ifndef LOOP_ALERT_LO
  #define LOOP_ALERT_LO               NAN    // default limits (units); NAN = off. Set at runtime: 'alert lo <v>'
#endif
#ifndef LOOP_ALERT_HI
  #define LOOP_ALERT_HI               NAN
#endif
#ifndef LOOP_ALERT_HYST
  #define LOOP_ALERT_HYST             2.0f   // must come back this far inside the limit to re-arm
#endif
#ifndef LOOP_ALERT_TO
  #define LOOP_ALERT_TO               3      // 1 = channel, 2 = contacts (DM + ACK), 3 = both, 0 = off
#endif
#define LOOP_CONFIG_FILE              "/loop_cfg"
#define LOOP_CONFIG_MAGIC             0x4C4F4F32   // "LOO1": bump when AppConfig changes
#define TELEM_CHANNEL_LOOP            2      // LPP channel for loop data

struct AppConfig {
  uint32_t   magic         = LOOP_CONFIG_MAGIC;
  LoopConfig loop;
  float      alert_lo      = LOOP_ALERT_LO;
  float      alert_hi      = LOOP_ALERT_HI;
  float      alert_hyst    = LOOP_ALERT_HYST;
  uint32_t   interval_secs = LOOP_SAMPLE_INTERVAL_SECS;
  char       channel[32]   = LOOP_CHANNEL;
  uint8_t    alert_to      = LOOP_ALERT_TO;
};

enum { ALERT_TO_CHANNEL = 1, ALERT_TO_CONTACTS = 2 };   // bits of AppConfig::alert_to

class MyMesh : public SensorMesh {
public:
  MyMesh(mesh::MainBoard& board, mesh::Radio& radio, mesh::MillisecondClock& ms, mesh::RNG& rng, mesh::RTCClock& rtc, mesh::MeshTables& tables)
     : SensorMesh(board, radio, ms, rng, rtc, tables),
       battery_data(12*24, 5*60),   // 24 hours of battery data, every 5 minutes
       loop_data(12*24, 5*60)       // 24 hours of loop current, every 5 minutes
  {
  }

  void beginLoop(FILESYSTEM* fs) {
    _fs = fs;
    loadConfig();
    loop_reader.begin();
    pinMode(LOOP_PIN_BTN, INPUT_PULLUP);
    btn_prev = digitalRead(LOOP_PIN_BTN);
    next_sample = millis() + 5000;   // first history sample shortly after boot

#if defined(PIN_VEXT_EN) && !defined(DISPLAY_CLASS)
    pinMode(PIN_VEXT_EN, OUTPUT);
    digitalWrite(PIN_VEXT_EN, HIGH);   // Heltec V3 Vext is active LOW: OLED rail off
#endif
  }

  // nothing in progress on our side (reading, button held)
  bool canSleep() const { return !loop_reader.busy() && btn_prev == HIGH; }

  unsigned long msToNextSample() const {
    if (cfg.interval_secs == 0) return LOOP_SLEEP_MAX_MS;
    long ms = (long)(next_sample - millis());
    return ms > 0 ? (unsigned long)ms : 0;
  }

  // called from the main loop(): button, history timer, and the non-blocking reader
  void loopTick() {
    unsigned long now = millis();

    int b = digitalRead(LOOP_PIN_BTN);   // falling edge, debounced
    if (b != btn_prev && now - btn_changed > 30) {
      btn_changed = now;
      btn_prev = b;
      if (b == LOW) loop_reader.start();   // local check, serial only
    }

    if (cfg.interval_secs > 0 && (long)(now - next_sample) >= 0) {
      next_sample = now + cfg.interval_secs * 1000UL;
      loop_reader.start();   // if a reading is already running, its result is used
    }

    if (loop_reader.poll()) { logReading("sample"); checkAlerts(); }
  }

protected:
  /* ========================== custom logic here ========================== */
  Trigger low_batt, critical_batt;
  TimeSeriesData battery_data, loop_data;
  LoopReader loop_reader;
  unsigned long next_sample = 0, btn_changed = 0;
  int  btn_prev = HIGH;
  FILESYSTEM* _fs = NULL;
  mesh::GroupChannel loop_chan;
  AppConfig cfg;
  Trigger loop_alert, loop_normal;   // contact DMs, sent through the stock SensorMesh alert queue
  enum AlertState : uint8_t { AL_NORMAL, AL_LOW, AL_HIGH, AL_FAULT } alert_state = AL_NORMAL;

  // hashtag channel, key derived the same way as the app does it
  void setChannel() {
    memset(loop_chan.secret, 0, sizeof(loop_chan.secret));
    mesh::Utils::sha256(loop_chan.secret, 16, (const uint8_t*)cfg.channel, strlen(cfg.channel));
    mesh::Utils::sha256(loop_chan.hash, sizeof(loop_chan.hash), loop_chan.secret, 16);
  }
  void applyConfig() {
    loop_reader.cfg = cfg.loop;
    setChannel();
  }
  void loadConfig() {
    File f = _fs->open(LOOP_CONFIG_FILE, "r");
    if (f) {
      AppConfig c;
      if (f.read((uint8_t*)&c, sizeof(c)) == sizeof(c) && c.magic == LOOP_CONFIG_MAGIC) {
        c.channel[sizeof(c.channel) - 1] = 0;
        c.loop.units[sizeof(c.loop.units) - 1] = 0;
        cfg = c;
      }
      f.close();
    }
    applyConfig();
  }
  void saveConfig() {
    File f = _fs->open(LOOP_CONFIG_FILE, "w");
    if (f) { f.write((const uint8_t*)&cfg, sizeof(cfg)); f.close(); }
    applyConfig();
  }

  void showConfig(char* reply) {   // reply is 160 bytes
    const LoopConfig& l = cfg.loop;
    snprintf(reply, 160, "lo=%g hi=%g units=%s shunt=%g gain=%g offset=%g settle=%lu interval=%lu "
             "alert.lo=%g alert.hi=%g hyst=%g channel=%s alert.to=%s",
             l.range_lo, l.range_hi, l.units, l.shunt_ohms, l.cal_gain, l.cal_offset, (unsigned long)l.settle_ms,
             (unsigned long)cfg.interval_secs, cfg.alert_lo, cfg.alert_hi, cfg.alert_hyst, cfg.channel, alertToName(cfg.alert_to));
  }

  static const char* alertToName(uint8_t v) {
    switch (v) { case 0: return "off"; case 1: return "channel"; case 2: return "contacts"; default: return "both"; }
  }

  // 'loop set <key> <value>'; returns false on unknown key / bad value
  bool setKey(const char* key, const char* val) {
    char* end;
    bool off = strcmp(val, "off") == 0 || strcmp(val, "nan") == 0;
    float f = off ? NAN : strtof(val, &end);
    bool num = off || (end != val && *end == 0);
    LoopConfig& l = cfg.loop;
    if      (strcmp(key, "lo") == 0       && num && !off) l.range_lo = f;
    else if (strcmp(key, "hi") == 0       && num && !off) l.range_hi = f;
    else if (strcmp(key, "shunt") == 0    && num && f > 1) l.shunt_ohms = f;
    else if (strcmp(key, "gain") == 0     && num && f > 0.5f && f < 2) l.cal_gain = f;
    else if (strcmp(key, "offset") == 0   && num && fabsf(f) < 2) l.cal_offset = f;
    else if (strcmp(key, "settle") == 0   && num && f >= 0 && f <= 10000) l.settle_ms = (uint32_t)f;
    else if (strcmp(key, "interval") == 0 && num && f >= 0 && f <= 86400) {
      cfg.interval_secs = (uint32_t)f;
      next_sample = millis();   // apply now
    }
    else if (strcmp(key, "alert.lo") == 0 && num) cfg.alert_lo = f;
    else if (strcmp(key, "alert.hi") == 0 && num) cfg.alert_hi = f;
    else if (strcmp(key, "hyst") == 0     && num && f >= 0) cfg.alert_hyst = f;
    else if (strcmp(key, "units") == 0    && *val && strlen(val) < sizeof(l.units) && !strchr(val, ' ')) strcpy(l.units, val);
    else if (strcmp(key, "channel") == 0  && val[0] == '#' && strlen(val) < sizeof(cfg.channel)) strcpy(cfg.channel, val);
    else if (strcmp(key, "alert.to") == 0) {
      int v = -1;
      for (int i = 0; i < 4; i++) if (strcmp(val, alertToName(i)) == 0) v = i;
      if (v < 0) return false;
      cfg.alert_to = v;
    }
    else return false;
    saveConfig();   // alert state is kept: the next reading re-evaluates it, so no repeat alerts
    return true;
  }

  // post "<node name>: <text>" to the alert channel
  void sendToChannel(const char* text) {
    uint8_t data[MAX_PACKET_PAYLOAD];
    uint32_t ts = getRTCClock()->getCurrentTimeUnique();
    memcpy(data, &ts, 4);
    data[4] = 0;   // TXT_TYPE_PLAIN
    const int max_len = MAX_GROUP_DATA_LENGTH - 5;
    int len = snprintf((char*)&data[5], max_len + 1, "%s: %s", getNodeName(), text);
    if (len < 0) return;
    if (len > max_len) len = max_len;
    auto pkt = createGroupDatagram(PAYLOAD_TYPE_GRP_TXT, loop_chan, data, 5 + len);
    if (pkt) {
      sendFloodDefaultScope(pkt);   // default region scope, like the stock alerts
      Serial.printf("sent to %s: %s\n", cfg.channel, (const char*)&data[5]);
    }
  }

  // edge-triggered: one message on entering an alert state, one on returning to normal
  void checkAlerts() {
    const LoopReader::Reading& r = loop_reader.last();
    if (!r.valid) return;
    AlertState next = alert_state;
    if (r.status != LoopReader::LOOP_OK) {
      next = AL_FAULT;
    } else {
      float v = r.value;
      float alert_lo = cfg.alert_lo, alert_hi = cfg.alert_hi;
      bool lo = !isnan(alert_lo), hi = !isnan(alert_hi);
      if (lo && v < alert_lo) next = AL_LOW;
      else if (hi && v > alert_hi) next = AL_HIGH;
      else if (alert_state == AL_FAULT) next = AL_NORMAL;
      else if (alert_state == AL_LOW && (!lo || v >= alert_lo + cfg.alert_hyst)) next = AL_NORMAL;
      else if (alert_state == AL_HIGH && (!hi || v <= alert_hi - cfg.alert_hyst)) next = AL_NORMAL;
    }
    if (next == alert_state) return;
    alert_state = next;

    char text[96], msg[128];
    loop_reader.format(text, sizeof(text));
    switch (next) {
      case AL_LOW:    snprintf(msg, sizeof(msg), "ALERT low (< %g %s): %s", cfg.alert_lo, cfg.loop.units, text); break;
      case AL_HIGH:   snprintf(msg, sizeof(msg), "ALERT high (> %g %s): %s", cfg.alert_hi, cfg.loop.units, text); break;
      case AL_FAULT:  snprintf(msg, sizeof(msg), "ALERT %s", text); break;
      default:        snprintf(msg, sizeof(msg), "normal: %s", text); break;
    }
    if (cfg.alert_to & ALERT_TO_CHANNEL) sendToChannel(msg);
    if (cfg.alert_to & ALERT_TO_CONTACTS) {
      // a Trigger is queued while its condition is true; clear the other one first
      bool bad = next != AL_NORMAL;
      alertIf(false, bad ? loop_normal : loop_alert, HIGH_PRI_ALERT, "");
      alertIf(false, bad ? loop_alert : loop_normal, HIGH_PRI_ALERT, "");   // re-arm for the new text
      alertIf(true, bad ? loop_alert : loop_normal, bad ? HIGH_PRI_ALERT : LOW_PRI_ALERT, msg);
      Serial.printf("alert DM queued: %s\n", msg);
    }
  }

  void logReading(const char* why) {
    char text[96];
    loop_reader.format(text, sizeof(text));
    Serial.printf("loop (%s): %s (adc %lu mV)\n", why, text, (unsigned long)loop_reader.last().adc_mv);
  }

  // pull: a client asked for telemetry, so take a fresh reading before the reply is built
  void onTelemetryRequest() override {
    if (loop_reader.readBlocking()) { logReading("request"); checkAlerts(); }
  }

  void onSensorDataRead() override {
    float batt_voltage = getVoltage(TELEM_CHANNEL_SELF);

    battery_data.recordData(getRTCClock(), batt_voltage);
    if (loop_reader.last().valid) loop_data.recordData(getRTCClock(), loop_reader.last().mA);
    alertIf(batt_voltage < 3.4f, critical_batt, HIGH_PRI_ALERT, "Battery is critical!");
    alertIf(batt_voltage < 3.6f, low_batt, LOW_PRI_ALERT, "Battery is low");
  }

  // loop reading in telemetry (fresh when it is a client request, see onTelemetryRequest)
  void addCustomTelemetry(CayenneLPP& lpp) override {
    if (!loop_reader.last().valid) return;
    lpp.addAnalogInput(TELEM_CHANNEL_LOOP, loop_reader.last().mA);          // ch 2: mA
    lpp.addAnalogInput(TELEM_CHANNEL_LOOP + 1, loop_reader.last().value);   // ch 3: engineering units (psi), +/-327.67 max
    lpp.addDigitalInput(TELEM_CHANNEL_LOOP + 2, alert_state);                // ch 4: 0 normal, 1 low, 2 high, 3 fault
    lpp.addVoltage(TELEM_CHANNEL_LOOP + 3, loop_reader.last().adc_mv / 1000.0f);   // ch 5: raw shunt voltage, V
  }

  int querySeriesData(uint32_t start_secs_ago, uint32_t end_secs_ago, MinMaxAvg dest[], int max_num) override {
    battery_data.calcMinMaxAvg(getRTCClock(), start_secs_ago, end_secs_ago, &dest[0], TELEM_CHANNEL_SELF, LPP_VOLTAGE);
    if (max_num < 2) return 1;
    loop_data.calcMinMaxAvg(getRTCClock(), start_secs_ago, end_secs_ago, &dest[1], TELEM_CHANNEL_LOOP, LPP_ANALOG_INPUT);
    return 2;
  }

  // custom vars: sensor-var name -> 'loop set' key
  struct VarMap { const char* var; const char* key; };
  static const VarMap* vars(int& n) {
    static const VarMap v[] = {
      { "loop.lo", "lo" }, { "loop.hi", "hi" }, { "loop.units", "units" }, { "loop.shunt", "shunt" },
      { "loop.gain", "gain" }, { "loop.offset", "offset" }, { "loop.settle", "settle" },
      { "loop.interval", "interval" }, { "alert.lo", "alert.lo" }, { "alert.hi", "alert.hi" },
      { "alert.hyst", "hyst" }, { "alert.channel", "channel" }, { "alert.to", "alert.to" },
    };
    n = sizeof(v) / sizeof(v[0]);
    return v;
  }
  int numVars() const { int n; vars(n); return sensors.getNumSettings() + n; }
  const char* varName(int i) const {
    int base = sensors.getNumSettings();
    if (i < base) return sensors.getSettingName(i);
    int n; const VarMap* v = vars(n);
    return i - base < n ? v[i - base].var : NULL;
  }
  const char* varValue(int i) {
    int base = sensors.getNumSettings();
    if (i < base) return sensors.getSettingValue(i);
    int n; const VarMap* v = vars(n);
    if (i - base >= n) return NULL;
    static char buf[40];
    const char* k = v[i - base].key;
    const LoopConfig& l = cfg.loop;
    if      (!strcmp(k, "lo"))       snprintf(buf, sizeof(buf), "%g", l.range_lo);
    else if (!strcmp(k, "hi"))       snprintf(buf, sizeof(buf), "%g", l.range_hi);
    else if (!strcmp(k, "units"))    snprintf(buf, sizeof(buf), "%s", l.units);
    else if (!strcmp(k, "shunt"))    snprintf(buf, sizeof(buf), "%g", l.shunt_ohms);
    else if (!strcmp(k, "gain"))     snprintf(buf, sizeof(buf), "%g", l.cal_gain);
    else if (!strcmp(k, "offset"))   snprintf(buf, sizeof(buf), "%g", l.cal_offset);
    else if (!strcmp(k, "settle"))   snprintf(buf, sizeof(buf), "%lu", (unsigned long)l.settle_ms);
    else if (!strcmp(k, "interval")) snprintf(buf, sizeof(buf), "%lu", (unsigned long)cfg.interval_secs);
    else if (!strcmp(k, "alert.lo")) isnan(cfg.alert_lo) ? (void)strcpy(buf, "off") : (void)snprintf(buf, sizeof(buf), "%g", cfg.alert_lo);
    else if (!strcmp(k, "alert.hi")) isnan(cfg.alert_hi) ? (void)strcpy(buf, "off") : (void)snprintf(buf, sizeof(buf), "%g", cfg.alert_hi);
    else if (!strcmp(k, "hyst"))     snprintf(buf, sizeof(buf), "%g", cfg.alert_hyst);
    else if (!strcmp(k, "channel"))  snprintf(buf, sizeof(buf), "%s", cfg.channel);
    else                             snprintf(buf, sizeof(buf), "%s", alertToName(cfg.alert_to));
    return buf;
  }

  // same as CommonCLI 'sensor list/get/set', over the board's vars plus ours
  bool handleSensorVars(char* command, char* reply) {
    if (strncmp(command, "sensor get ", 11) == 0) {
      const char* key = command + 11;
      for (int i = 0; i < numVars(); i++) {
        const char* name = varName(i);
        if (name && strcmp(name, key) == 0) { snprintf(reply, 160, "> %s", varValue(i)); return true; }
      }
      strcpy(reply, "null");
      return true;
    }
    if (strncmp(command, "sensor set ", 11) == 0) {
      char* key = command + 11;
      char* val = strchr(key, ' ');
      if (val) { *val++ = 0; while (*val == ' ') val++; }
      int n; const VarMap* v = vars(n);
      for (int i = 0; i < n; i++) {
        if (strcmp(v[i].var, key) == 0) {
          strcpy(reply, val && setKey(v[i].key, val) ? "ok" : "bad value");
          return true;
        }
      }
      if (val) val[-1] = ' ';   // not ours: restore and let CommonCLI handle it
      return false;
    }
    if (strncmp(command, "sensor list", 11) == 0 && (command[11] == 0 || command[11] == ' ')) {
      int start = command[11] ? atoi(command + 12) : 0;
      int end = numVars();
      if (start >= end) { strcpy(reply, "no custom var"); return true; }
      const int reply_max = 160, next_reserve = 16;
      char* dp = reply;
      sprintf(dp, "%d vars\n", end);
      dp = strchr(dp, 0);
      int i;
      for (i = start; i < end; i++) {
        const char* name = varName(i);
        const char* value = varValue(i);
        if (name == NULL) name = "?";
        if (value == NULL) value = "";
        int room = reply_max - next_reserve - (int)(dp - reply);
        int need = snprintf(NULL, 0, "%s=%s\n", name, value);
        if (need >= room && i > start) break;
        snprintf(dp, room, "%s=%s\n", name, value);
        dp = strchr(dp, 0);
        if (need >= room) { i++; break; }
      }
      if (i < end) snprintf(dp, reply_max - (int)(dp - reply), "... next:%d", i);
      else if (dp > reply && *(dp - 1) == '\n') *(dp - 1) = 0;
      return true;
    }
    return false;
  }

  // 'telemetry': fresh reading, then "> " + the LPP bytes a telemetry request returns, as hex
  void telemetryHex(char* reply) {
    onTelemetryRequest();
    CayenneLPP lpp(MAX_PACKET_PAYLOAD - 4);
    lpp.addVoltage(TELEM_CHANNEL_SELF, (float)board.getBattMilliVolts() / 1000.0f);
    sensors.querySensors(0xFF, lpp);
    float temperature = board.getMCUTemperature();
    if (!isnan(temperature)) lpp.addTemperature(TELEM_CHANNEL_SELF, temperature);
    addCustomTelemetry(lpp);
    char* dp = reply;
    *dp++ = '>'; *dp++ = ' ';
    int n = lpp.getSize();
    if (n > (160 - 3) / 2) n = (160 - 3) / 2;   // reply buffer is 160 bytes
    for (int i = 0; i < n; i++) dp += sprintf(dp, "%02x", lpp.getBuffer()[i]);
    *dp = 0;
  }

  bool handleCustomCommand(uint32_t sender_timestamp, char* command, char* reply) override {
    if (handleSensorVars(command, reply)) return true;
    if (strcmp(command, "telemetry") == 0) {
      telemetryHex(reply);
      return true;
    }
    if (strcmp(command, "loop") == 0) {            // last reading
      loop_reader.format(reply, 160, true);
      return true;
    }
    if (strcmp(command, "loop read") == 0) {       // fresh reading (blocks ~1 s)
      if (!loop_reader.readBlocking()) { strcpy(reply, "read failed"); return true; }
      loop_reader.format(reply, 160, true);
      return true;
    }
    if (strcmp(command, "loop config") == 0) {
      showConfig(reply);
      return true;
    }
    if (strcmp(command, "loop defaults") == 0) {   // back to the build-flag defaults
      cfg = AppConfig();
      saveConfig();
      strcpy(reply, "OK, defaults restored");
      return true;
    }
    if (strncmp(command, "loop set ", 9) == 0) {
      char* key = &command[9];
      char* val = strchr(key, ' ');
      if (val == NULL) { strcpy(reply, "usage: loop set <key> <value>"); return true; }
      *val++ = 0;
      while (*val == ' ') val++;
      if (setKey(key, val)) showConfig(reply);
      else snprintf(reply, 160, "bad key/value. keys: lo hi units shunt gain offset settle interval alert.lo alert.hi hyst channel alert.to(channel|contacts|both|off)");
      return true;
    }
    // shortcuts: 'alert' shows the limits, 'alert lo 20', 'alert hi off'
    if (strcmp(command, "alert") == 0) {
      snprintf(reply, 160, "lo %g, hi %g %s (nan = off), hyst %g, state %d",
               cfg.alert_lo, cfg.alert_hi, cfg.loop.units, cfg.alert_hyst, alert_state);
      return true;
    }
    if (strncmp(command, "alert lo ", 9) == 0 || strncmp(command, "alert hi ", 9) == 0) {
      if (setKey(command[6] == 'l' ? "alert.lo" : "alert.hi", &command[9])) showConfig(reply);
      else strcpy(reply, "bad value (number or off)");
      return true;
    }
    return false;
  }
  /* ======================================================================= */
};

StdRNG fast_rng;
SimpleMeshTables tables;

MyMesh the_mesh(board, radio_driver, *new ArduinoMillis(), fast_rng, rtc_clock, tables);

void halt() {
  while (1) ;
}

static char command[160];

void setup() {
  Serial.begin(115200);
  delay(1000);

  board.begin();

#ifdef HAS_EXTERNAL_WATCHDOG
  external_watchdog.begin();
#endif

#ifdef DISPLAY_CLASS
  if (display.begin()) {
    display.startFrame();
    display.print("Please wait...");
    display.endFrame();
  }
#endif

  if (!radio_init()) { halt(); }

  fast_rng.begin(radio_driver.getRngSeed());

  FILESYSTEM* fs;
#if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
  InternalFS.begin();
  fs = &InternalFS;
  IdentityStore store(InternalFS, "");
#elif defined(ESP32)
  SPIFFS.begin(true);
  fs = &SPIFFS;
  IdentityStore store(SPIFFS, "/identity");
#elif defined(RP2040_PLATFORM)
  LittleFS.begin();
  fs = &LittleFS;
  IdentityStore store(LittleFS, "/identity");
  store.begin();
#else
  #error "need to define filesystem"
#endif
  if (!store.load("_main", the_mesh.self_id)) {
    MESH_DEBUG_PRINTLN("Generating new keypair");
    the_mesh.self_id = radio_new_identity();   // create new random identity
    int count = 0;
    while (count < 10 && (the_mesh.self_id.pub_key[0] == 0x00 || the_mesh.self_id.pub_key[0] == 0xFF)) {  // reserved id hashes
      the_mesh.self_id = radio_new_identity(); count++;
    }
    store.save("_main", the_mesh.self_id);
  }

  Serial.print("Sensor ID: ");
  mesh::Utils::printHex(Serial, the_mesh.self_id.pub_key, PUB_KEY_SIZE); Serial.println();

  command[0] = 0;

  sensors.begin();

  the_mesh.begin(fs);
  the_mesh.beginLoop(fs);

#ifdef DISPLAY_CLASS
  ui_task.begin(the_mesh.getNodePrefs(), FIRMWARE_BUILD_DATE, FIRMWARE_VERSION, "< Loop Sensor >");
#endif

  // send out initial zero hop Advertisement to the mesh
#if ENABLE_ADVERT_ON_BOOT == 1
  the_mesh.sendSelfAdvertisement(16000, false);
#endif
}

void loop() {
  int len = strlen(command);
  if (len >= (int)sizeof(command)) {   // keep within bounds (see simple_sensor)
    command[0] = 0;
    len = 0;
  }
  while (Serial.available() && len < sizeof(command)-1) {
    char c = Serial.read();
    if (c != '\n') {
      command[len++] = c;
      command[len] = 0;
    }
    Serial.print(c);
  }
  if (len == sizeof(command)-1) {  // buffer full: treat as a completed line
    command[sizeof(command)-2] = '\r';
    command[sizeof(command)-1] = 0;
  }

  if (len > 0 && command[len - 1] == '\r') {  // received complete line
    command[len - 1] = 0;
    char reply[160];
    the_mesh.handleCommand(NULL, 0, command, reply);  // NOTE: there is no sender_timestamp via serial!
    if (reply[0]) {
      Serial.print("  -> "); Serial.println(reply);
    }
    command[0] = 0;
  }

  board.loop();

  the_mesh.loop();
  the_mesh.loopTick();
  sensors.loop();
#ifdef DISPLAY_CLASS
  ui_task.loop();
#endif
  rtc_clock.tick();
#ifdef HAS_EXTERNAL_WATCHDOG
  external_watchdog.loop();
#endif

#if LOOP_POWERSAVE
  static unsigned long awake_until = LOOP_AWAKE_AFTER_BOOT_SECS * 1000UL;
  if (len > 0) awake_until = millis() + LOOP_AWAKE_AFTER_SERIAL_SECS * 1000UL;   // someone is typing

  if ((long)(millis() - awake_until) >= 0 && !the_mesh.hasPendingWork() && the_mesh.canSleep()) {
    unsigned long ms = the_mesh.msToNextSample();
    if (ms > LOOP_SLEEP_MAX_MS) ms = LOOP_SLEEP_MAX_MS;
    if (ms >= 5) {
      Serial.flush();
      esp_sleep_enable_timer_wakeup((uint64_t)ms * 1000ULL);
      gpio_wakeup_enable((gpio_num_t)LOOP_PIN_BTN, GPIO_INTR_LOW_LEVEL);   // button press wakes us
      board.sleep(0);   // light sleep until radio DIO1, timer or button
      gpio_wakeup_disable((gpio_num_t)LOOP_PIN_BTN);
    }
  }
#endif
}
