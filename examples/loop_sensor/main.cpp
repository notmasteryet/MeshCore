// 4-20 mA loop sensor, built on examples/simple_sensor (SensorMesh).
//
// Takes a reading every LOOP_REPORT_INTERVAL_SECS and when the button is pressed,
// and posts it to the LOOP_CHANNEL hashtag channel (flood, no ACK).
// A loop fault is posted once and re-armed when the loop recovers.
// Battery alerts still go as DMs to admin-logged contacts (stock sensor behaviour).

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

#ifndef LOOP_REPORT_INTERVAL_SECS
  #define LOOP_REPORT_INTERVAL_SECS   60
#endif
#ifndef LOOP_PIN_BTN
  #define LOOP_PIN_BTN                0      // Heltec V3 PRG button (active LOW)
#endif
#ifndef LOOP_BTN_MIN_GAP_MS
  #define LOOP_BTN_MIN_GAP_MS         5000   // ignore presses closer together than this
#endif
#ifndef LOOP_CHANNEL
  #define LOOP_CHANNEL                "#mysens"   // hashtag channel: key = sha256(name)[0..15]
#endif
#define TELEM_CHANNEL_LOOP            2      // LPP channel for loop data

class MyMesh : public SensorMesh {
public:
  MyMesh(mesh::MainBoard& board, mesh::Radio& radio, mesh::MillisecondClock& ms, mesh::RNG& rng, mesh::RTCClock& rtc, mesh::MeshTables& tables)
     : SensorMesh(board, radio, ms, rng, rtc, tables),
       battery_data(12*24, 5*60),   // 24 hours of battery data, every 5 minutes
       loop_data(12*24, 5*60)       // 24 hours of loop current, every 5 minutes
  {
  }

  void beginLoop() {
    // hashtag channel, derived the same way as the app does it
    memset(loop_chan.secret, 0, sizeof(loop_chan.secret));
    mesh::Utils::sha256(loop_chan.secret, 16, (const uint8_t*)LOOP_CHANNEL, strlen(LOOP_CHANNEL));
    mesh::Utils::sha256(loop_chan.hash, sizeof(loop_chan.hash), loop_chan.secret, 16);
    loop_reader.begin();
    pinMode(LOOP_PIN_BTN, INPUT_PULLUP);
    btn_prev = digitalRead(LOOP_PIN_BTN);
    next_report = millis() + LOOP_REPORT_INTERVAL_SECS * 1000UL;   // first report after one interval, not at boot

#if defined(PIN_VEXT_EN) && !defined(DISPLAY_CLASS)
    pinMode(PIN_VEXT_EN, OUTPUT);
    digitalWrite(PIN_VEXT_EN, HIGH);   // Heltec V3 Vext is active LOW: OLED rail off
#endif
  }

  // nothing in progress on our side (reading, button held)
  bool canSleep() const { return !loop_reader.busy() && btn_prev == HIGH; }

  unsigned long msToNextReport() const {
    long ms = (long)(next_report - millis());
    return ms > 0 ? (unsigned long)ms : 0;
  }

  // called from the main loop(): button, timer, and the non-blocking reader
  void loopTick() {
    unsigned long now = millis();

    int b = digitalRead(LOOP_PIN_BTN);   // falling edge, debounced
    if (b != btn_prev && now - btn_changed > 30) {
      btn_changed = now;
      btn_prev = b;
      if (b == LOW && now - last_btn_send >= LOOP_BTN_MIN_GAP_MS) {
        last_btn_send = now;
        requestReading(true);
      }
    }

    if ((long)(now - next_report) >= 0) {
      next_report = now + LOOP_REPORT_INTERVAL_SECS * 1000UL;
      requestReading(false);
    }

    if (loop_reader.poll()) onLoopReading();
  }

protected:
  /* ========================== custom logic here ========================== */
  Trigger low_batt, critical_batt;
  mesh::GroupChannel loop_chan;
  bool fault_sent = false;
  TimeSeriesData battery_data, loop_data;
  LoopReader loop_reader;
  unsigned long next_report = 0, btn_changed = 0, last_btn_send = 0;
  int  btn_prev = HIGH;
  bool pending_report = false, pending_button = false, quiet = false;

  void requestReading(bool from_button) {
    if (from_button) pending_button = true; else pending_report = true;
    loop_reader.start();   // if a reading is already running, its result is used
  }

  // post "<node name>: <text>" to the loop channel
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
      sendFlood(pkt);
      Serial.printf("sent to %s: %s\n", LOOP_CHANNEL, (const char*)&data[5]);
    }
  }

  void onLoopReading() {
    const LoopReader::Reading& r = loop_reader.last();
    char text[96];
    loop_reader.format(text, sizeof(text));
    Serial.printf("loop: %s (adc %lu mV)\n", text, (unsigned long)r.adc_mv);

    if (quiet) {   // 'loop read' CLI command: serial only
      quiet = false;
      if (!pending_button && !pending_report) return;
    }

    bool fault = r.status != LoopReader::LOOP_OK;
    if (pending_button) {
      strncat(text, " (button)", sizeof(text) - strlen(text) - 1);
      sendToChannel(text);                 // button: always sent
    } else if (pending_report && (!fault || !fault_sent)) {
      sendToChannel(text);                 // periodic; a fault is posted once until the loop recovers
    }
    fault_sent = fault && (fault_sent || pending_button || pending_report);
    pending_button = pending_report = false;
  }

  void onSensorDataRead() override {
    float batt_voltage = getVoltage(TELEM_CHANNEL_SELF);

    battery_data.recordData(getRTCClock(), batt_voltage);
    if (loop_reader.last().valid) loop_data.recordData(getRTCClock(), loop_reader.last().mA);
    alertIf(batt_voltage < 3.4f, critical_batt, HIGH_PRI_ALERT, "Battery is critical!");
    alertIf(batt_voltage < 3.6f, low_batt, LOW_PRI_ALERT, "Battery is low");
  }

  // last loop reading in the app's telemetry view (a request does not power the loop)
  void addCustomTelemetry(CayenneLPP& lpp) override {
    if (!loop_reader.last().valid) return;
    lpp.addAnalogInput(TELEM_CHANNEL_LOOP, loop_reader.last().mA);          // ch 2: mA
    lpp.addAnalogInput(TELEM_CHANNEL_LOOP + 1, loop_reader.last().value);   // ch 3: engineering units (psi), +/-327.67 max
  }

  int querySeriesData(uint32_t start_secs_ago, uint32_t end_secs_ago, MinMaxAvg dest[], int max_num) override {
    battery_data.calcMinMaxAvg(getRTCClock(), start_secs_ago, end_secs_ago, &dest[0], TELEM_CHANNEL_SELF, LPP_VOLTAGE);
    if (max_num < 2) return 1;
    loop_data.calcMinMaxAvg(getRTCClock(), start_secs_ago, end_secs_ago, &dest[1], TELEM_CHANNEL_LOOP, LPP_ANALOG_INPUT);
    return 2;
  }

  bool handleCustomCommand(uint32_t sender_timestamp, char* command, char* reply) override {
    if (strcmp(command, "loop") == 0) {            // last reading
      loop_reader.format(reply, 160);
      return true;
    }
    if (strcmp(command, "loop read") == 0) {       // fresh reading, printed on serial only
      quiet = loop_reader.start();
      strcpy(reply, quiet ? "reading, see serial / 'loop'" : "busy");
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
  the_mesh.beginLoop();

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
    unsigned long ms = the_mesh.msToNextReport();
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
