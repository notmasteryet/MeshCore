// MeshSyd core: data, history, mesh actions and callbacks. Shared by every MeshSyd view
// (ui-cyd/UITask.cpp = CYD touch, ui-cyd/pocket/UIPocket.cpp = C6 pocket + encoder).
#include "meshsyd_ui.h"
#include <SPIFFS.h>
#include <helpers/AdvertDataHelpers.h>
#include <helpers/TxtDataHelpers.h>
// base64.hpp is header-only (non-inline); BaseChatMesh.cpp already compiles it, so just declare what we use
unsigned int decode_base64(const unsigned char input[], unsigned char output[]);
unsigned int decode_base64_length(const unsigned char input[]);

lv_font_t F10, F12, F12B, F14, F16B;
UITask* g_ui = nullptr;
const unsigned long SCREEN_OFF_MS[] = { 15000, 30000, 60000, 300000, 0 };
const char* SCREEN_OFF_TXT[] = { "15 s", "30 s", "1 min", "5 min", "Never" };

// ---- time helpers ----
uint32_t now_epoch() { return rtc_clock.getCurrentTime(); }
// After a reboot without the phone, ESP32RTCClock restarts at RTC_TIME_MIN (1 Mar 2026). Treat anything
// within a week of that seed as "not set": logins stamped with it are dropped by repeaters as replays.
bool clock_valid() { return now_epoch() > CLOCK_SEED + 7 * 86400UL; }

void local_tm(uint32_t epoch, struct tm* out) {
  time_t t = (time_t)epoch + (time_t)g_ui->prefs().tz_hours * 3600;
  gmtime_r(&t, out);
}

void fmt_hm(uint32_t epoch, char* buf, size_t n) {
  if (epoch < 1700000000UL) { snprintf(buf, n, "--:--"); return; }
  struct tm tm; local_tm(epoch, &tm);
  snprintf(buf, n, "%02d:%02d", tm.tm_hour, tm.tm_min);
}

// short "when" for list rows: today -> HH:MM, this week -> weekday, else d/m
void fmt_when(uint32_t epoch, char* buf, size_t n) {
  static const char* WD[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
  if (epoch < 1700000000UL || !clock_valid()) { buf[0] = 0; return; }
  uint32_t now = now_epoch();
  struct tm a, b; local_tm(epoch, &a); local_tm(now, &b);
  if (a.tm_yday == b.tm_yday && a.tm_year == b.tm_year) fmt_hm(epoch, buf, n);
  else if (now - epoch < 6 * 86400UL) snprintf(buf, n, "%s", WD[a.tm_wday]);
  else snprintf(buf, n, "%d/%d", a.tm_mday, a.tm_mon + 1);
}

void fmt_ago(uint32_t epoch, char* buf, size_t n) {
  if (epoch < 1700000000UL || !clock_valid()) { buf[0] = 0; return; }
  uint32_t d = now_epoch() > epoch ? now_epoch() - epoch : 0;
  if (d < 60) snprintf(buf, n, "now");
  else if (d < 3600) snprintf(buf, n, "%lum", (unsigned long)(d / 60));
  else if (d < 86400) snprintf(buf, n, "%luh", (unsigned long)(d / 3600));
  else snprintf(buf, n, "%lud", (unsigned long)(d / 86400));
}


// Route text like the phone app: "direct", "via yHR1", "via A › B", or "flood".
// out_path_len packs the hop count (low 6 bits) and the hash size per hop ((len >> 6) + 1).
void route_text(const ContactInfo& ci, char* buf, size_t n) {
  if (ci.out_path_len == OUT_PATH_UNKNOWN) { snprintf(buf, n, "flood"); return; }
  uint8_t hops = ci.out_path_len & 63, hsz = (ci.out_path_len >> 6) + 1;
  if (hops == 0) { snprintf(buf, n, "direct"); return; }
  size_t len = snprintf(buf, n, "via ");
  for (int i = 0; i < hops && len < n - 1; i++) {
    const uint8_t* h = &ci.out_path[i * hsz];
    char hop[24];
    ContactInfo* r = the_mesh.lookupContactByPubKey(h, hsz);
    if (r && r->name[0]) snprintf(hop, sizeof(hop), "%s", r->name);
    else if (hsz == 1) snprintf(hop, sizeof(hop), "%02X", h[0]);
    else snprintf(hop, sizeof(hop), "%02X%02X", h[0], h[1]);
    len += snprintf(buf + len, n - len, "%s%s", i ? " \xE2\x80\xBA " : "", hop);
  }
}

int batt_percent(uint16_t mv) {
  static const uint16_t V[] = { 3300, 3600, 3700, 3750, 3800, 3850, 3950, 4050, 4150 };
  static const uint8_t  P[] = { 0,    5,    15,   25,   40,   55,   70,   85,   100 };
  if (mv <= V[0]) return 0;
  for (int i = 1; i < 9; i++)
    if (mv <= V[i]) return P[i - 1] + (P[i] - P[i - 1]) * (mv - V[i - 1]) / (V[i] - V[i - 1]);
  return 100;
}

// =====================================================================
// prefs
// =====================================================================
void UITask::loadPrefs() {
  File f = SPIFFS.open("/meshsyd", "r");
  if (f) {
    CydPrefs p;   // fields missing from an older, shorter file keep their defaults
    if (f.read((uint8_t*)&p, sizeof(p)) >= 4 && p.magic == 0xC7) _prefs = p;
    f.close();
  }
  if (_prefs.brightness < 10) _prefs.brightness = 10;
  if (_prefs.screen_off_idx > 4) _prefs.screen_off_idx = 1;
}

void UITask::savePrefs() {
  File f = SPIFFS.open("/meshsyd", "w");
  if (f) { f.write((const uint8_t*)&_prefs, sizeof(_prefs)); f.close(); }
}

// Chat history: conversations + message ring, written a few seconds after changes.
struct HistHdr { uint32_t magic; uint16_t msg_size, conv_size, max_msgs, max_convs, head, count; };
#define HIST_MAGIC 0x4D534831   // "MSH1"

void UITask::loadHistory() {
  File f = SPIFFS.open("/meshsyd_hist", "r");
  if (!f) return;
  HistHdr h;
  bool ok = f.read((uint8_t*)&h, sizeof(h)) == sizeof(h) && h.magic == HIST_MAGIC &&
            h.msg_size == sizeof(CydMsg) && h.conv_size == sizeof(CydConv) &&
            h.max_msgs == CYD_MAX_MSGS && h.max_convs == CYD_MAX_CONVS &&
            f.read((uint8_t*)_convs, sizeof(_convs)) == sizeof(_convs) &&
            f.read((uint8_t*)_msgs, sizeof(CydMsg) * CYD_MAX_MSGS) == sizeof(CydMsg) * CYD_MAX_MSGS;
  f.close();
  if (!ok) { memset(_convs, 0, sizeof(_convs)); memset(_msgs, 0, sizeof(CydMsg) * CYD_MAX_MSGS); return; }
  _msg_head = h.head % CYD_MAX_MSGS;
  _msg_count = h.count > CYD_MAX_MSGS ? CYD_MAX_MSGS : h.count;
  for (int i = 0; i < CYD_MAX_MSGS; i++) {           // pending states can't complete after a reboot
    if (_msgs[i].status == 1) _msgs[i].status = 4;   // was still waiting for an ACK: not confirmed
    _msgs[i].tag = 0;
  }
}

void UITask::saveHistory() {
  _save_due = 0;
  File f = SPIFFS.open("/meshsyd_hist", "w");
  if (!f) return;
  HistHdr h = { HIST_MAGIC, sizeof(CydMsg), sizeof(CydConv), CYD_MAX_MSGS, CYD_MAX_CONVS, _msg_head, _msg_count };
  f.write((const uint8_t*)&h, sizeof(h));
  f.write((const uint8_t*)_convs, sizeof(_convs));
  f.write((const uint8_t*)_msgs, sizeof(CydMsg) * CYD_MAX_MSGS);
  f.close();
}

void UITask::applyBrightness() {
  if (_screen_on) display.gfx()->setBrightness(_prefs.brightness);
}

unsigned long UITask::screenOffMillis() const { return SCREEN_OFF_MS[_prefs.screen_off_idx]; }

// ---- power saving while dark ----
// The radio, mesh and BLE keep running; only the UI goes quiet. With the screen off the CPU drops to
// MESHSYD_DARK_MHZ (80 MHz keeps BLE, SPI and the APB clock unchanged), and loop() yields 1 ms per pass
// so the idle task can halt the core between radio events. 0 disables the clock change.
#ifndef MESHSYD_DARK_MHZ
  #define MESHSYD_DARK_MHZ 80
#endif
static uint32_t g_full_mhz = 0;
static void cpu_clock(bool dark) {
#if MESHSYD_DARK_MHZ > 0
  if (!g_full_mhz) g_full_mhz = getCpuFrequencyMhz();
  uint32_t want = dark ? MESHSYD_DARK_MHZ : g_full_mhz;
  if (want > g_full_mhz) want = g_full_mhz;
  if (getCpuFrequencyMhz() != want) {
    setCpuFrequencyMhz(want);
#ifdef MESH_DEBUG
    Serial.printf("MeshSyd: CPU %lu MHz\n", (unsigned long)getCpuFrequencyMhz());
#endif
  }
#endif
}

void UITask::screenOff() {
  if (!_screen_on) return;
  _screen_on = false;
  display.gfx()->setBrightness(0);
#ifdef MESHSYD_PANEL_SLEEP
  display.gfx()->sleep();     // panel controller sleep-in (no touch controller shares it on this board)
#endif
  cpu_clock(true);
}

void UITask::wake() {
  _last_touch = millis();
  if (!_screen_on) {
    cpu_clock(false);         // full speed before the redraw
#ifdef MESHSYD_PANEL_SLEEP
    display.gfx()->wakeup();
#endif
    _screen_on = true;
    _wake_pending = true;   // loop() redraws first, then lights the backlight (no stale frame)
  }
}

void UITask::onTouchActivity() {
  if (!_screen_on) { wake(); _swallow_touch = true; }
  _last_touch = millis();
}

bool UITask::consumeWakeTouch() { return _swallow_touch; }
void UITask::endWakeTouch() { _swallow_touch = false; }

// ---- message LED timing (the colour output, ledSet(), lives in each view)
void UITask::ledFlash(uint8_t color, uint8_t count) {
  if (!_prefs.msg_led) return;
  _led_color = color;
  _led_steps = count * 2;
  _led_next = millis();
}

void UITask::ledLoop(unsigned long now) {
  if (_led_steps) {
    if (now >= _led_next) {
      bool on = _led_steps % 2 == 0;
      ledSet(on ? _led_color : 0);
      _led_next = now + (on ? 70 : 150);
      _led_steps--;
    }
    return;
  }
  // reminder while anything is unread: one short blink every 5 s (amber if a direct message is waiting)
  if (_prefs.msg_led && now - _led_remind > 5000) {
    _led_remind = now;
    bool dm = false, any = false;
    for (int i = 0; i < CYD_MAX_CONVS; i++)
      if (_convs[i].used && _convs[i].unread) { any = true; if (!_convs[i].is_channel) dm = true; }
    if (any) ledFlash(dm ? LED_AMBER : LED_GREEN, 1);
  }
}

// =====================================================================
// data
// =====================================================================
int UITask::findOrAddChannelConv(int chan_idx, const char* name) {
  int free_i = -1;
  for (int i = 0; i < CYD_MAX_CONVS; i++) {
    if (_convs[i].used && _convs[i].is_channel && _convs[i].chan_idx == chan_idx) {
      if (name && name[0]) strncpy(_convs[i].name, name, sizeof(_convs[i].name) - 1);
      return i;
    }
    if (!_convs[i].used && free_i < 0) free_i = i;
  }
  if (free_i < 0) return -1;
  CydConv& c = _convs[free_i];
  memset(&c, 0, sizeof(c));
  c.used = 1; c.is_channel = 1; c.chan_idx = chan_idx;
  strncpy(c.name, (name && name[0]) ? name : "Channel", sizeof(c.name) - 1);
  return free_i;
}

int UITask::findOrAddContactConv(const ContactInfo& ci) {
  int free_i = -1, oldest = -1;
  for (int i = 0; i < CYD_MAX_CONVS; i++) {
    if (_convs[i].used && !_convs[i].is_channel && memcmp(_convs[i].pub_prefix, ci.id.pub_key, 6) == 0) {
      strncpy(_convs[i].name, ci.name, sizeof(_convs[i].name) - 1);
      return i;
    }
    if (!_convs[i].used && free_i < 0) free_i = i;
    if (_convs[i].used && !_convs[i].is_channel && (oldest < 0 || _convs[i].last_ts < _convs[oldest].last_ts)) oldest = i;
  }
  int k = free_i >= 0 ? free_i : oldest;
  if (k < 0) return -1;
  CydConv& c = _convs[k];
  memset(&c, 0, sizeof(c));
  c.used = 1; c.is_channel = 0; c.type = ci.type;
  memcpy(c.pub_prefix, ci.id.pub_key, 6);
  strncpy(c.name, ci.name, sizeof(c.name) - 1);
  return k;
}

void UITask::refreshChannels() {
  for (int i = 0; i < MAX_GROUP_CHANNELS; i++) {
    ChannelDetails cd;
    if (the_mesh.getChannel(i, cd) && cd.name[0]) findOrAddChannelConv(i, cd.name);
  }
}

void UITask::addMsg(int conv, bool out, const char* sender, const char* text, uint32_t ts, uint32_t ack, uint8_t status) {
  if (conv < 0) return;
  CydMsg& m = _msgs[_msg_head];
  _msg_head = (_msg_head + 1) % CYD_MAX_MSGS;
  if (_msg_count < CYD_MAX_MSGS) _msg_count++;
  memset(&m, 0, sizeof(m));
  m.ts = ts; m.ack = ack; m.conv = conv; m.out = out; m.status = status;
  strncpy(m.sender, sender ? sender : "", sizeof(m.sender) - 1);
  strncpy(m.text, text, sizeof(m.text) - 1);

  CydConv& c = _convs[conv];
  c.last_ts = ts;
  if (out) snprintf(c.last, sizeof(c.last), "You: %s", text);
  else if (c.is_channel && sender && sender[0]) snprintf(c.last, sizeof(c.last), "%s: %s", sender, text);
  else strncpy(c.last, text, sizeof(c.last) - 1);
  bool viewing = _screen_on && (_screen == CydScreen::Conversation || _screen == CydScreen::Compose) && _open_conv == conv;
  if (!out && !viewing) {
    c.unread++;
    ledFlash(c.is_channel ? LED_GREEN : LED_AMBER, 3);
    _led_remind = millis();
  }
  _dirty = true;
  historyChanged();
}

int UITask::totalUnread() const {
  int n = 0;
  for (int i = 0; i < CYD_MAX_CONVS; i++) if (_convs[i].used) n += _convs[i].unread;
  return n;
}

// ---- mesh listener ----
void UITask::onDiscoveredContact(ContactInfo& contact, bool is_new, uint8_t path_len, const uint8_t* path) {
  // Clock not set yet (no phone since reboot): adopt the advert timestamp of a node whose clock looks sane.
  uint32_t ts = contact.last_advert_timestamp;
  if (!clock_valid() && ts > CLOCK_SEED + 7 * 86400UL && ts < 2208988800UL /* 2040 */) {
    rtc_clock.setCurrentTime(ts);
#ifdef MESH_DEBUG
    Serial.printf("MeshSyd: clock set from %s advert: %lu\n", contact.name, (unsigned long)ts);
#endif
    toast("Clock set from the mesh");
  }
  // Boot time may be stale (RTC chip or ESP32 backup). Until the phone, the user or the mesh confirms it,
  // collect advert-clock offsets heard since boot; once two agree, adopt their time, even backward.
  static int32_t offs[8]; static int noffs = 0;
  if (!the_mesh.clock_trusted && ts > CLOCK_SEED + 7 * 86400UL && ts < 2208988800UL) {
    offs[noffs % 8] = (int32_t)(ts - now_epoch());
    Serial.printf("MeshSyd: advert clock offset %ld s (%s)\n", (long)offs[noffs % 8], contact.name);
    noffs++;
    int n = noffs < 8 ? noffs : 8;
    if (n >= 3) {
      int32_t srt[8]; memcpy(srt, offs, sizeof(srt));
      for (int i = 1; i < n; i++) { int32_t v = srt[i]; int j = i - 1; while (j >= 0 && srt[j] > v) { srt[j + 1] = srt[j]; j--; } srt[j + 1] = v; }
      int32_t med = srt[n / 2];
      int agree = 0;
      for (int i = 0; i < n; i++) if (abs(srt[i] - med) <= 120) agree++;
      if (agree >= 3) {
        if (abs(med) > 60) {
          rtc_clock.setCurrentTime(now_epoch() + med);
          Serial.printf("MeshSyd: clock corrected by %ld s from mesh (%d nodes)\n", (long)med, agree);
          toast("Clock corrected from the mesh");
        }
        the_mesh.clock_trusted = true;
      }
    }
  }
  _dirty = true;
}


void UITask::onMessageRecv(mesh::Packet* pkt, const ContactInfo& from, uint8_t txt_type, uint32_t sender_timestamp, const char* text) {
  if (txt_type == TXT_TYPE_CLI_DATA) {
    if (memcmp(from.id.pub_key, _admin_pub, 6) == 0) { _cli_pending = false; consoleAppend("", text); }
    return;
  }
  if (txt_type != TXT_TYPE_PLAIN && txt_type != TXT_TYPE_SIGNED_PLAIN) return;
  // A sender's retry (its ACK from us got lost) arrives as a new packet with the same timestamp and text.
  // The core still ACKs it; we just don't show it twice.
  {
    struct Seen { uint8_t pub[4]; uint32_t ts; uint32_t h; };
    static Seen seen[12]; static uint8_t seen_next = 0;
    uint32_t h = 2166136261u;
    for (const char* c = text; *c; c++) h = (h ^ (uint8_t)*c) * 16777619u;
    for (auto& e : seen)
      if (e.ts == sender_timestamp && e.h == h && memcmp(e.pub, from.id.pub_key, 4) == 0) {
#ifdef MESH_DEBUG
        Serial.printf("MeshSyd: duplicate DM from %s (sender retry) ignored\n", from.name);
#endif
        return;
      }
    Seen& n = seen[seen_next]; seen_next = (seen_next + 1) % 12;
    memcpy(n.pub, from.id.pub_key, 4); n.ts = sender_timestamp; n.h = h;
  }
  int k = findOrAddContactConv(from);
  addMsg(k, false, from.name, text, clock_valid() ? now_epoch() : sender_timestamp, 0, 0);
  wake();
}

void UITask::onChannelMessageRecv(mesh::Packet* pkt, ChannelDetails& cd, const char* text) {
  int idx = -1;
  for (int i = 0; i < MAX_GROUP_CHANNELS; i++) {
    ChannelDetails x;
    if (the_mesh.getChannel(i, x) && memcmp(x.channel.hash, cd.channel.hash, sizeof(x.channel.hash)) == 0) { idx = i; break; }
  }
  int k = findOrAddChannelConv(idx < 0 ? 0 : idx, cd.name);
  // channel text arrives as "Sender: message"
  char sender[24] = "";
  const char* body = text;
  const char* sep = strstr(text, ": ");
  if (sep && sep - text < (int)sizeof(sender)) {
    memcpy(sender, text, sep - text); sender[sep - text] = 0;
    body = sep + 2;
  }
  addMsg(k, false, sender, body, now_epoch(), 0, 0);
  wake();
}

void UITask::onEchoHeard(uint32_t ui_tag, uint8_t count) {
  for (int i = 0; i < _msg_count; i++)
    if (_msgs[i].out && _msgs[i].tag == ui_tag) { _msgs[i].echoes = count; _dirty = true; historyChanged(); break; }
}

void UITask::onACKRecv(uint32_t ack_crc) {
  for (auto& r : _retry) {
    if (!r.tag) continue;
    for (int a = 0; a < r.attempt && a < 4; a++) {
      if (r.acks[a] != ack_crc) continue;
      CydMsg* m = msgByTag(r.tag);
      if (m && m->status != 2) { m->status = 2; _dirty = true; historyChanged(); }
#ifdef MESH_DEBUG
      Serial.printf("MeshSyd: DM tag %lu delivered (ACK for attempt %d of %d)\n", (unsigned long)r.tag, a + 1, r.total);
#endif
      r.tag = 0;
      return;
    }
  }
  for (int i = 0; i < _msg_count; i++) {
    CydMsg& m = _msgs[i];
    if (m.out && (m.status == 1 || m.status == 4) && m.ack == ack_crc) { m.status = 2; _dirty = true; historyChanged(); }
  }
}

CydMsg* UITask::msgByTag(uint32_t tag) {
  if (!tag) return nullptr;
  for (int i = 0; i < _msg_count; i++) if (_msgs[i].out && _msgs[i].tag == tag) return &_msgs[i];
  return nullptr;
}

int UITask::retryAttempt(uint32_t tag) const {
  for (auto& r : _retry) if (r.tag == tag && tag && !r.done) return r.attempt;
  return 0;
}
int UITask::retryTotal(uint32_t tag) const {
  for (auto& r : _retry) if (r.tag == tag && tag) return r.total;
  return 0;
}

// Sends the next attempt. The last attempt of a routed DM resets the route and floods,
// which also lets the recipient's flood ACK teach us a fresh route.
bool UITask::retrySend(CydRetry& r) {
  CydMsg* m = msgByTag(r.tag);
  ContactInfo* ci = the_mesh.lookupContactByPubKey(r.pub, 6);
  if (!m || !ci || r.attempt >= 4) return false;
  bool last = r.attempt + 1 == r.total;
  if (last && r.total > RETRY_FLOOD_TRIES && ci->out_path_len != OUT_PATH_UNKNOWN) the_mesh.uiResetPath(ci->id.pub_key);
  uint32_t ack = 0, timeout = 0;
  int rc = the_mesh.sendMessage(*ci, r.send_ts, r.attempt, m->text, ack, timeout);
  if (rc == MSG_SEND_FAILED) return false;
  r.acks[r.attempt] = ack;
  r.attempt++;
  m->ack = ack;
  r.deadline = millis() + timeout + 1500;
  _dirty = true;
#ifdef MESH_DEBUG
  Serial.printf("MeshSyd: DM tag %lu attempt %d/%d %s, timeout %lu ms\n", (unsigned long)r.tag, r.attempt, r.total,
                rc == MSG_SEND_SENT_FLOOD ? "flood" : "direct", (unsigned long)timeout);
#endif
  return true;
}

void UITask::retryTick(unsigned long now) {
  for (auto& r : _retry) {
    if (!r.tag || (long)(now - r.deadline) < 0) continue;
    if (r.done) { r.tag = 0; continue; }                // linger over, no late ACK
    CydMsg* m = msgByTag(r.tag);
    if (!m || m->status == 2) { r.tag = 0; continue; }
    if (r.attempt < r.total && retrySend(r)) continue;
    m->status = 4;                                      // reached the mesh (probably) but no ACK came back
#ifdef MESH_DEBUG
    Serial.printf("MeshSyd: DM tag %lu not confirmed after %d attempts\n", (unsigned long)r.tag, r.attempt);
#endif
    r.done = true;
    r.deadline = now + RETRY_LINGER_MS;
    _dirty = true; historyChanged();
  }
}

// ---- actions ----
void UITask::sendAdvert() {
  toast(the_mesh.advert() ? "Advert sent" : "Advert failed");
}

void UITask::openConversation(int k) {
  if (k < 0) return;
  _open_conv = k;
  if (_convs[k].unread) { _convs[k].unread = 0; historyChanged(); }
  show(CydScreen::Conversation);
}

void UITask::openContact(int idx) {
  ContactInfo ci;
  if (!the_mesh.getContactByIdx(idx, ci)) return;
  memcpy(_detail_pub, ci.id.pub_key, 32);
  _delete_armed = false;
  _ping_result[0] = 0; _ping_tag = 0;
  show(CydScreen::ContactDetail);
}

void UITask::contactMessage() {
  ContactInfo* ci = the_mesh.lookupContactByPubKey(_detail_pub, 32);
  if (ci) openConversation(findOrAddContactConv(*ci));
}

void UITask::contactResetPath() {
  toast(the_mesh.uiResetPath(_detail_pub) ? "Path reset \xE2\x80\x94 next message floods" : "Contact not found");
  _dirty = true;
}

void UITask::contactDelete() {
  if (!_delete_armed) { _delete_armed = true; show(CydScreen::ContactDetail); return; }
  // drop any conversation with them too
  for (int i = 0; i < CYD_MAX_CONVS; i++)
    if (_convs[i].used && !_convs[i].is_channel && memcmp(_convs[i].pub_prefix, _detail_pub, 6) == 0) {
      _convs[i].used = 0;
      if (_open_conv == i) _open_conv = -1;
      historyChanged();
    }
  bool ok = the_mesh.uiRemoveContact(_detail_pub);
  toast(ok ? "Contact deleted" : "Delete failed");
  show(CydScreen::Contacts);
}

// ---- route editor ----
void UITask::pathEditOpen() {
  ContactInfo* ci = the_mesh.lookupContactByPubKey(_detail_pub, 32);
  if (!ci) return;
  _pe_n = 0; _pe_hsz = 1;
  if (ci->out_path_len != OUT_PATH_UNKNOWN) {
    _pe_hsz = (ci->out_path_len >> 6) + 1;
    uint8_t hops = ci->out_path_len & 63;
    for (int i = 0; i < hops && i < 8; i++) { memcpy(_pe_path[i], &ci->out_path[i * _pe_hsz], _pe_hsz); _pe_n++; }
  }
  show(CydScreen::PathEdit);
}

void UITask::pathEditAdd(int idx) {
  ContactInfo r;
  if (_pe_n >= 8) { toast("Max 8 hops"); return; }
  if (!the_mesh.getContactByIdx(idx, r)) return;
  memcpy(_pe_path[_pe_n++], r.id.pub_key, _pe_hsz);
  show(CydScreen::PathEdit);
}

void UITask::pathEditRemove(int hop) {
  if (hop < 0 || hop >= _pe_n) return;
  memmove(_pe_path[hop], _pe_path[hop + 1], (size_t)(_pe_n - hop - 1) * sizeof(_pe_path[0]));
  _pe_n--;
  show(CydScreen::PathEdit);
}

// Typed route: hex hop IDs separated by spaces, commas or ">", e.g. "a3 5f 1c" or "a35f,1c2d".
void UITask::pathEditTyped(const char* text) {
  uint8_t hops[8][4]; int n = 0, hsz = 0;
  const char* p = text;
  while (*p) {
    while (*p && !isxdigit((uint8_t)*p)) p++;
    if (!*p) break;
    const char* st = p;
    while (isxdigit((uint8_t)*p)) p++;
    int len = p - st;
    if (len % 2 || len < 2 || len > 8) { toast("Each ID needs 2, 4, 6 or 8 hex digits"); show(CydScreen::PathInput); return; }
    if (hsz && len / 2 != hsz) { toast("All IDs must be the same length"); show(CydScreen::PathInput); return; }
    if (n >= 8) { toast("Max 8 hops"); show(CydScreen::PathInput); return; }
    hsz = len / 2;
    for (int i = 0; i < hsz; i++) { char b[3] = { st[i * 2], st[i * 2 + 1], 0 }; hops[n][i] = (uint8_t)strtoul(b, nullptr, 16); }
    n++;
  }
  if (hsz == 3) { toast("Use 1, 2 or 4-byte IDs"); show(CydScreen::PathInput); return; }
  _pe_n = n; _pe_hsz = hsz ? hsz : 1;
  for (int i = 0; i < n; i++) memcpy(_pe_path[i], hops[i], _pe_hsz);
  show(CydScreen::PathEdit);
}


void UITask::pathEditSave(bool flood) {
  bool ok;
  if (flood) ok = the_mesh.uiResetPath(_detail_pub);
  else {
    uint8_t flat[32];
    for (int i = 0; i < _pe_n; i++) memcpy(&flat[i * _pe_hsz], _pe_path[i], _pe_hsz);
    ok = the_mesh.uiSetPath(_detail_pub, flat, _pe_n, _pe_hsz);
  }
  toast(!ok ? "Could not save route" : flood ? "Route cleared \xE2\x80\x94 flood" : _pe_n ? "Route saved" : "Route saved: direct");
  show(CydScreen::ContactDetail);
}

// hex string (spaces / - / : ignored) -> exactly n bytes
static bool parse_hex(const char* text, uint8_t* out, int n) {
  int k = 0, nib = -1;
  for (const char* p = text; *p; p++) {
    if (*p == ' ' || *p == '-' || *p == ':') continue;
    if (!isxdigit((uint8_t)*p)) return false;
    int v = isdigit((uint8_t)*p) ? *p - '0' : (tolower(*p) - 'a' + 10);
    if (nib < 0) nib = v; else { if (k >= n) return false; out[k++] = (nib << 4) | v; nib = -1; }
  }
  return k == n && nib < 0;
}

// ---- contacts: add by key, share me ----
void UITask::contactNameEntered(const char* name) {
  strncpy(_new_ct_name, name, sizeof(_new_ct_name) - 1);
  _new_ct_name[sizeof(_new_ct_name) - 1] = 0;
  show(CydScreen::ContactKey);
}

void UITask::contactKeyEntered(const char* key) {
  if (!parse_hex(key, _new_ct_key, 32)) { toast("Public key must be 64 hex digits"); show(CydScreen::ContactKey); return; }
  show(CydScreen::ContactType);
}

void UITask::contactTypeChosen(uint8_t type) {
  int r = the_mesh.uiAddContact(_new_ct_name, _new_ct_key, type);
  toast(r == 1 ? "Contact added" : r == -1 ? "Already in contacts" : "Contacts full");
  show(CydScreen::Contacts);
}

void UITask::shareMe(bool flood) {
  close_modal_ext();
  toast(the_mesh.uiAdvert(flood) ? (flood ? "Advert sent to the whole mesh" : "Advert sent to nearby nodes") : "Advert failed");
}

// ---- channel invites over (encrypted) DMs ----
void UITask::shareChannelTo(int contact_idx) {
  ChannelDetails cd; ContactInfo ci;
  if (!the_mesh.getChannel(_info_chan, cd) || !the_mesh.getContactByIdx(contact_idx, ci)) return;
  char text[96]; int n = snprintf(text, sizeof(text), INVITE_PREFIX "%s\" key ", cd.name);
  for (int i = 0; i < 16; i++) n += snprintf(text + n, sizeof(text) - n, "%02x", cd.channel.secret[i]);
  int k = findOrAddContactConv(ci);
  int prev = _open_conv;
  _open_conv = k;
  sendCompose(text);   // DM: end-to-end encrypted to this contact; shows in that chat
  (void)prev;
  toast("Invite sent");
}

void UITask::joinChannelFromText(const char* text) {
  const char* q = text + strlen(INVITE_PREFIX);
  const char* e = strchr(q, '"');
  const char* kp = e ? strstr(e, "key ") : nullptr;
  uint8_t secret[16];
  if (!e || !kp || e - q > 31 || !parse_hex(kp + 4, secret, 16)) { toast("Invite not readable"); return; }
  char name[32]; memcpy(name, q, e - q); name[e - q] = 0;
  int idx = the_mesh.uiAddChannel(name, secret);
  if (idx == -2) { toast("Already joined"); return; }
  if (idx < 0) { toast("No free channel slots (16)"); return; }
  findOrAddChannelConv(idx, name);
  historyChanged();
  char t[48]; snprintf(t, sizeof(t), "Joined %s", name);
  toast(t);
  _dirty = true;
}

// ---- channels ----
// A name starting with '#' is a public hashtag channel: key = first 16 bytes of sha256(name), no key to enter.
void UITask::channelNameEntered(const char* name) {
  strncpy(_new_ch_name, name, sizeof(_new_ch_name) - 1);
  _new_ch_name[sizeof(_new_ch_name) - 1] = 0;
  if (_new_ch_name[0] == '#') {
    if (!_new_ch_name[1]) { toast("Type a name after #"); show(CydScreen::ChannelName); return; }
    uint8_t secret[16];
    mesh::Utils::sha256(secret, 16, (const uint8_t*)_new_ch_name, strlen(_new_ch_name));
    addChannel(secret, false);
    return;
  }
  show(CydScreen::ChannelKey);
}

// key: 32 hex digits (spaces allowed) or base64 of 16 bytes; empty = new random key
void UITask::channelKeyEntered(const char* key) {
  uint8_t secret[16];
  char clean[64]; int n = 0;
  for (const char* p = key; *p && n < (int)sizeof(clean) - 1; p++) if (*p != ' ' && *p != '-' && *p != ':') clean[n++] = *p;
  clean[n] = 0;
  bool generated = false;
  if (n == 0) { esp_fill_random(secret, 16); generated = true; }
  else {
    bool hex = n == 32;
    for (int i = 0; hex && i < n; i++) hex = isxdigit((uint8_t)clean[i]);
    if (hex) {
      for (int i = 0; i < 16; i++) { char b[3] = { clean[i * 2], clean[i * 2 + 1], 0 }; secret[i] = strtoul(b, nullptr, 16); }
    } else {
      uint8_t tmp[48];
      if (decode_base64_length((unsigned char*)clean) != 16) {
        toast("Key must be 32 hex digits");
        show(CydScreen::ChannelKey);
        return;
      }
      decode_base64((unsigned char*)clean, tmp);
      memcpy(secret, tmp, 16);
    }
  }
  addChannel(secret, generated);
}

void UITask::addChannel(const uint8_t* secret, bool generated) {
  int idx = the_mesh.uiAddChannel(_new_ch_name, secret);
  if (idx == -2) { toast("You already have a channel with this key"); show(CydScreen::Chats); return; }
  if (idx < 0) { toast("No free channel slots (16)"); show(CydScreen::Chats); return; }
  findOrAddChannelConv(idx, _new_ch_name);
  historyChanged();
  toast(generated ? "Channel created \xE2\x80\x94 share its key" : _new_ch_name[0] == '#' ? "Joined hashtag channel" : "Channel added");
  _info_chan = idx;
  _leave_armed = false;
  show(generated ? CydScreen::ChannelInfo : CydScreen::Chats);
}

void UITask::openChannelInfo() {
  if (_open_conv < 0 || !_convs[_open_conv].is_channel) return;
  _info_chan = _convs[_open_conv].chan_idx;
  _leave_armed = false;
  show(CydScreen::ChannelInfo);
}

void UITask::leaveChannel() {
  if (!_leave_armed) { _leave_armed = true; show(CydScreen::ChannelInfo); return; }
  if (!the_mesh.uiRemoveChannel(_info_chan)) { toast("Could not remove channel"); return; }
  for (int i = 0; i < CYD_MAX_CONVS; i++)
    if (_convs[i].used && _convs[i].is_channel && _convs[i].chan_idx == _info_chan) {
      _convs[i].used = 0;
      for (int m = 0; m < CYD_MAX_MSGS; m++) if (_msgs[m].conv == i) _msgs[m].conv = 0xFF;   // orphan its messages
      if (_open_conv == i) _open_conv = -1;
    }
  historyChanged();
  toast("Left channel");
  show(CydScreen::Chats);
}

// ---- remote admin ----
void UITask::loadPasswords() {
  memset(_pws, 0, sizeof(_pws));
  File f = SPIFFS.open("/meshsyd_pw", "r");
  if (f) { f.read((uint8_t*)_pws, sizeof(_pws)); f.close(); }
}

void UITask::savePasswords() {
  File f = SPIFFS.open("/meshsyd_pw", "w");
  if (f) { f.write((const uint8_t*)_pws, sizeof(_pws)); f.close(); }
}

const char* UITask::savedPassword(const uint8_t* pub) const {
  for (auto& e : _pws) if (e.pw[0] && memcmp(e.pub, pub, 6) == 0) return e.pw;
  // an empty saved password (guest) is stored as a single 0x01 marker
  for (auto& e : _pws) if (e.pw[0] == 0 && e.pw[1] == 1 && memcmp(e.pub, pub, 6) == 0) return "";
  return nullptr;
}

void UITask::rememberPassword(const uint8_t* pub, const char* pw) {
  SavedPw* slot = nullptr;
  for (auto& e : _pws) if ((e.pw[0] || e.pw[1]) && memcmp(e.pub, pub, 6) == 0) slot = &e;
  if (!slot) for (auto& e : _pws) if (!e.pw[0] && !e.pw[1]) { slot = &e; break; }
  if (!slot) { memmove(&_pws[0], &_pws[1], sizeof(SavedPw) * 7); slot = &_pws[7]; }   // drop the oldest
  memset(slot, 0, sizeof(*slot));
  memcpy(slot->pub, pub, 6);
  if (pw[0]) strncpy(slot->pw, pw, sizeof(slot->pw) - 1); else slot->pw[1] = 1;
  savePasswords();
}

void UITask::forgetPassword() {
  for (auto& e : _pws) if (memcmp(e.pub, _detail_pub, 6) == 0) memset(&e, 0, sizeof(e));
  savePasswords();
  if (memcmp(_admin_pub, _detail_pub, 6) == 0) { _admin_ok = false; _status_len = 0; }
  _admin_pw[0] = 0;
  toast("Password forgotten");
  show(CydScreen::ContactDetail);
}

void UITask::adminOpen(CydScreen target) {
  if (isAdminFor(_detail_pub)) {
    if (target == CydScreen::Status && !_status_len) requestStatus();
    show(target);
    return;
  }
  _after_login = target;
  _login_msg[0] = 0;
  const char* pw = savedPassword(_detail_pub);
  if (pw) { submitLogin(pw); return; }   // saved: log in without asking
  _admin_pw[0] = 0;
  show(CydScreen::Login);
}

void UITask::submitLogin(const char* password) {
  if (!clock_valid()) {
    // repeaters reject logins stamped earlier than the last one they accepted
    snprintf(_login_msg, sizeof(_login_msg), "Clock not set. Connect the phone app or wait for an advert.");
    strncpy(_admin_pw, password, sizeof(_admin_pw) - 1);
    show(CydScreen::Login);
    return;
  }
  strncpy(_admin_pw, password, sizeof(_admin_pw) - 1);
  uint32_t timeout = 0;
  int r = the_mesh.uiSendLogin(_detail_pub, password, timeout);
  if (r == MSG_SEND_FAILED) { toast("Login failed to send"); show(CydScreen::ContactDetail); return; }
  _login_pending = true;
  _login_deadline = millis() + (timeout ? timeout : 10000) + 3000;
  _admin_ok = false;
  memcpy(_admin_pub, _detail_pub, 32);   // MyMesh lookups compare the full 32-byte key
  _status_len = 0;
  toast("Logging in\xE2\x80\xA6");
  show(CydScreen::ContactDetail);
}

void UITask::onLoginResult(const ContactInfo& contact, bool ok, uint8_t permissions) {
  if (!_login_pending || memcmp(contact.id.pub_key, _admin_pub, 6) != 0) return;
  _login_pending = false;
  _admin_ok = ok;
  if (!ok) {
    for (auto& e : _pws) if (memcmp(e.pub, _admin_pub, 6) == 0) memset(&e, 0, sizeof(e));
    savePasswords();
    _admin_pw[0] = 0;
    snprintf(_login_msg, sizeof(_login_msg), "Wrong password, try again.");
    show(CydScreen::Login);
    return;
  }
  rememberPassword(_admin_pub, _admin_pw);
  toast((permissions & 0x03) == 0x03 || (permissions & 0x01) ? "Logged in (admin)" : "Logged in");
  if (_after_login == CydScreen::Status) requestStatus();
  show(_after_login);
}

void UITask::requestStatus() {
  uint32_t timeout = 0;
  if (the_mesh.uiSendStatusReq(_detail_pub, timeout) == MSG_SEND_FAILED) { toast("Status request failed"); return; }
  _status_pending = true;
  _status_deadline = millis() + (timeout ? timeout : 10000) + 3000;
  _dirty = true;
}

void UITask::onStatusResult(const ContactInfo& contact, const uint8_t* data, uint8_t len) {
  if (memcmp(contact.id.pub_key, _detail_pub, 6) != 0) return;
  _status_pending = false;
  _status_len = len > sizeof(_status) ? sizeof(_status) : len;
  memcpy(_status, data, _status_len);
  _status_at = millis();
  _dirty = true;
}

void UITask::consoleAppend(const char* prefix, const char* text) {
  if (!_console) { _console = (char*)calloc(CYD_CONSOLE_LEN, 1); if (!_console) return; }
  char line[200];
  snprintf(line, sizeof(line), "%s%s\n", prefix, text);
  size_t cur = strlen(_console), add = strlen(line);
  if (add >= CYD_CONSOLE_LEN) return;
  if (cur + add >= CYD_CONSOLE_LEN) {   // drop oldest lines
    size_t drop = cur + add - CYD_CONSOLE_LEN + 1;
    char* nl = strchr(_console + drop, '\n');
    size_t cut = nl ? (nl - _console) + 1 : cur;
    memmove(_console, _console + cut, cur - cut + 1);
    cur -= cut;
  }
  memcpy(_console + cur, line, add + 1);
  _dirty = true;
}

void UITask::sendCli(const char* cmd) {
  uint32_t timeout = 0;
  consoleAppend("> ", cmd);
  if (the_mesh.uiSendCli(_admin_pub, cmd, timeout) == MSG_SEND_FAILED) consoleAppend("", "(send failed)");
  else { _cli_pending = true; _cli_deadline = millis() + (timeout ? timeout : 10000) + 4000; }
  show(CydScreen::Console);
}

// Ping = trace round trip along the contact's stored route. Only repeaters (and room servers)
// forward traces, so for a person the trace turns around at the last repeater before them.
void UITask::contactPing() {
  ContactInfo* ci = the_mesh.lookupContactByPubKey(_detail_pub, 32);
  if (!ci) return;
  bool fwd = ci->type == ADV_TYPE_REPEATER || ci->type == ADV_TYPE_ROOM;
  uint8_t hops = ci->out_path_len == OUT_PATH_UNKNOWN ? 0 : (ci->out_path_len & 63);
  uint8_t hsz = ci->out_path_len == OUT_PATH_UNKNOWN ? 1 : (ci->out_path_len >> 6) + 1;
  uint8_t path[MAX_PATH_SIZE];
  int n = 0;
  for (int i = 0; i < hops; i++) { memcpy(&path[n], &ci->out_path[i * hsz], hsz); n += hsz; }
  if (fwd) { memcpy(&path[n], ci->id.pub_key, hsz); n += hsz; }
  else if (hops == 0) {
    snprintf(_ping_result, sizeof(_ping_result), "Ping needs a repeater on the route");
    show(CydScreen::ContactDetail); return;
  }   // person: the last repeater (already in path) is the turn-around point
  for (int i = (fwd ? hops : hops - 1) - 1; i >= 0; i--) { memcpy(&path[n], &ci->out_path[i * hsz], hsz); n += hsz; }
  uint8_t flags = hsz == 1 ? 0 : hsz == 2 ? 1 : hsz == 4 ? 2 : 3;
  uint32_t timeout = 0;
  _ping_tag = esp_random();
  if (!the_mesh.uiSendTrace(path, n, flags, _ping_tag, timeout)) {
    snprintf(_ping_result, sizeof(_ping_result), "Ping failed to send");
  } else {
    _ping_sent = millis();
    _ping_deadline = _ping_sent + (timeout ? timeout : 8000) + 2000;
    snprintf(_ping_result, sizeof(_ping_result), "Pinging\xE2\x80\xA6");
  }
  show(CydScreen::ContactDetail);
}

void UITask::onTraceRecv(mesh::Packet* pkt, uint32_t tag, uint32_t auth_code, uint8_t flags,
                         const uint8_t* path_snrs, const uint8_t* path_hashes, uint8_t path_len) {
  if (!_ping_tag || tag != _ping_tag) return;
  _ping_tag = 0;
  uint8_t hops = path_len >> (flags & 0x03);
  unsigned long rtt = millis() - _ping_sent;
  int len = snprintf(_ping_result, sizeof(_ping_result), "%lu.%lu s", rtt / 1000, (rtt % 1000) / 100);
  // SNR at each hop (dB), plus ours for the final leg
  for (int i = 0; i < hops && len < (int)sizeof(_ping_result) - 8; i++)
    len += snprintf(_ping_result + len, sizeof(_ping_result) - len, "%s%d", i ? " / " : " \xC2\xB7 SNR ", (int8_t)path_snrs[i] / 4);
  if (len < (int)sizeof(_ping_result) - 8)
    snprintf(_ping_result + len, sizeof(_ping_result) - len, "%s%d dB", hops ? " / " : " \xC2\xB7 SNR ", (int)pkt->getSNR());
  _dirty = true;
}

void UITask::sendCompose(const char* text) {
  if (_open_conv < 0 || !text || !text[0]) return;
  CydConv& c = _convs[_open_conv];
  uint32_t ts = rtc_clock.getCurrentTimeUnique();
  uint32_t tag = ++_tag_ctr;
  the_mesh.uiTrackNextTx(tag, c.is_channel ? PAYLOAD_TYPE_GRP_TXT : PAYLOAD_TYPE_TXT_MSG);
  if (c.is_channel) {
    ChannelDetails cd;
    if (!the_mesh.getChannel(c.chan_idx, cd)) { toast("Channel not found"); return; }
    bool ok = the_mesh.sendGroupMessage(ts, cd.channel, the_mesh.getNodeName(), text, strlen(text));
#ifdef MESH_DEBUG
    Serial.printf("MeshSyd: channel send '%s' idx %d ts %lu -> %s\n", cd.name, c.chan_idx, (unsigned long)ts, ok ? "queued" : "FAILED");
#endif
    addMsg(_open_conv, true, nullptr, text, now_epoch(), 0, ok ? 2 : 3);
  } else {
    ContactInfo* ci = the_mesh.lookupContactByPubKey(c.pub_prefix, 6);
    if (!ci) { toast("Contact not found"); return; }
    addMsg(_open_conv, true, nullptr, text, now_epoch(), 0, 1);
    _msgs[(_msg_head + CYD_MAX_MSGS - 1) % CYD_MAX_MSGS].tag = tag;
    // take a free retry slot, or the oldest one (that message then just stops retrying)
    CydRetry* slot = &_retry[0];
    for (auto& r : _retry) { if (!r.tag) { slot = &r; break; } if ((long)(r.deadline - slot->deadline) < 0) slot = &r; }
    if (slot->tag && !slot->done) { CydMsg* om = msgByTag(slot->tag); if (om && om->status == 1) om->status = 4; }
    memset(slot, 0, sizeof(*slot));
    slot->tag = tag;
    memcpy(slot->pub, ci->id.pub_key, 6);
    slot->send_ts = ts;
    slot->total = ci->out_path_len == OUT_PATH_UNKNOWN ? RETRY_FLOOD_TRIES : RETRY_DIRECT_TRIES + 1;
    if (!retrySend(*slot)) {
      slot->tag = 0;
      CydMsg* m = msgByTag(tag); if (m) m->status = 3;
    }
    show(CydScreen::Conversation);
    return;
  }
  _msgs[(_msg_head + CYD_MAX_MSGS - 1) % CYD_MAX_MSGS].tag = tag;
  show(CydScreen::Conversation);
}

void UITask::setNodeName(const char* name) {
  if (!name || !name[0]) return;
  strncpy(_node_prefs->node_name, name, sizeof(_node_prefs->node_name) - 1);
  _node_prefs->node_name[sizeof(_node_prefs->node_name) - 1] = 0;
  the_mesh.savePrefs();
  toast("Name saved");
}

void UITask::toggleBluetooth() {
  if (isBluetoothEnabled()) disableBluetooth(); else enableBluetooth();
  _dirty = true;
}


// Mesh time: median of (their advert clock - our receive time) over nodes heard in the last 2 hours.
bool mesh_time_offset(int32_t* out, int* samples) {
  int32_t off[24]; int n = 0;
  uint32_t now = now_epoch();
  for (int i = MAX_ANON_CONTACTS; i < the_mesh.getTotalContactSlots() && n < 24; i++) {
    ContactInfo ci;
    if (!the_mesh.getContactByIdx(i, ci) || !ci.name[0]) continue;
    if (ci.lastmod + 7200 < now || ci.lastmod > now + 60) continue;
    if (ci.last_advert_timestamp < CLOCK_SEED) continue;
    off[n++] = (int32_t)(ci.last_advert_timestamp - ci.lastmod);
  }
  *samples = n;
  if (n == 0) return false;
  for (int i = 1; i < n; i++) { int32_t v = off[i]; int j = i - 1; while (j >= 0 && off[j] > v) { off[j + 1] = off[j]; j--; } off[j + 1] = v; }
  *out = off[n / 2];
  return true;
}


// =====================================================================
// shared start-up and periodic work (called from each view's begin() / loop())
// =====================================================================
void UITask::coreBegin(DisplayDriver* disp, SensorManager* sensors, NodePrefs* node_prefs) {
  g_ui = this;
  _display = disp;
  _sensors = sensors;
  _node_prefs = node_prefs;
  loadPrefs();
  if (rtc_hw_trusted) the_mesh.clock_trusted = true;   // a running DS3231 beats drifting repeater clocks
  loadPasswords();

  F10 = inter_10;   F10.fallback = &icons_14;
  F12 = inter_12;   F12.fallback = &icons_14;
  F12B = inter_12b; F12B.fallback = &icons_14;
  F14 = inter_14;   F14.fallback = &icons_14;
  F16B = inter_16b; F16B.fallback = &icons_18;

  _msgs = (CydMsg*)calloc(CYD_MAX_MSGS, sizeof(CydMsg));
  if (_msgs) loadHistory();
}

void UITask::coreTick(unsigned long now) {
  if (_save_due && now > _save_due) saveHistory();
  retryTick(now);
  if (_login_pending && now > _login_deadline) {
    _login_pending = false;
    snprintf(_login_msg, sizeof(_login_msg), "No reply. Wrong password, or node out of reach.");
    show(CydScreen::Login);
  }
  if (_status_pending && now > _status_deadline) { _status_pending = false; toast("No status reply"); _dirty = true; }
  if (_cli_pending && now > _cli_deadline) { _cli_pending = false; consoleAppend("", "(no reply)"); }
  if (_ping_tag && now > _ping_deadline) {
    _ping_tag = 0;
    snprintf(_ping_result, sizeof(_ping_result), "No reply");
    if (_screen == CydScreen::ContactDetail) _dirty = true;
  }
  // minute tick refreshes clocks / "ago" labels
  uint32_t minute = now_epoch() / 60;
  if (minute != _last_minute) {
    _last_minute = minute;
    if (_screen == CydScreen::Home || _screen == CydScreen::Chats) _dirty = true;
  }
}
