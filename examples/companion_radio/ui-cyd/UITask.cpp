// MeshSyd: LVGL touch view for the CYD + LR1121 MeshCore companion (240x320 portrait).
// Data and mesh logic live in MeshSydCore.cpp.
#include "meshsyd_ui.h"
#include <SPIFFS.h>
#include <helpers/AdvertDataHelpers.h>
#include <helpers/TxtDataHelpers.h>


static lv_obj_t* g_toast = nullptr;
static lv_obj_t* g_ta = nullptr;       // compose / edit textarea
static lv_obj_t* g_count = nullptr;    // compose char counter
static lv_obj_t* g_modal = nullptr;
static void close_modal() { if (g_modal) { lv_obj_del(g_modal); g_modal = nullptr; } }
static void share_me_modal();
static bool g_shift = false, g_nums = false, g_syms = false;

void close_modal_ext();
static void input_screen(const char* title, const char* initial, int max_len, bool password, int mode,
                         CydScreen back, const char* hint);


// =====================================================================
// display + touch glue (LovyanGFX)
// =====================================================================
#define BUF_LINES 24
static lv_disp_draw_buf_t draw_buf;
static lv_color_t* buf1 = nullptr;   // heap (DMA-capable)
static lv_disp_drv_t disp_drv;
static lv_indev_drv_t indev_drv;

static void flush_cb(lv_disp_drv_t* drv, const lv_area_t* a, lv_color_t* px) {
  uint32_t w = a->x2 - a->x1 + 1, h = a->y2 - a->y1 + 1;
  auto* gfx = display.gfx();
  gfx->startWrite();
  gfx->pushImage(a->x1, a->y1, w, h, (lgfx::swap565_t*)&px->full);
  gfx->endWrite();
  lv_disp_flush_ready(drv);
}

static uint32_t g_touch_reads = 0;
static void touch_cb(lv_indev_drv_t* drv, lv_indev_data_t* data) {
  g_touch_reads++;
  uint16_t x, y;
  bool pressed = display.gfx()->getTouch(&x, &y) > 0;
  if (g_ui) {
    if (pressed) {
      g_ui->onTouchActivity();
      if (g_ui->consumeWakeTouch()) pressed = false;   // the press that woke the screen
    } else {
      g_ui->endWakeTouch();                            // any release ends it
    }
  }
  data->state = pressed ? LV_INDEV_STATE_PR : LV_INDEV_STATE_REL;
  if (pressed) { data->point.x = x; data->point.y = y; }
#ifdef MESH_DEBUG
  static bool was = false;
  static unsigned long t0 = 0;
  bool raw = display.gfx()->getTouch(&x, &y) > 0;
  if (raw != was) {
    if (raw) { t0 = millis(); Serial.printf("MeshSyd: touch down %u,%u%s\n", x, y, pressed ? "" : " (swallowed)"); }
    else Serial.printf("MeshSyd: touch up after %lums\n", millis() - t0);
    was = raw;
  }
#endif
}

static lv_obj_t* screen_root() {
  lv_obj_t* scr = lv_scr_act();
  lv_obj_clean(scr);
  lv_obj_set_style_bg_color(scr, lv_color_hex(C_BG), 0);
  lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
  lv_obj_t* root = col(scr, 240, 320);
  return root;
}

// =====================================================================
// shared chrome: tab bar, headers, toast
// =====================================================================
static void nav_cb(lv_event_t* e) {
  g_ui->show((CydScreen)(intptr_t)lv_event_get_user_data(e));
}

static void tab_bar(lv_obj_t* root, CydScreen active, int unread) {
  lv_obj_t* bar = box(root, 240, 46, C_CARD);
  lv_obj_set_style_border_side(bar, LV_BORDER_SIDE_TOP, 0);
  lv_obj_set_style_border_width(bar, 1, 0);
  lv_obj_set_style_border_color(bar, lv_color_hex(C_BORDER), 0);
  lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
  struct T { CydScreen s; const char* icon; const char* name; } tabs[] = {
    { CydScreen::Home, I_HOME, "Home" }, { CydScreen::Chats, I_CHAT, "Chats" },
    { CydScreen::Contacts, I_USERS, "Contacts" }, { CydScreen::Settings, I_SLIDERS, "Settings" },
  };
  for (auto& t : tabs) {
    bool on = t.s == active;
    uint32_t c = on ? C_ACCENT : C_TXT2;
    lv_obj_t* b = col(bar, 60, 46, 2);
    lv_obj_set_flex_align(b, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(b, nav_cb, LV_EVENT_CLICKED, (void*)(intptr_t)t.s);
    label(b, t.icon, &icons_18, c);
    lv_obj_t* l = label(b, t.name, &F10, c);
    lv_obj_set_style_text_font(l, &inter_10, 0);
    if (t.s == CydScreen::Chats && unread > 0) {
      lv_obj_t* bd = badge(b, unread);
      lv_obj_add_flag(bd, LV_OBJ_FLAG_IGNORE_LAYOUT);
      lv_obj_align(bd, LV_ALIGN_TOP_MID, 12, 4);
    }
  }
}

static lv_obj_t* title_bar(lv_obj_t* root, const char* title) {
  lv_obj_t* r = row(root, 32);
  lv_obj_set_style_pad_hor(r, 10, 0);
  label(r, title, &F16B, C_TXT);
  spacer(r);
  return r;
}

static lv_obj_t* icon_btn(lv_obj_t* p, const char* icon, lv_coord_t w, lv_coord_t h, uint32_t bg, uint32_t fg,
                          lv_event_cb_t cb, void* ud, lv_coord_t radius = 8) {
  lv_obj_t* b = box(p, w, h, bg, radius, bg != 0);
  lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_bg_color(b, lv_color_hex(bg ? (bg == C_ACCENT ? 0x8AD8FF : C_KEY) : C_CARD2), LV_STATE_PRESSED);
  lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_PRESSED);
  lv_obj_t* l = label(b, icon, &icons_14, fg);
  lv_obj_center(l);
  if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, ud);
  return b;
}

static void pressable(lv_obj_t* o, uint32_t pressed_bg) {
  lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_bg_color(o, lv_color_hex(pressed_bg), LV_STATE_PRESSED);
  lv_obj_set_style_bg_opa(o, LV_OPA_COVER, LV_STATE_PRESSED);
}

void UITask::toast(const char* text) {
  if (g_toast) { lv_obj_del(g_toast); g_toast = nullptr; }
  g_toast = box(lv_layer_top(), LV_SIZE_CONTENT, 30, C_KEY, 15);
  lv_obj_set_style_pad_hor(g_toast, 14, 0);
  lv_obj_t* l = label(g_toast, text, &F12B, C_TXT);
  lv_obj_center(l);
  lv_obj_align(g_toast, LV_ALIGN_BOTTOM_MID, 0, -56);
  _toast_until = millis() + 1800;
}

// ---- message LED: common-anode RGB (active LOW). GPIO4 red, GPIO17 green, GPIO16 blue.
// Green is far brighter than red, so colours are mixed with PWM (LEDC ch 4/5; the backlight uses ch 7).
#ifndef CYD_LED_AMBER_GREEN
  #define CYD_LED_AMBER_GREEN 18   // green level (of 255) mixed into amber
#endif
#ifndef CYD_LED_GREEN_LEVEL
  #define CYD_LED_GREEN_LEVEL 120  // green alone is bright; tone it down
#endif
static bool g_led_pwm = false;

static void led_pwm_init() {
  ledcSetup(4, 5000, 8); ledcAttachPin(PIN_LED_R, 4);
  ledcSetup(5, 5000, 8); ledcAttachPin(PIN_LED_G, 5);
  ledcWrite(4, 255); ledcWrite(5, 255);   // active LOW: 255 = off
  pinMode(PIN_LED_B, OUTPUT); digitalWrite(PIN_LED_B, HIGH);
  g_led_pwm = true;
}

void UITask::ledSet(uint8_t color) {
  if (!g_led_pwm) led_pwm_init();
  uint8_t r = (color & LED_RED) ? 255 : 0;
  uint8_t g = (color == LED_AMBER) ? CYD_LED_AMBER_GREEN : (color & LED_GREEN) ? CYD_LED_GREEN_LEVEL : 0;
  ledcWrite(4, 255 - r);
  ledcWrite(5, 255 - g);
}

// =====================================================================
// screens
// =====================================================================
// Live radio values on Home (updated in loop() without rebuilding the screen).
static lv_obj_t* g_noise_lbl = nullptr;
static lv_obj_t* g_rx_lbl = nullptr;
static int g_noise_shown = 1, g_rx_shown = 1;
static void radio_refresh_labels(float bw) {
  if (g_noise_lbl) {
    int nf = noise_floor_dbm();
    if (nf != g_noise_shown) {
      g_noise_shown = nf;
      char b[12]; fmt_dbm(b, sizeof(b), nf, false);
      lv_label_set_text(g_noise_lbl, b);
      lv_obj_set_style_text_color(g_noise_lbl, lv_color_hex(noise_color(nf, bw)), 0);
    }
  }
  if (g_rx_lbl) {
    float r = radio_driver.getLastRSSI();
    int v = r < -0.5f ? (int)(r - 0.5f) : 0;
    if (v != g_rx_shown) {
      g_rx_shown = v;
      char b[12]; fmt_dbm(b, sizeof(b), v, false);
      lv_label_set_text(g_rx_lbl, b);
    }
  }
}

void UITask::buildHome() {
  lv_obj_t* root = screen_root();

  // status bar
  lv_obj_t* sb = row(root, 20, 5);
  lv_obj_set_style_pad_hor(sb, 8, 0);
  label(sb, _node_prefs->node_name, &F12B, C_TXT);
  spacer(sb);
  bool conn = hasConnection();
  if (isBluetoothEnabled()) label(sb, I_BT, &icons_14, conn ? C_ACCENT : C_TXT3);
  uint16_t mv = getBattMilliVolts();
  int pct = batt_percent(mv);
  char b[16]; snprintf(b, sizeof(b), "%d%%", pct);
  lv_obj_t* bl = label(sb, b, &F10, C_TXT2);
  lv_obj_set_style_text_font(bl, &inter_10, 0);
  label(sb, I_BATT[pct > 87 ? 4 : pct > 62 ? 3 : pct > 37 ? 2 : pct > 12 ? 1 : 0], &icons_14, pct > 20 ? C_GREEN : C_RED);

  lv_obj_t* body = col(root, 240, 1, 7);
  lv_obj_set_flex_grow(body, 1);
  lv_obj_set_style_pad_hor(body, 10, 0);
  lv_obj_set_style_pad_top(body, 4, 0);
  lv_obj_set_style_pad_bottom(body, 8, 0);
  lv_obj_add_flag(body, LV_OBJ_FLAG_SCROLLABLE);   // in case PIN + unread card + radio line don't all fit
  lv_obj_set_scroll_dir(body, LV_DIR_VER);
  lv_obj_set_scrollbar_mode(body, LV_SCROLLBAR_MODE_OFF);

  // clock
  lv_obj_t* clk = col(body, lv_pct(100), LV_SIZE_CONTENT, 2);
  lv_obj_set_flex_align(clk, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  char hm[8]; fmt_hm(clock_valid() ? now_epoch() : 0, hm, sizeof(hm));
  label(clk, hm, &inter_46b, the_mesh.clock_trusted ? C_TXT : C_TXT3);
  char date[40];
  if (clock_valid()) {
    static const char* WD[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
    static const char* MO[] = { "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" };
    struct tm tm; local_tm(now_epoch(), &tm);
    snprintf(date, sizeof(date), "%s, %d %s", WD[tm.tm_wday], tm.tm_mday, MO[tm.tm_mon]);
  } else {
    snprintf(date, sizeof(date), "Clock not set \xE2\x80\x94 waiting for phone or mesh");
  }
  label(clk, date, &F12, C_TXT2);
  if (clock_valid() && !the_mesh.clock_trusted) {
    lv_obj_t* uc = label(clk, "Time from last boot \xE2\x80\x94 not confirmed yet", &F10, C_AMBER_TXT);
    lv_obj_set_style_text_font(uc, &inter_10, 0);
  }
  // radio parameters: freq · bandwidth · SF · CR · TX power
  {
    char bw[12];
    float b = _node_prefs->bw;
    if (b == (int)b) snprintf(bw, sizeof(bw), "%d", (int)b); else snprintf(bw, sizeof(bw), "%.1f", b);
    char rp[64];
    snprintf(rp, sizeof(rp), I_SIGNAL " %.3f MHz \xC2\xB7 BW%s \xC2\xB7 SF%u \xC2\xB7 CR%u \xC2\xB7 %ddBm",
             _node_prefs->freq, bw, _node_prefs->sf, _node_prefs->cr, _node_prefs->tx_power_dbm);
    lv_obj_t* rl = label(clk, rp, &F10, C_TXT2);
    lv_obj_set_style_text_font(rl, &F10, 0);
    lv_obj_set_style_pad_top(rl, 2, 0);
  }
  if (isBluetoothEnabled() && !conn) {
    char pin[40]; snprintf(pin, sizeof(pin), I_BT "  Pair with PIN %06lu", (unsigned long)the_mesh.getBLEPin());
    label(clk, pin, &F12, C_ACCENT);
  }

  // unread card
  int unread = totalUnread();
  if (unread > 0) {
    lv_obj_t* card = row(body, 40, 8);
    lv_obj_set_style_bg_color(card, lv_color_hex(C_AMBER_BG), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 10, 0);
    lv_obj_set_style_pad_hor(card, 10, 0);
    pressable(card, 0x3A2E16);
    lv_obj_add_event_cb(card, nav_cb, LV_EVENT_CLICKED, (void*)(intptr_t)CydScreen::Chats);
    lv_obj_t* n = box(card, 22, 22, C_AMBER, 11);
    char nb[8]; snprintf(nb, sizeof(nb), "%d", unread > 99 ? 99 : unread);
    lv_obj_center(label(n, nb, &F12B, C_AMBER_INK));
    lv_obj_t* tc = col(card, 1, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(tc, 1);
    label(tc, unread == 1 ? "New message" : "New messages", &F12B, C_AMBER_TXT);
    char who[64] = "";
    for (int i = 0; i < CYD_MAX_CONVS; i++) {
      if (_convs[i].used && _convs[i].unread) {
        if (who[0]) strncat(who, ", ", sizeof(who) - strlen(who) - 1);
        strncat(who, _convs[i].name, sizeof(who) - strlen(who) - 1);
      }
    }
    lv_obj_t* wl = label(tc, who, &F10, 0xC9A45A);
    lv_obj_set_style_text_font(wl, &inter_10, 0);
    lv_label_set_long_mode(wl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(wl, lv_pct(100));
    label(card, I_RIGHT, &icons_14, C_AMBER_TXT);
  }

  // stats
  // Nodes heard in the last 24 h. (MyMesh::getRecentlyHeard() always returns its table size,
  // empty slots included, so it can't be used as a count.)
  int nheard = 0;
  if (clock_valid()) {
    uint32_t since = now_epoch() - 86400UL;
    for (int i = MAX_ANON_CONTACTS; i < the_mesh.getTotalContactSlots(); i++) {
      ContactInfo ci;
      if (the_mesh.getContactByIdx(i, ci) && ci.name[0] && ci.lastmod >= since) nheard++;
    }
  } else {
    AdvertPath* heard = (AdvertPath*)malloc(16 * sizeof(AdvertPath));
    if (heard) {
      int n = the_mesh.getRecentlyHeard(heard, 16);
      for (int i = 0; i < n; i++) if (heard[i].recv_timestamp && heard[i].name[0]) nheard++;
      free(heard);
    }
  }
  // three cards: nodes heard, RSSI of the last packet, live noise floor (both dBm; unit in the caption)
  lv_obj_t* stats = row(body, 48, 6);
  struct S { const char* k; char v[12]; uint32_t col; } st[3] = {
    { "Heard 24h", "", C_TXT }, { "Last RX dBm", "", C_TXT }, { "Noise dBm", "", C_TXT } };
  snprintf(st[0].v, sizeof(st[0].v), "%d", nheard);
  float rssi = radio_driver.getLastRSSI();
  fmt_dbm(st[1].v, sizeof(st[1].v), rssi < -0.5f ? (int)(rssi - 0.5f) : 0, false);
  int nf = noise_floor_dbm();
  fmt_dbm(st[2].v, sizeof(st[2].v), nf, false);
  st[2].col = noise_color(nf, _node_prefs->bw);
  for (int i = 0; i < 3; i++) {
    lv_obj_t* c = col(stats, 1, 48, 1);
    lv_obj_set_flex_grow(c, 1);
    lv_obj_set_style_bg_color(c, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(c, 10, 0);
    lv_obj_set_style_pad_hor(c, 8, 0);
    lv_obj_set_style_pad_ver(c, 7, 0);
    lv_obj_t* kl = label(c, st[i].k, &F10, C_TXT2);
    lv_obj_set_style_text_font(kl, &inter_10, 0);
    lv_obj_t* vl = label(c, st[i].v, &inter_17b, st[i].col);
    if (i == 1) g_rx_lbl = vl;
    if (i == 2) { g_noise_lbl = vl; g_noise_shown = nf; }
  }

  spacer(body);

  // advert button
  lv_obj_t* adv = row(body, 38, 7);
  lv_obj_set_style_bg_color(adv, lv_color_hex(C_ACCENT), 0);
  lv_obj_set_style_bg_opa(adv, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(adv, 10, 0);
  lv_obj_set_flex_align(adv, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  pressable(adv, 0x8AD8FF);
  lv_obj_add_event_cb(adv, [](lv_event_t* e) { g_ui->sendAdvert(); }, LV_EVENT_CLICKED, nullptr);
  label(adv, I_TOWER, &icons_14, C_ACC_INK);
  label(adv, "Send advert", &F12B, C_ACC_INK);

  tab_bar(root, CydScreen::Home, unread);
}

static void conv_click_cb(lv_event_t* e) { g_ui->openConversation((int)(intptr_t)lv_event_get_user_data(e)); }

void UITask::buildChats() {
  refreshChannels();
  lv_obj_t* root = screen_root();
  lv_obj_t* tb = title_bar(root, "Chats");
  char hm[8]; fmt_hm(clock_valid() ? now_epoch() : 0, hm, sizeof(hm));
  lv_obj_t* tl = label(tb, hm, &F10, C_TXT2);
  lv_obj_set_style_text_font(tl, &inter_10, 0);
  icon_btn(tb, I_PLUS, 30, 26, C_CARD2, C_ACCENT, nav_cb, (void*)(intptr_t)CydScreen::ChannelName);

  lv_obj_t* list = col(root, 240, 1, 2);
  lv_obj_set_flex_grow(list, 1);
  lv_obj_set_style_pad_hor(list, 6, 0);
  lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_scroll_dir(list, LV_DIR_VER);
  style_scrollbar(list);

  // order: most recent first; channels without messages last
  int order[CYD_MAX_CONVS], n = 0;
  for (int i = 0; i < CYD_MAX_CONVS; i++) if (_convs[i].used) order[n++] = i;
  for (int i = 1; i < n; i++) {
    int v = order[i], j = i - 1;
    while (j >= 0 && _convs[order[j]].last_ts < _convs[v].last_ts) { order[j + 1] = order[j]; j--; }
    order[j + 1] = v;
  }
  if (n == 0) {
    lv_obj_t* e = label(list, "No chats yet.\nAdd channels in the phone app,\nor open a contact.", &F12, C_TXT3);
    lv_obj_set_style_pad_top(e, 20, 0);
    lv_obj_set_style_text_align(e, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(e, lv_pct(100));
  }
  for (int i = 0; i < n; i++) {
    const CydConv& c = _convs[order[i]];
    lv_obj_t* r = row(list, 40, 8);
    lv_obj_set_style_pad_hor(r, 6, 0);
    lv_obj_set_style_radius(r, 9, 0);
    if (c.unread) { lv_obj_set_style_bg_color(r, lv_color_hex(C_CARD), 0); lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0); }
    pressable(r, C_CARD2);
    lv_obj_add_event_cb(r, conv_click_cb, LV_EVENT_CLICKED, (void*)(intptr_t)order[i]);
    avatar(r, 28, c.name, false, c.is_channel);
    lv_obj_t* tc = col(r, 1, LV_SIZE_CONTENT, 1);
    lv_obj_set_flex_grow(tc, 1);
    lv_obj_t* l1 = row(tc, LV_SIZE_CONTENT, 6);
    lv_obj_t* nm = label(l1, c.name, &F12B, C_TXT);
    lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
    lv_obj_set_flex_grow(nm, 1);
    char w[12]; fmt_when(c.last_ts, w, sizeof(w));
    lv_obj_t* wl = label(l1, w, &F10, c.unread ? C_AMBER_TXT : C_TXT3);
    lv_obj_set_style_text_font(wl, &inter_10, 0);
    lv_obj_t* l2 = row(tc, LV_SIZE_CONTENT, 6);
    lv_obj_t* last = label(l2, c.last[0] ? c.last : (c.is_channel ? "Channel" : "No messages"), &F12, C_TXT2);
    lv_obj_set_style_text_font(last, &inter_10, 0);
    lv_label_set_long_mode(last, LV_LABEL_LONG_DOT);
    lv_obj_set_flex_grow(last, 1);
    if (c.unread) badge(l2, c.unread);
  }
  tab_bar(root, CydScreen::Chats, totalUnread());
}

void UITask::buildConversation() {
  if (_open_conv < 0) { show(CydScreen::Chats); return; }
  const CydConv& c = _convs[_open_conv];
  lv_obj_t* root = screen_root();

  // header
  lv_obj_t* hd = row(root, 34, 6);
  lv_obj_set_style_bg_color(hd, lv_color_hex(C_CARD), 0);
  lv_obj_set_style_bg_opa(hd, LV_OPA_COVER, 0);
  lv_obj_set_style_border_side(hd, LV_BORDER_SIDE_BOTTOM, 0);
  lv_obj_set_style_border_width(hd, 1, 0);
  lv_obj_set_style_border_color(hd, lv_color_hex(C_BORDER), 0);
  lv_obj_set_style_pad_left(hd, 2, 0);
  lv_obj_set_style_pad_right(hd, 8, 0);
  icon_btn(hd, I_LEFT, 30, 30, 0, C_TXT, nav_cb, (void*)(intptr_t)CydScreen::Chats);
  avatar(hd, 24, c.name, false, c.is_channel);
  lv_obj_t* tc = col(hd, 1, LV_SIZE_CONTENT);
  lv_obj_set_flex_grow(tc, 1);
  if (c.is_channel) {
    lv_obj_add_flag(tc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(tc, [](lv_event_t* e) { g_ui->openChannelInfo(); }, LV_EVENT_CLICKED, nullptr);
  }
  lv_obj_t* nm = label(tc, c.name, &F12B, C_TXT);
  lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
  lv_obj_set_width(nm, lv_pct(100));
  char sub[40];
  if (c.is_channel) snprintf(sub, sizeof(sub), "channel \xC2\xB7 tap for key");
  else {
    ContactInfo* ci = the_mesh.lookupContactByPubKey(c.pub_prefix, 6);
    if (ci) route_text(*ci, sub, sizeof(sub));
    else snprintf(sub, sizeof(sub), "flood");
  }
  lv_obj_t* sl = label(tc, sub, &F10, c.is_channel ? C_TXT2 : C_GREEN);
  lv_obj_set_style_text_font(sl, &inter_10, 0);
  lv_label_set_long_mode(sl, LV_LABEL_LONG_DOT);
  lv_obj_set_width(sl, lv_pct(100));

  // messages
  lv_obj_t* list = col(root, 240, 1, 5);
  lv_obj_set_flex_grow(list, 1);
  lv_obj_set_style_pad_hor(list, 8, 0);
  lv_obj_set_style_pad_ver(list, 6, 0);
  lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_scroll_dir(list, LV_DIR_VER);
  style_scrollbar(list);
  lv_obj_set_flex_align(list, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

  lv_obj_t* last = nullptr;
  int start = (_msg_head + CYD_MAX_MSGS - _msg_count) % CYD_MAX_MSGS;
  int shown = 0;
  for (int i = 0; i < _msg_count; i++) {
    const CydMsg& m = _msgs[(start + i) % CYD_MAX_MSGS];
    if (m.conv != _open_conv) continue;
    shown++;
    lv_obj_t* b = col(list, LV_SIZE_CONTENT, LV_SIZE_CONTENT, 2);
    lv_obj_set_style_bg_color(b, lv_color_hex(m.out ? C_OUT : C_CARD2), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(b, 12, 0);
    lv_obj_set_style_pad_hor(b, 9, 0);
    lv_obj_set_style_pad_ver(b, 6, 0);
    if (c.is_channel && !m.out && m.sender[0]) {
      lv_obj_t* sn = label(b, m.sender, &F10, C_ACCENT);
      lv_obj_set_style_text_font(sn, &inter_10, 0);
    }
    lv_obj_t* t = label(b, m.text, &F12, C_TXT);
    lv_label_set_long_mode(t, LV_LABEL_LONG_WRAP);
    lv_point_t sz;   // labels sized to content ignore max_width, so size explicitly
    lv_txt_get_size(&sz, m.text, &F12, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_obj_set_width(t, LV_MIN(sz.x + 1, 172));
    char meta[40]; char hm[8]; fmt_hm(m.ts, hm, sizeof(hm));
    if (m.out) {
      char st[32];
      if (m.status == 3) snprintf(st, sizeof(st), "failed");
      else if (c.is_channel) {
        if (m.echoes) snprintf(st, sizeof(st), "heard %u repeat%s", m.echoes, m.echoes == 1 ? "" : "s");
        else snprintf(st, sizeof(st), "sent");
      } else if (m.status == 2) snprintf(st, sizeof(st), "delivered \xE2\x9C\x93");
      else if (m.status == 0) snprintf(st, sizeof(st), "sent");
      else if (m.status == 4) snprintf(st, sizeof(st), "not confirmed");
      else if (retryAttempt(m.tag) > 1) snprintf(st, sizeof(st), "retry %d/%d\xE2\x80\xA6", retryAttempt(m.tag), retryTotal(m.tag));
      else if (m.echoes) snprintf(st, sizeof(st), "heard %u repeat%s", m.echoes, m.echoes == 1 ? "" : "s");
      else snprintf(st, sizeof(st), "sending\xE2\x80\xA6");
      snprintf(meta, sizeof(meta), "%s \xC2\xB7 %s", hm, st);
    } else snprintf(meta, sizeof(meta), "%s", hm);
    if (!m.out && !c.is_channel && strncmp(m.text, INVITE_PREFIX, strlen(INVITE_PREFIX)) == 0) {
      lv_obj_t* jb = row(b, 28, 6);
      lv_obj_set_width(jb, LV_SIZE_CONTENT);
      lv_obj_set_style_bg_color(jb, lv_color_hex(C_ACCENT), 0);
      lv_obj_set_style_bg_opa(jb, LV_OPA_COVER, 0);
      lv_obj_set_style_radius(jb, 8, 0);
      lv_obj_set_style_pad_hor(jb, 12, 0);
      pressable(jb, 0x8AD8FF);
      lv_obj_add_event_cb(jb, [](lv_event_t* e) { g_ui->joinChannelFromText((const char*)lv_event_get_user_data(e)); },
                          LV_EVENT_CLICKED, (void*)m.text);
      label(jb, I_PLUS, &icons_14, C_ACC_INK);
      label(jb, "Join channel", &F12B, C_ACC_INK);
    }
    lv_obj_t* ml = label(b, meta, &F10, m.out ? (m.status == 3 ? C_RED : m.status == 4 ? C_AMBER_TXT : C_OUT_META) : C_TXT3);
    lv_obj_set_style_text_font(ml, &inter_10, 0);
    if (m.out) lv_obj_set_style_text_align(ml, LV_TEXT_ALIGN_RIGHT, 0);
    // right-align our own bubbles inside the column
    if (m.out) {
      lv_obj_t* wrap = row(list, LV_SIZE_CONTENT, 0);
      lv_obj_set_flex_align(wrap, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
      lv_obj_set_parent(b, wrap);
      last = wrap;
    } else last = b;
  }
  if (!shown) {
    lv_obj_t* e = label(list, c.is_channel ? "No messages on this channel yet" : "Say hello \xE2\x80\x94 messages appear here", &F12, C_TXT3);
    lv_obj_set_width(e, lv_pct(100));
    lv_obj_set_style_text_align(e, LV_TEXT_ALIGN_CENTER, 0);
  }

  // input bar
  lv_obj_t* ib = row(root, 40, 6);
  lv_obj_set_style_bg_color(ib, lv_color_hex(C_CARD), 0);
  lv_obj_set_style_bg_opa(ib, LV_OPA_COVER, 0);
  lv_obj_set_style_border_side(ib, LV_BORDER_SIDE_TOP, 0);
  lv_obj_set_style_border_width(ib, 1, 0);
  lv_obj_set_style_border_color(ib, lv_color_hex(C_BORDER), 0);
  lv_obj_set_style_pad_hor(ib, 6, 0);
  lv_obj_t* fake = row(ib, 30, 0);
  lv_obj_set_flex_grow(fake, 1);
  lv_obj_set_style_bg_color(fake, lv_color_hex(C_BG), 0);
  lv_obj_set_style_bg_opa(fake, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(fake, 15, 0);
  lv_obj_set_style_border_width(fake, 1, 0);
  lv_obj_set_style_border_color(fake, lv_color_hex(0x2D3640), 0);
  lv_obj_set_style_pad_hor(fake, 12, 0);
  pressable(fake, C_CARD2);
  lv_obj_add_event_cb(fake, nav_cb, LV_EVENT_CLICKED, (void*)(intptr_t)CydScreen::Compose);
  char ph[48]; snprintf(ph, sizeof(ph), "Message %s\xE2\x80\xA6", c.name);
  lv_obj_t* pl = label(fake, ph, &F12, C_TXT3);
  lv_label_set_long_mode(pl, LV_LABEL_LONG_DOT);
  lv_obj_set_flex_grow(pl, 1);
  icon_btn(ib, I_SEND, 36, 30, C_ACCENT, C_ACC_INK, nav_cb, (void*)(intptr_t)CydScreen::Compose, 15);

  if (last) { lv_obj_update_layout(list); lv_obj_scroll_to_view(last, LV_ANIM_OFF); }
}

// ---- keyboard (shared by Compose and EditName) ----
static const char* KB_LOWER[] = { "q","w","e","r","t","y","u","i","o","p","\n",
                                  "a","s","d","f","g","h","j","k","l","\n",
                                  I_SHIFT,"z","x","c","v","b","n","m",I_BKSP,"\n",
                                  "123",",","space",".",I_ENTER,"" };
static const char* KB_UPPER[] = { "Q","W","E","R","T","Y","U","I","O","P","\n",
                                  "A","S","D","F","G","H","J","K","L","\n",
                                  I_SHIFT,"Z","X","C","V","B","N","M",I_BKSP,"\n",
                                  "123",",","space",".",I_ENTER,"" };
static const char* KB_NUMS[]  = { "1","2","3","4","5","6","7","8","9","0","\n",
                                  "-","/",":",";","(",")","@","&","\"","\n",
                                  "#+=","?","!","'","*","%","+","=",I_BKSP,"\n",
                                  "abc",",","space",".",I_ENTER,"" };
static const char* KB_SYMS[]  = { "[","]","{","}","#","^","_","\\","|","~","\n",
                                  "<",">","$","`","\xC2\xA3","\xC2\xA5","\xC2\xA7","\xC2\xB0","\xC2\xB7","\n",
                                  "123","-","/",":",";","@","&","\"",I_BKSP,"\n",
                                  "abc",",","space",".",I_ENTER,"" };

static const char* KB_HEX[] = { "1","2","3","4","5","6","\n",
                                "7","8","9","0","a","b","\n",
                                "c","d","e","f","space",I_BKSP,"\n",
                                I_ENTER,"" };
static bool g_hex = false;

static void kb_apply_widths(lv_obj_t* kb) {
  if (g_hex) {
    lv_btnmatrix_set_btn_width(kb, 16, 2);   // space
    lv_btnmatrix_set_btn_width(kb, 17, 2);   // backspace
    return;
  }
  // rows 1-2: equal; row 3: shift/backspace wider; row 4: space wide
  lv_btnmatrix_set_btn_width(kb, 19, 3);   // shift / '#'
  lv_btnmatrix_set_btn_width(kb, 27, 3);   // backspace
  lv_btnmatrix_set_btn_width(kb, 28, 3);   // 123 / abc
  lv_btnmatrix_set_btn_width(kb, 29, 2);   // ,
  lv_btnmatrix_set_btn_width(kb, 30, 8);   // space
  lv_btnmatrix_set_btn_width(kb, 31, 2);   // .
  lv_btnmatrix_set_btn_width(kb, 32, 3);   // enter
}

static void kb_set_map(lv_obj_t* kb) {
  lv_btnmatrix_set_map(kb, g_hex ? KB_HEX : g_syms ? KB_SYMS : g_nums ? KB_NUMS : (g_shift ? KB_UPPER : KB_LOWER));
  kb_apply_widths(kb);
}

static void update_count() {
  if (!g_count || !g_ta) return;
  char b[16]; snprintf(b, sizeof(b), "%d / 140", (int)strlen(lv_textarea_get_text(g_ta)));
  lv_label_set_text(g_count, b);
}

// screen user_data = input mode: 1 message, 2 node name, 3 admin password, 4 console command
static void submit_text() {
  if (!g_ta) return;
  static char buf[CYD_MSG_LEN];
  strncpy(buf, lv_textarea_get_text(g_ta), sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = 0;
  int mode = (int)(intptr_t)lv_obj_get_user_data(lv_scr_act());
  int n = strlen(buf);
  while (n && buf[n - 1] == ' ') buf[--n] = 0;
  if (!n && mode != 3 && mode != 5 && mode != 7) return;   // empty key = generate one   // empty password (guest) / empty route (direct) are allowed
  g_ta = nullptr; g_count = nullptr;
  switch (mode) {
    case 1: g_ui->sendCompose(buf); break;
    case 2: g_ui->setNodeName(buf); g_ui->show(CydScreen::Settings); break;
    case 3: g_ui->submitLogin(buf); break;
    case 4: g_ui->sendCli(buf); break;
    case 5: g_ui->pathEditTyped(buf); break;
    case 6: g_ui->channelNameEntered(buf); break;
    case 7: g_ui->channelKeyEntered(buf); break;
    case 8: g_ui->contactNameEntered(buf); break;
    case 9: g_ui->contactKeyEntered(buf); break;
  }
}

static void kb_cb(lv_event_t* e) {
  lv_obj_t* kb = lv_event_get_target(e);
  uint16_t id = lv_btnmatrix_get_selected_btn(kb);
  if (id == LV_BTNMATRIX_BTN_NONE || !g_ta) return;
  const char* t = lv_btnmatrix_get_btn_text(kb, id);
  if (!t) return;
  if (!strcmp(t, I_SHIFT)) { g_shift = !g_shift; kb_set_map(kb); return; }
  if (!strcmp(t, "123")) { g_nums = true; g_syms = false; kb_set_map(kb); return; }
  if (!strcmp(t, "#+=")) { g_syms = true; kb_set_map(kb); return; }
  if (!strcmp(t, "abc")) { g_nums = false; g_syms = false; kb_set_map(kb); return; }
  if (!strcmp(t, I_BKSP)) { lv_textarea_del_char(g_ta); update_count(); return; }
  if (!strcmp(t, I_ENTER)) { submit_text(); return; }
  if (!strcmp(t, "space")) lv_textarea_add_char(g_ta, ' ');
  else lv_textarea_add_text(g_ta, t);
  if (g_shift && !g_nums && !g_syms) { g_shift = false; kb_set_map(kb); }
  update_count();
}

static lv_obj_t* make_keyboard(lv_obj_t* root, bool hex = false) {
  lv_obj_t* kb = lv_btnmatrix_create(root);
  lv_obj_set_size(kb, 240, 176);
  lv_obj_set_style_bg_color(kb, lv_color_hex(C_CARD), 0);
  lv_obj_set_style_bg_opa(kb, LV_OPA_COVER, 0);
  lv_obj_set_style_border_width(kb, 0, 0);
  lv_obj_set_style_radius(kb, 0, 0);
  lv_obj_set_style_pad_all(kb, 4, 0);
  lv_obj_set_style_pad_row(kb, 5, 0);
  lv_obj_set_style_pad_column(kb, 3, 0);
  lv_obj_set_style_bg_color(kb, lv_color_hex(C_KEY), LV_PART_ITEMS);
  lv_obj_set_style_bg_opa(kb, LV_OPA_COVER, LV_PART_ITEMS);
  lv_obj_set_style_bg_color(kb, lv_color_hex(0x46505C), LV_PART_ITEMS | LV_STATE_PRESSED);
  lv_obj_set_style_radius(kb, 6, LV_PART_ITEMS);
  lv_obj_set_style_border_width(kb, 0, LV_PART_ITEMS);
  lv_obj_set_style_shadow_width(kb, 0, LV_PART_ITEMS);
  lv_obj_set_style_text_color(kb, lv_color_hex(C_TXT), LV_PART_ITEMS);
  lv_obj_set_style_text_font(kb, &F14, LV_PART_ITEMS);
  lv_obj_set_style_outline_width(kb, 0, LV_PART_ITEMS | LV_STATE_FOCUS_KEY);
  lv_obj_set_style_outline_width(kb, 0, LV_PART_ITEMS | LV_STATE_FOCUSED);
  g_shift = false; g_nums = false; g_syms = false; g_hex = hex;
  if (hex) lv_obj_set_style_text_font(kb, &F16B, LV_PART_ITEMS);
  kb_set_map(kb);
  lv_obj_add_event_cb(kb, kb_cb, LV_EVENT_VALUE_CHANGED, nullptr);
  return kb;
}

static lv_obj_t* make_textarea(lv_obj_t* p, lv_coord_t h, const char* initial, int max_len) {
  lv_obj_t* ta = lv_textarea_create(p);
  lv_obj_set_height(ta, h);
  lv_obj_set_flex_grow(ta, 1);
  lv_obj_set_style_bg_color(ta, lv_color_hex(C_CARD), 0);
  lv_obj_set_style_border_color(ta, lv_color_hex(C_ACCENT), 0);
  lv_obj_set_style_border_width(ta, 1, 0);
  lv_obj_set_style_radius(ta, 10, 0);
  lv_obj_set_style_pad_all(ta, 7, 0);
  lv_obj_set_style_text_color(ta, lv_color_hex(C_TXT), 0);
  lv_obj_set_style_text_font(ta, &F12, 0);
  lv_obj_set_style_bg_color(ta, lv_color_hex(C_ACCENT), LV_PART_CURSOR);
  lv_obj_set_style_border_color(ta, lv_color_hex(C_ACCENT), LV_PART_CURSOR);
  lv_obj_set_style_text_color(ta, lv_color_hex(C_TXT3), LV_PART_TEXTAREA_PLACEHOLDER);
  style_scrollbar(ta);
  lv_textarea_set_max_length(ta, max_len);
  lv_textarea_set_text(ta, initial);
  lv_obj_add_state(ta, LV_STATE_FOCUSED);   // keeps the cursor visible
  return ta;
}

void UITask::buildCompose() {
  if (_open_conv < 0) { show(CydScreen::Chats); return; }
  const CydConv& c = _convs[_open_conv];
  lv_obj_t* root = screen_root();
  lv_obj_set_user_data(lv_scr_act(), (void*)1);

  lv_obj_t* hd = row(root, 26, 6);
  lv_obj_set_style_pad_left(hd, 2, 0);
  lv_obj_set_style_pad_right(hd, 8, 0);
  icon_btn(hd, I_CLOSE, 28, 24, 0, C_TXT2, nav_cb, (void*)(intptr_t)CydScreen::Conversation);
  char to[48]; snprintf(to, sizeof(to), "To  %s", c.name);
  lv_obj_t* tl = label(hd, to, &F12B, C_TXT);
  lv_label_set_long_mode(tl, LV_LABEL_LONG_DOT);
  lv_obj_set_flex_grow(tl, 1);
  g_count = label(hd, "0 / 140", &F10, C_TXT3);
  lv_obj_set_style_text_font(g_count, &inter_10, 0);

  lv_obj_t* in = row(root, 1, 6);
  lv_obj_set_flex_grow(in, 1);
  lv_obj_set_style_pad_hor(in, 6, 0);
  lv_obj_set_style_pad_bottom(in, 6, 0);
  lv_obj_set_flex_align(in, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
  g_ta = make_textarea(in, lv_pct(100), "", 140);
  lv_obj_t* send = icon_btn(in, I_SEND, 42, lv_pct(100), C_ACCENT, C_ACC_INK,
                            [](lv_event_t* e) { submit_text(); }, nullptr, 10);
  (void)send;
  make_keyboard(root);
}

static void input_screen(const char* title, const char* initial, int max_len, bool password, int mode,
                         CydScreen back, const char* hint) {
  lv_obj_t* root = screen_root();
  lv_obj_set_user_data(lv_scr_act(), (void*)(intptr_t)mode);
  lv_obj_t* hd = row(root, 26, 6);
  lv_obj_set_style_pad_left(hd, 2, 0);
  lv_obj_set_style_pad_right(hd, 8, 0);
  icon_btn(hd, I_CLOSE, 28, 24, 0, C_TXT2, nav_cb, (void*)(intptr_t)back);
  lv_obj_t* tl = label(hd, title, &F12B, C_TXT);
  lv_label_set_long_mode(tl, LV_LABEL_LONG_DOT);
  lv_obj_set_flex_grow(tl, 1);
  g_count = nullptr;
  lv_obj_t* area = col(root, 240, 1, 6);
  lv_obj_set_flex_grow(area, 1);
  lv_obj_set_style_pad_hor(area, 6, 0);
  lv_obj_t* in = row(area, 36, 6);
  g_ta = make_textarea(in, 36, initial, max_len);
  lv_textarea_set_one_line(g_ta, true);
  if (password) {
    lv_textarea_set_password_mode(g_ta, true);
    lv_obj_t* sh = box(hd, 46, 22, C_CARD2, 11);
    pressable(sh, C_KEY);
    lv_obj_t* sl = label(sh, "Show", &F10, C_ACCENT);
    lv_obj_set_style_text_font(sl, &inter_10, 0);
    lv_obj_center(sl);
    lv_obj_add_event_cb(sh, [](lv_event_t* e) {
      if (!g_ta) return;
      bool hidden = lv_textarea_get_password_mode(g_ta);
      lv_textarea_set_password_mode(g_ta, !hidden);
      lv_label_set_text((lv_obj_t*)lv_event_get_user_data(e), hidden ? "Hide" : "Show");
    }, LV_EVENT_CLICKED, sl);
  }
  icon_btn(in, I_CHECK, 42, 36, C_ACCENT, C_ACC_INK, [](lv_event_t* e) { submit_text(); }, nullptr, 10);
  if (hint && hint[0]) {
    lv_obj_t* h = label(area, hint, &F10, C_TXT2);
    lv_obj_set_style_text_font(h, &inter_10, 0);
    lv_label_set_long_mode(h, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(h, lv_pct(100));
  }
  make_keyboard(root, mode == 5 || mode == 7 || mode == 9);   // hex keypad for route IDs and channel keys
}

void UITask::buildPathInput() {
  char cur[64] = ""; size_t len = 0;
  for (int i = 0; i < _pe_n && len < sizeof(cur) - 10; i++) {
    if (i) cur[len++] = ' ';
    for (int b = 0; b < _pe_hsz; b++) len += snprintf(cur + len, sizeof(cur) - len, "%02x", _pe_path[i][b]);
  }
  cur[len] = 0;
  input_screen("Route IDs", cur, 60, false, 5, CydScreen::PathEdit,
               "Hex IDs in order, separated by spaces: e.g. a3 5f 1c. Empty = direct.");
}

void UITask::buildEditName() {
  input_screen("Node name", _node_prefs->node_name, 31, false, 2, CydScreen::Settings, "");
}

void UITask::buildLogin() {
  ContactInfo* ci = the_mesh.lookupContactByPubKey(_detail_pub, 32);
  char t[48]; snprintf(t, sizeof(t), "Log in to %s", ci ? ci->name : "node");
  input_screen(t, "", sizeof(_admin_pw) - 1, true, 3, CydScreen::ContactDetail,
               _login_msg[0] ? _login_msg : "Admin password. Leave empty for guest access.");
}

void UITask::buildCliInput() {
  input_screen("Command", "", 120, false, 4, CydScreen::Console, "e.g. ver, clock, neighbors, get radio, set tx 22");
}

static void contact_click_cb(lv_event_t* e) { g_ui->openContact((int)(intptr_t)lv_event_get_user_data(e)); }
static void filter_cb(lv_event_t* e) { g_ui->setContactFilter((int)(intptr_t)lv_event_get_user_data(e)); }

void UITask::buildContacts() {
  lv_obj_t* root = screen_root();
  int total = the_mesh.getNumContacts();
  lv_obj_t* tb = title_bar(root, "Contacts");
  char kn[24]; snprintf(kn, sizeof(kn), "%d known", total);
  lv_obj_t* kl = label(tb, kn, &F10, C_TXT2);
  lv_obj_set_style_text_font(kl, &inter_10, 0);
  icon_btn(tb, I_TOWER, 30, 26, C_CARD2, C_ACCENT, [](lv_event_t* e) { share_me_modal(); }, nullptr);
  icon_btn(tb, I_PLUS, 30, 26, C_CARD2, C_ACCENT, nav_cb, (void*)(intptr_t)CydScreen::ContactName);

  // segmented filter
  lv_obj_t* segw = row(root, 32, 0);
  lv_obj_set_style_pad_hor(segw, 8, 0);
  lv_obj_set_style_pad_bottom(segw, 6, 0);
  lv_obj_t* seg = row(segw, 26, 0);
  lv_obj_set_style_bg_color(seg, lv_color_hex(C_CARD), 0);
  lv_obj_set_style_bg_opa(seg, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(seg, 8, 0);
  lv_obj_set_style_pad_all(seg, 2, 0);
  const char* names[] = { "All", "People", "Repeaters" };
  for (int i = 0; i < 3; i++) {
    bool on = i == _contact_filter;
    lv_obj_t* s = box(seg, 1, 22, on ? C_KEY : 0, 6, on);
    lv_obj_set_flex_grow(s, 1);
    pressable(s, C_CARD2);
    lv_obj_add_event_cb(s, filter_cb, LV_EVENT_CLICKED, (void*)(intptr_t)i);
    lv_obj_t* l = label(s, names[i], &F10, on ? C_TXT : C_TXT2);
    lv_obj_set_style_text_font(l, &inter_10, 0);
    lv_obj_center(l);
  }

  lv_obj_t* list = col(root, 240, 1, 0);
  lv_obj_set_flex_grow(list, 1);
  lv_obj_set_style_pad_hor(list, 6, 0);
  lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_scroll_dir(list, LV_DIR_VER);
  style_scrollbar(list);

  // collect + sort by lastmod (newest first), cap for RAM
  const int CAP = 24;   // each row is ~6 LVGL objects; keep the screen well inside the heap
  static int idx[CAP]; static uint32_t mod[CAP];
  int n = 0;
  // contacts[] starts with MAX_ANON_CONTACTS reserved slots; getContactByIdx() takes raw slot indexes
  for (int i = MAX_ANON_CONTACTS; i < the_mesh.getTotalContactSlots(); i++) {
    ContactInfo ci;
    if (!the_mesh.getContactByIdx(i, ci) || !ci.name[0]) continue;
    bool person = ci.type == ADV_TYPE_CHAT;
    if (_contact_filter == 1 && !person) continue;
    if (_contact_filter == 2 && person) continue;
    if (n < CAP) { idx[n] = i; mod[n] = ci.lastmod; n++; }
    else {
      int w = 0; for (int k = 1; k < CAP; k++) if (mod[k] < mod[w]) w = k;
      if (ci.lastmod > mod[w]) { idx[w] = i; mod[w] = ci.lastmod; }
    }
  }
  for (int i = 1; i < n; i++) {
    int vi = idx[i]; uint32_t vm = mod[i]; int j = i - 1;
    while (j >= 0 && mod[j] < vm) { idx[j + 1] = idx[j]; mod[j + 1] = mod[j]; j--; }
    idx[j + 1] = vi; mod[j + 1] = vm;
  }
  if (n == 0) {
    lv_obj_t* e = label(list, "Nobody heard yet.\nSend an advert from Home.", &F12, C_TXT3);
    lv_obj_set_width(e, lv_pct(100));
    lv_obj_set_style_text_align(e, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_pad_top(e, 20, 0);
  }
  for (int i = 0; i < n; i++) {
    ContactInfo ci;
    if (!the_mesh.getContactByIdx(idx[i], ci)) continue;
    lv_obj_t* r = row(list, 38, 8);
    lv_obj_set_style_pad_hor(r, 6, 0);
    lv_obj_set_style_border_side(r, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(r, 1, 0);
    lv_obj_set_style_border_color(r, lv_color_hex(C_DIVIDER), 0);
    pressable(r, C_CARD);
    lv_obj_add_event_cb(r, contact_click_cb, LV_EVENT_CLICKED, (void*)(intptr_t)idx[i]);
    bool person = ci.type == ADV_TYPE_CHAT;
    avatar(r, 26, ci.name, !person, false);
    lv_obj_t* tc = col(r, 1, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(tc, 1);
    lv_obj_t* nm = label(tc, ci.name, &F12B, C_TXT);
    lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
    lv_obj_set_width(nm, lv_pct(100));
    const char* kind = ci.type == ADV_TYPE_REPEATER ? "Repeater \xC2\xB7 " : ci.type == ADV_TYPE_ROOM ? "Room \xC2\xB7 " : ci.type == ADV_TYPE_SENSOR ? "Sensor \xC2\xB7 " : "";
    char route[40], meta[56];
    route_text(ci, route, sizeof(route));
    snprintf(meta, sizeof(meta), "%s%s", kind, route);
    lv_obj_t* ml = label(tc, meta, &F10, C_TXT2);
    lv_obj_set_style_text_font(ml, &inter_10, 0);
    lv_label_set_long_mode(ml, LV_LABEL_LONG_DOT);
    lv_obj_set_width(ml, lv_pct(100));
    char ago[12]; fmt_ago(ci.lastmod, ago, sizeof(ago));
    lv_obj_t* al = label(r, ago, &F10, C_TXT3);
    lv_obj_set_style_text_font(al, &inter_10, 0);
  }
  tab_bar(root, CydScreen::Contacts, totalUnread());
}

static lv_obj_t* action_btn(lv_obj_t* p, const char* icon, const char* text, uint32_t bg, uint32_t fg, lv_event_cb_t cb) {
  lv_obj_t* b = row(p, 40, 6);
  lv_obj_set_width(b, 110);
  lv_obj_set_style_bg_color(b, lv_color_hex(bg), 0);
  lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(b, 10, 0);
  lv_obj_set_flex_align(b, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  pressable(b, bg == C_ACCENT ? 0x8AD8FF : C_KEY);
  lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, nullptr);
  label(b, icon, &icons_14, fg);
  label(b, text, &F12B, fg);
  return b;
}

void UITask::buildContactDetail() {
  ContactInfo* cp = the_mesh.lookupContactByPubKey(_detail_pub, 32);
  if (!cp) { show(CydScreen::Contacts); return; }
  ContactInfo ci = *cp;
  lv_obj_t* root = screen_root();

  lv_obj_t* hd = row(root, 34, 4);
  lv_obj_set_style_pad_left(hd, 2, 0);
  icon_btn(hd, I_LEFT, 30, 30, 0, C_TXT, nav_cb, (void*)(intptr_t)CydScreen::Contacts);
  label(hd, "Contact", &F16B, C_TXT);

  lv_obj_t* body = col(root, 240, 1, 8);
  lv_obj_set_flex_grow(body, 1);
  lv_obj_set_style_pad_hor(body, 10, 0);
  lv_obj_set_style_pad_bottom(body, 8, 0);
  lv_obj_add_flag(body, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_scroll_dir(body, LV_DIR_VER);
  style_scrollbar(body);

  bool person = ci.type == ADV_TYPE_CHAT;
  lv_obj_t* top = row(body, 52, 10);
  avatar(top, 48, ci.name, !person, false);
  lv_obj_t* tc = col(top, 1, LV_SIZE_CONTENT, 2);
  lv_obj_set_flex_grow(tc, 1);
  lv_obj_t* nm = label(tc, ci.name, &F16B, C_TXT);
  lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
  lv_obj_set_width(nm, lv_pct(100));
  const char* kind = ci.type == ADV_TYPE_REPEATER ? "Repeater" : ci.type == ADV_TYPE_ROOM ? "Room server" : ci.type == ADV_TYPE_SENSOR ? "Sensor" : "Person";
  label(tc, kind, &F12, C_TXT2);

  // facts card
  lv_obj_t* card = col(body, lv_pct(100), LV_SIZE_CONTENT, 0);
  lv_obj_set_style_bg_color(card, lv_color_hex(C_CARD), 0);
  lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(card, 10, 0);
  lv_obj_set_style_pad_hor(card, 10, 0);
  char route[48]; route_text(ci, route, sizeof(route));
  char ago[16]; fmt_ago(ci.lastmod, ago, sizeof(ago));
  char key[20]; snprintf(key, sizeof(key), "%02X%02X%02X%02X", ci.id.pub_key[0], ci.id.pub_key[1], ci.id.pub_key[2], ci.id.pub_key[3]);
  const char* rows_k[] = { "Route", "Last heard", "Key", "Ping" };
  const char* rows_v[] = { route, ago[0] ? ago : "\xE2\x80\x94", key, _ping_result[0] ? _ping_result : "\xE2\x80\x94" };
  for (int i = 0; i < 4; i++) {
    lv_obj_t* r = row(card, 28, 8);
    if (i < 3) {
      lv_obj_set_style_border_side(r, LV_BORDER_SIDE_BOTTOM, 0);
      lv_obj_set_style_border_width(r, 1, 0);
      lv_obj_set_style_border_color(r, lv_color_hex(C_BORDER), 0);
    }
    lv_obj_t* k = label(r, rows_k[i], &F12, C_TXT2);
    lv_obj_set_width(k, 70);
    lv_obj_t* v = label(r, rows_v[i], &F12, i == 3 && _ping_result[0] ? C_ACCENT : C_TXT);
    lv_label_set_long_mode(v, LV_LABEL_LONG_DOT);
    lv_obj_set_flex_grow(v, 1);
    lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_RIGHT, 0);
  }

  // actions: two per row
  bool node = ci.type == ADV_TYPE_REPEATER || ci.type == ADV_TYPE_ROOM;
  auto pair = [&](void) {
    lv_obj_t* r = row(body, 40, 0);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    return r;
  };
  if (node) {
    lv_obj_t* a0 = pair();
    action_btn(a0, I_INFO, "Status", C_ACCENT, C_ACC_INK, [](lv_event_t* e) { g_ui->adminOpen(CydScreen::Status); });
    action_btn(a0, I_SLIDERS, "Console", C_ACCENT, C_ACC_INK, [](lv_event_t* e) { g_ui->adminOpen(CydScreen::Console); });
  }
  lv_obj_t* a1 = pair();
  if (person || ci.type == ADV_TYPE_ROOM)
    action_btn(a1, I_CHAT, "Message", node ? C_CARD2 : C_ACCENT, node ? C_TXT : C_ACC_INK, [](lv_event_t* e) { g_ui->contactMessage(); });
  action_btn(a1, I_TOWER, "Ping", C_CARD2, C_TXT, [](lv_event_t* e) { g_ui->contactPing(); });
  lv_obj_t* a2 = pair();
  action_btn(a2, I_SYNC, "Reset path", C_CARD2, C_TXT, [](lv_event_t* e) { g_ui->contactResetPath(); });
  action_btn(a2, I_SIGNAL, "Edit path", C_CARD2, C_TXT, [](lv_event_t* e) { g_ui->pathEditOpen(); });
  a2 = pair();
  if (_delete_armed)
    action_btn(a2, I_CLOSE, "Confirm", 0x5A1F1F, C_RED, [](lv_event_t* e) { g_ui->contactDelete(); });
  else
    action_btn(a2, I_CLOSE, "Delete", C_CARD2, C_RED, [](lv_event_t* e) { g_ui->contactDelete(); });
  if (node && (hasSavedPassword(ci.id.pub_key) || isAdminFor(ci.id.pub_key))) {
    lv_obj_t* fr = row(body, 34, 6);
    lv_obj_set_flex_align(fr, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_radius(fr, 10, 0);
    pressable(fr, C_CARD);
    lv_obj_add_event_cb(fr, [](lv_event_t* e) { g_ui->forgetPassword(); }, LV_EVENT_CLICKED, nullptr);
    label(fr, I_LOCK, &icons_14, C_TXT2);
    label(fr, hasSavedPassword(ci.id.pub_key) ? "Forget saved password" : "Log out", &F12, C_TXT2);
  }

  tab_bar(root, CydScreen::Contacts, totalUnread());
}

static lv_obj_t* sub_header(lv_obj_t* root, const char* title, CydScreen back) {
  lv_obj_t* hd = row(root, 34, 4);
  lv_obj_set_style_pad_left(hd, 2, 0);
  lv_obj_set_style_pad_right(hd, 8, 0);
  icon_btn(hd, I_LEFT, 30, 30, 0, C_TXT, nav_cb, (void*)(intptr_t)back);
  lv_obj_t* t = label(hd, title, &F16B, C_TXT);
  lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
  lv_obj_set_flex_grow(t, 1);
  return hd;
}

static void fmt_dur(uint32_t s, char* b, size_t n) {
  if (s >= 86400) snprintf(b, n, "%lud %luh", (unsigned long)(s / 86400), (unsigned long)(s % 86400 / 3600));
  else if (s >= 3600) snprintf(b, n, "%luh %lum", (unsigned long)(s / 3600), (unsigned long)(s % 3600 / 60));
  else snprintf(b, n, "%lum %lus", (unsigned long)(s / 60), (unsigned long)(s % 60));
}

void UITask::buildStatus() {
  ContactInfo* ci = the_mesh.lookupContactByPubKey(_detail_pub, 32);
  lv_obj_t* root = screen_root();
  char t[48]; snprintf(t, sizeof(t), "%s", ci ? ci->name : "Status");
  lv_obj_t* hd = sub_header(root, t, CydScreen::ContactDetail);
  icon_btn(hd, I_SYNC, 30, 26, C_CARD2, C_ACCENT, [](lv_event_t* e) { g_ui->requestStatus(); }, nullptr);

  lv_obj_t* body = col(root, 240, 1, 6);
  lv_obj_set_flex_grow(body, 1);
  lv_obj_set_style_pad_hor(body, 8, 0);
  lv_obj_set_style_pad_bottom(body, 8, 0);
  lv_obj_add_flag(body, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_scroll_dir(body, LV_DIR_VER);
  style_scrollbar(body);

  if (_status_len < 48) {
    lv_obj_t* l = label(body, _status_pending ? "Requesting status\xE2\x80\xA6" : "No status yet \xE2\x80\x94 tap refresh", &F12, C_TXT2);
    lv_obj_set_style_pad_top(l, 20, 0);
    lv_obj_set_width(l, lv_pct(100));
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    tab_bar(root, CydScreen::Contacts, totalUnread());
    return;
  }
  // RepeaterStats layout (simple_repeater/MyMesh.h)
  auto u16 = [&](int o) { uint16_t v; memcpy(&v, &_status[o], 2); return v; };
  auto i16 = [&](int o) { int16_t v; memcpy(&v, &_status[o], 2); return v; };
  auto u32 = [&](int o) { uint32_t v; memcpy(&v, &_status[o], 4); return v; };
  char v[12][24];
  snprintf(v[0], 24, "%u.%02u V", u16(0) / 1000, u16(0) % 1000 / 10);
  fmt_dur(u32(20), v[1], 24);
  snprintf(v[2], 24, "%d dBm", i16(4));
  snprintf(v[3], 24, "%d dBm", i16(6));
  snprintf(v[4], 24, "%d dB", i16(42) / 4);
  fmt_dur(u32(16), v[5], 24);
  snprintf(v[6], 24, "%lu", (unsigned long)u32(8));
  snprintf(v[7], 24, "%lu", (unsigned long)u32(12));
  snprintf(v[8], 24, "%lu / %lu", (unsigned long)u32(24), (unsigned long)u32(28));
  snprintf(v[9], 24, "%lu / %lu", (unsigned long)u32(32), (unsigned long)u32(36));
  snprintf(v[10], 24, "%u / %u", u16(44), u16(46));
  snprintf(v[11], 24, "%u \xC2\xB7 q %u", u16(40), u16(2));
  const char* k[12] = { "Battery", "Uptime", "Noise floor", "Last RSSI", "Last SNR", "TX airtime",
                        "Packets in", "Packets out", "Sent fl / dir", "Recv fl / dir", "Dups dir / fl", "Errors \xC2\xB7 queue" };
  for (int i = 0; i < 12; i += 2) {
    lv_obj_t* r = row(body, 46, 6);
    for (int j = i; j < i + 2; j++) {
      lv_obj_t* c = col(r, 1, 46, 1);
      lv_obj_set_flex_grow(c, 1);
      lv_obj_set_style_bg_color(c, lv_color_hex(C_CARD), 0);
      lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
      lv_obj_set_style_radius(c, 10, 0);
      lv_obj_set_style_pad_hor(c, 8, 0);
      lv_obj_set_style_pad_ver(c, 6, 0);
      lv_obj_t* kl = label(c, k[j], &F10, C_TXT2);
      lv_obj_set_style_text_font(kl, &inter_10, 0);
      label(c, v[j], &F12B, C_TXT);
    }
  }
  char upd[40]; unsigned long ago = (millis() - _status_at) / 1000;
  snprintf(upd, sizeof(upd), _status_pending ? "Refreshing\xE2\x80\xA6" : "Updated %lus ago", ago);
  lv_obj_t* ul = label(body, upd, &F10, C_TXT3);
  lv_obj_set_style_text_font(ul, &inter_10, 0);
  tab_bar(root, CydScreen::Contacts, totalUnread());
}

static void cli_chip_cb(lv_event_t* e) { g_ui->sendCli((const char*)lv_event_get_user_data(e)); }

void UITask::buildConsole() {
  ContactInfo* ci = the_mesh.lookupContactByPubKey(_detail_pub, 32);
  lv_obj_t* root = screen_root();
  char t[48]; snprintf(t, sizeof(t), "Console \xC2\xB7 %s", ci ? ci->name : "");
  sub_header(root, t, CydScreen::ContactDetail);

  lv_obj_t* log = col(root, 240, 1, 0);
  lv_obj_set_flex_grow(log, 1);
  lv_obj_set_style_bg_color(log, lv_color_hex(0x080B10), 0);
  lv_obj_set_style_bg_opa(log, LV_OPA_COVER, 0);
  lv_obj_set_style_pad_all(log, 8, 0);
  lv_obj_add_flag(log, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_scroll_dir(log, LV_DIR_VER);
  style_scrollbar(log);
  lv_obj_t* last = nullptr;
  if (!_console || !_console[0]) {
    last = label(log, "Run a command on this node.\nReplies appear here.", &F12, C_TXT3);
  } else {
    // one label per line so commands can be coloured
    const char* p = _console;
    while (*p) {
      const char* nl = strchr(p, '\n');
      size_t n = nl ? (size_t)(nl - p) : strlen(p);
      char line[200]; if (n >= sizeof(line)) n = sizeof(line) - 1;
      memcpy(line, p, n); line[n] = 0;
      bool cmd = line[0] == '>' && line[1] == ' ';
      lv_obj_t* l = label(log, line, &F12, cmd ? C_ACCENT : C_TXT);
      lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
      lv_obj_set_width(l, lv_pct(100));
      if (cmd) lv_obj_set_style_pad_top(l, 4, 0);
      last = l;
      p += n + (nl ? 1 : 0);
    }
    if (_cli_pending) last = label(log, "\xE2\x80\xA6", &F12, C_TXT3);
  }

  // quick commands
  lv_obj_t* chips = row(root, 34, 6);
  lv_obj_set_style_pad_hor(chips, 6, 0);
  lv_obj_add_flag(chips, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_scroll_dir(chips, LV_DIR_HOR);
  lv_obj_set_scrollbar_mode(chips, LV_SCROLLBAR_MODE_OFF);
  static const char* CMDS[] = { "ver", "clock", "neighbors", "get radio", "advert", "clock sync" };
  for (auto c : CMDS) {
    lv_obj_t* b = box(chips, LV_SIZE_CONTENT, 26, C_CARD2, 13);
    lv_obj_set_style_pad_hor(b, 10, 0);
    pressable(b, C_KEY);
    lv_obj_add_event_cb(b, cli_chip_cb, LV_EVENT_CLICKED, (void*)c);
    lv_obj_center(label(b, c, &F12, C_TXT));
  }

  lv_obj_t* ib = row(root, 40, 6);
  lv_obj_set_style_bg_color(ib, lv_color_hex(C_CARD), 0);
  lv_obj_set_style_bg_opa(ib, LV_OPA_COVER, 0);
  lv_obj_set_style_pad_hor(ib, 6, 0);
  lv_obj_t* fake = row(ib, 30, 0);
  lv_obj_set_flex_grow(fake, 1);
  lv_obj_set_style_bg_color(fake, lv_color_hex(C_BG), 0);
  lv_obj_set_style_bg_opa(fake, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(fake, 15, 0);
  lv_obj_set_style_border_width(fake, 1, 0);
  lv_obj_set_style_border_color(fake, lv_color_hex(0x2D3640), 0);
  lv_obj_set_style_pad_hor(fake, 12, 0);
  pressable(fake, C_CARD2);
  lv_obj_add_event_cb(fake, nav_cb, LV_EVENT_CLICKED, (void*)(intptr_t)CydScreen::CliInput);
  label(fake, "Type a command\xE2\x80\xA6", &F12, C_TXT3);

  if (last) { lv_obj_update_layout(log); lv_obj_scroll_to_view(last, LV_ANIM_OFF); }
}

static void pe_add_cb(lv_event_t* e) { g_ui->pathEditAdd((int)(intptr_t)lv_event_get_user_data(e)); }
static void pe_rm_cb(lv_event_t* e) { g_ui->pathEditRemove((int)(intptr_t)lv_event_get_user_data(e)); }

static lv_obj_t* chip(lv_obj_t* p, const char* text, uint32_t bg, uint32_t fg) {
  lv_obj_t* c = box(p, LV_SIZE_CONTENT, 24, bg, 12);
  lv_obj_set_style_pad_hor(c, 9, 0);
  lv_obj_t* l = label(c, text, &F12, fg);
  lv_obj_center(l);
  return c;
}

void UITask::buildPathEdit() {
  ContactInfo* cp = the_mesh.lookupContactByPubKey(_detail_pub, 32);
  if (!cp) { show(CydScreen::Contacts); return; }
  lv_obj_t* root = screen_root();
  char t[48]; snprintf(t, sizeof(t), "Route to %s", cp->name);
  sub_header(root, t, CydScreen::ContactDetail);

  lv_obj_t* body = col(root, 240, 1, 6);
  lv_obj_set_flex_grow(body, 1);
  lv_obj_set_style_pad_hor(body, 8, 0);

  // current route as chips (tap a hop to remove it)
  lv_obj_t* rc = box(body, lv_pct(100), LV_SIZE_CONTENT, C_CARD, 10);
  lv_obj_set_flex_flow(rc, LV_FLEX_FLOW_ROW_WRAP);
  lv_obj_set_flex_align(rc, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_all(rc, 8, 0);
  lv_obj_set_style_pad_row(rc, 6, 0);
  lv_obj_set_style_pad_column(rc, 4, 0);
  chip(rc, "You", C_ACC_SOFT, C_ACCENT);
  for (int i = 0; i < _pe_n; i++) {
    label(rc, I_RIGHT, &icons_14, C_TXT3);
    char nm[28];
    ContactInfo* r = the_mesh.lookupContactByPubKey(_pe_path[i], _pe_hsz);
    if (r && r->name[0]) snprintf(nm, sizeof(nm), "%s " I_CLOSE, r->name);
    else snprintf(nm, sizeof(nm), "%02X " I_CLOSE, _pe_path[i][0]);
    lv_obj_t* c = chip(rc, nm, C_KEY, C_TXT);
    pressable(c, 0x5A1F1F);
    lv_obj_add_event_cb(c, pe_rm_cb, LV_EVENT_CLICKED, (void*)(intptr_t)i);
  }
  label(rc, I_RIGHT, &icons_14, C_TXT3);
  chip(rc, cp->name, C_CARD2, C_TXT);

  lv_obj_t* hint = label(body, _pe_n ? "Tap a hop to remove it. Add repeaters, or type IDs:" : "No hops = direct. Add repeaters, or type IDs:", &F10, C_TXT2);
  lv_obj_set_style_text_font(hint, &inter_10, 0);

  // repeater picker, most recently heard first
  lv_obj_t* list = col(body, lv_pct(100), 1, 0);
  lv_obj_set_flex_grow(list, 1);
  lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_scroll_dir(list, LV_DIR_VER);
  style_scrollbar(list);
  const int CAP = 16;
  int idx[CAP]; uint32_t mod[CAP]; int n = 0;
  for (int i = MAX_ANON_CONTACTS; i < the_mesh.getTotalContactSlots(); i++) {
    ContactInfo r;
    if (!the_mesh.getContactByIdx(i, r) || !r.name[0]) continue;
    if (r.type != ADV_TYPE_REPEATER && r.type != ADV_TYPE_ROOM) continue;
    if (memcmp(r.id.pub_key, _detail_pub, 32) == 0) continue;
    if (n < CAP) { idx[n] = i; mod[n] = r.lastmod; n++; }
    else { int w = 0; for (int k = 1; k < CAP; k++) if (mod[k] < mod[w]) w = k; if (r.lastmod > mod[w]) { idx[w] = i; mod[w] = r.lastmod; } }
  }
  for (int i = 1; i < n; i++) { int vi = idx[i]; uint32_t vm = mod[i]; int j = i - 1; while (j >= 0 && mod[j] < vm) { idx[j+1] = idx[j]; mod[j+1] = mod[j]; j--; } idx[j+1] = vi; mod[j+1] = vm; }
  if (!n) label(list, "No repeaters known yet", &F12, C_TXT3);
  for (int i = 0; i < n; i++) {
    ContactInfo r; the_mesh.getContactByIdx(idx[i], r);
    lv_obj_t* row_ = row(list, 34, 8);
    lv_obj_set_style_pad_hor(row_, 6, 0);
    lv_obj_set_style_border_side(row_, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(row_, 1, 0);
    lv_obj_set_style_border_color(row_, lv_color_hex(C_DIVIDER), 0);
    pressable(row_, C_CARD);
    lv_obj_add_event_cb(row_, pe_add_cb, LV_EVENT_CLICKED, (void*)(intptr_t)idx[i]);
    avatar(row_, 22, r.name, true, false);
    lv_obj_t* nm = label(row_, r.name, &F12, C_TXT);
    lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
    lv_obj_set_flex_grow(nm, 1);
    char ago[12]; fmt_ago(r.lastmod, ago, sizeof(ago));
    lv_obj_t* al = label(row_, ago, &F10, C_TXT3);
    lv_obj_set_style_text_font(al, &inter_10, 0);
    label(row_, I_PLUS, &icons_14, C_ACCENT);
  }

  // save bar
  lv_obj_t* bar = row(root, 46, 8);
  lv_obj_set_style_pad_hor(bar, 8, 0);
  lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_t* b1 = action_btn(bar, I_SYNC, "Flood", C_CARD2, C_TXT, [](lv_event_t* e) { g_ui->pathEditSave(true); });
  lv_obj_t* b2 = action_btn(bar, I_HASH, "IDs", C_CARD2, C_TXT, nav_cb);
  lv_obj_remove_event_cb(b2, nav_cb);
  lv_obj_add_event_cb(b2, nav_cb, LV_EVENT_CLICKED, (void*)(intptr_t)CydScreen::PathInput);
  lv_obj_t* b3 = action_btn(bar, I_CHECK, "Save", C_ACCENT, C_ACC_INK, [](lv_event_t* e) { g_ui->pathEditSave(false); });
  lv_obj_set_width(b1, 70); lv_obj_set_width(b2, 64); lv_obj_set_width(b3, 80);
}

void UITask::buildChannelName() {
  input_screen("New channel: name", "", 31, false, 6, CydScreen::Chats, "Start with # (e.g. #test) to join a public hashtag channel. Any other name: a private channel, key next.");
}

void UITask::buildChannelKey() {
  char t[48]; snprintf(t, sizeof(t), "Key for %s", _new_ch_name);
  input_screen(t, "", 60, false, 7, CydScreen::ChannelName,
               "Shared key: 32 hex digits (spaces OK). Leave empty to create a new private channel with a random key.");
}

void UITask::buildChannelInfo() {
  ChannelDetails cd;
  if (_info_chan < 0 || !the_mesh.getChannel(_info_chan, cd) || !cd.name[0]) { show(CydScreen::Chats); return; }
  lv_obj_t* root = screen_root();
  sub_header(root, cd.name, _open_conv >= 0 ? CydScreen::Conversation : CydScreen::Chats);
  lv_obj_t* body = col(root, 240, 1, 8);
  lv_obj_set_flex_grow(body, 1);
  lv_obj_set_style_pad_hor(body, 10, 0);
  lv_obj_add_flag(body, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_scroll_dir(body, LV_DIR_VER);

  lv_obj_t* k = label(body, "Channel key (hex). Share it to let others join:", &F10, C_TXT2);
  lv_obj_set_style_text_font(k, &inter_10, 0);
  lv_obj_t* card = col(body, lv_pct(100), LV_SIZE_CONTENT, 2);
  lv_obj_set_style_bg_color(card, lv_color_hex(C_CARD), 0);
  lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(card, 10, 0);
  lv_obj_set_style_pad_all(card, 10, 0);
  for (int line = 0; line < 2; line++) {
    char hx[40]; int n = 0;
    for (int i = 0; i < 8; i++) {
      n += snprintf(hx + n, sizeof(hx) - n, "%02x", cd.channel.secret[line * 8 + i]);
      if (i == 3) hx[n++] = ' ';
    }
    hx[n] = 0;
    label(card, hx, &F16B, C_TXT);
  }

  lv_obj_t* r0 = row(body, 40, 0);
  lv_obj_set_flex_align(r0, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  action_btn(r0, I_SEND, "Share via DM", C_ACCENT, C_ACC_INK, nav_cb);
  lv_obj_remove_event_cb(lv_obj_get_child(r0, 0), nav_cb);
  lv_obj_add_event_cb(lv_obj_get_child(r0, 0), nav_cb, LV_EVENT_CLICKED, (void*)(intptr_t)CydScreen::SharePick);
  lv_obj_set_width(lv_obj_get_child(r0, 0), 160);
  lv_obj_t* r = row(body, 40, 0);
  lv_obj_set_flex_align(r, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  if (_leave_armed) action_btn(r, I_CLOSE, "Confirm leave", 0x5A1F1F, C_RED, [](lv_event_t* e) { g_ui->leaveChannel(); });
  else action_btn(r, I_CLOSE, "Leave channel", C_CARD2, C_RED, [](lv_event_t* e) { g_ui->leaveChannel(); });
  lv_obj_set_width(lv_obj_get_child(r, 0), 160);
  tab_bar(root, CydScreen::Chats, totalUnread());
}

void UITask::buildContactType() {
  lv_obj_t* root = screen_root();
  char t[48]; snprintf(t, sizeof(t), "%s is a\xE2\x80\xA6", _new_ct_name);
  sub_header(root, t, CydScreen::ContactKey);
  lv_obj_t* body = col(root, 240, 1, 10);
  lv_obj_set_flex_grow(body, 1);
  lv_obj_set_style_pad_all(body, 14, 0);
  struct T { const char* icon; const char* name; uint8_t type; } ts[] = {
    { I_USER, "Person", ADV_TYPE_CHAT }, { I_TOWER, "Repeater", ADV_TYPE_REPEATER }, { I_CHAT, "Room server", ADV_TYPE_ROOM } };
  for (auto& x : ts) {
    lv_obj_t* b = row(body, 46, 10);
    lv_obj_set_style_bg_color(b, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(b, 10, 0);
    lv_obj_set_style_pad_hor(b, 14, 0);
    pressable(b, C_CARD2);
    lv_obj_add_event_cb(b, [](lv_event_t* e) { g_ui->contactTypeChosen((uint8_t)(intptr_t)lv_event_get_user_data(e)); },
                        LV_EVENT_CLICKED, (void*)(intptr_t)x.type);
    label(b, x.icon, &icons_18, C_ACCENT);
    label(b, x.name, &F16B, C_TXT);
  }
}

static void share_pick_cb(lv_event_t* e) { g_ui->shareChannelTo((int)(intptr_t)lv_event_get_user_data(e)); }

void UITask::buildSharePick() {
  ChannelDetails cd;
  if (!the_mesh.getChannel(_info_chan, cd)) { show(CydScreen::Chats); return; }
  lv_obj_t* root = screen_root();
  char t[48]; snprintf(t, sizeof(t), "Share %s with\xE2\x80\xA6", cd.name);
  sub_header(root, t, CydScreen::ChannelInfo);
  lv_obj_t* list = col(root, 240, 1, 0);
  lv_obj_set_flex_grow(list, 1);
  lv_obj_set_style_pad_hor(list, 6, 0);
  lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_scroll_dir(list, LV_DIR_VER);
  style_scrollbar(list);
  int shown = 0;
  for (int i = MAX_ANON_CONTACTS; i < the_mesh.getTotalContactSlots() && shown < 30; i++) {
    ContactInfo ci;
    if (!the_mesh.getContactByIdx(i, ci) || !ci.name[0] || ci.type != ADV_TYPE_CHAT) continue;
    shown++;
    lv_obj_t* r = row(list, 38, 8);
    lv_obj_set_style_pad_hor(r, 6, 0);
    lv_obj_set_style_border_side(r, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(r, 1, 0);
    lv_obj_set_style_border_color(r, lv_color_hex(C_DIVIDER), 0);
    pressable(r, C_CARD);
    lv_obj_add_event_cb(r, share_pick_cb, LV_EVENT_CLICKED, (void*)(intptr_t)i);
    avatar(r, 26, ci.name, false, false);
    lv_obj_t* nm = label(r, ci.name, &F12B, C_TXT);
    lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
    lv_obj_set_flex_grow(nm, 1);
    label(r, I_SEND, &icons_14, C_ACCENT);
  }
  if (!shown) label(list, "No people in contacts yet", &F12, C_TXT3);
  lv_obj_t* h = label(root, "Sent as an encrypted direct message. Never post a key in a channel.", &F10, C_TXT2);
  lv_obj_set_style_text_font(h, &inter_10, 0);
  lv_label_set_long_mode(h, LV_LABEL_LONG_WRAP);
  lv_obj_set_width(h, 228);
  lv_obj_set_style_pad_all(h, 6, 0);
}

static void share_me_modal() {
  close_modal();
  g_modal = box(lv_layer_top(), 240, 320, 0x000000, 0);
  lv_obj_set_style_bg_opa(g_modal, LV_OPA_70, 0);
  lv_obj_add_flag(g_modal, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(g_modal, [](lv_event_t* e) { if (lv_event_get_target(e) == g_modal) close_modal(); }, LV_EVENT_CLICKED, nullptr);
  lv_obj_t* card = col(g_modal, 210, LV_SIZE_CONTENT, 8);
  lv_obj_center(card);
  lv_obj_set_style_bg_color(card, lv_color_hex(C_CARD), 0);
  lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(card, 12, 0);
  lv_obj_set_style_pad_all(card, 12, 0);
  label(card, "Share my contact", &F16B, C_TXT);
  lv_obj_t* h = label(card, "Sends your advert so others can add you.", &F10, C_TXT2);
  lv_obj_set_style_text_font(h, &inter_10, 0);
  lv_label_set_long_mode(h, LV_LABEL_LONG_WRAP);
  lv_obj_set_width(h, lv_pct(100));
  const char* names[] = { "Nearby (zero hop)", "Whole mesh (flood)" };
  for (int i = 0; i < 2; i++) {
    lv_obj_t* b = row(card, 38, 6);
    lv_obj_set_style_bg_color(b, lv_color_hex(i ? C_CARD2 : C_ACCENT), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(b, 10, 0);
    lv_obj_set_flex_align(b, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    pressable(b, i ? C_KEY : 0x8AD8FF);
    lv_obj_add_event_cb(b, [](lv_event_t* e) { g_ui->shareMe((bool)(intptr_t)lv_event_get_user_data(e)); }, LV_EVENT_CLICKED, (void*)(intptr_t)i);
    label(b, names[i], &F12B, i ? C_TXT : C_ACC_INK);
  }
}
void close_modal_ext() { close_modal(); }

// ---- settings ----

static lv_obj_t* settings_row(lv_obj_t* group, const char* icon, uint32_t icon_bg, const char* text, const char* value,
                              bool last, lv_event_cb_t cb, bool chevron = true) {
  lv_obj_t* r = row(group, 34, 9);
  lv_obj_set_style_pad_hor(r, 10, 0);
  if (!last) {
    lv_obj_set_style_border_side(r, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(r, 1, 0);
    lv_obj_set_style_border_color(r, lv_color_hex(C_BORDER), 0);
  }
  if (cb) { pressable(r, C_CARD2); lv_obj_add_event_cb(r, cb, LV_EVENT_CLICKED, nullptr); }
  lv_obj_t* ic = box(r, 20, 20, icon_bg, 6);
  lv_obj_center(label(ic, icon, &icons_14, C_BG));
  lv_obj_t* t = label(r, text, &F12, C_TXT);
  lv_obj_set_flex_grow(t, 1);
  if (value) {
    lv_obj_t* v = label(r, value, &F12, C_TXT2);
    lv_obj_set_style_text_font(v, &inter_12, 0);
  }
  if (chevron && cb) label(r, I_RIGHT, &icons_14, C_TXT3);
  return r;
}

static lv_obj_t* group_box(lv_obj_t* p) {
  lv_obj_t* g = col(p, lv_pct(100), LV_SIZE_CONTENT);
  lv_obj_set_style_bg_color(g, lv_color_hex(C_CARD), 0);
  lv_obj_set_style_bg_opa(g, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(g, 10, 0);
  lv_obj_set_style_clip_corner(g, true, 0);
  return g;
}


static void tz_modal() {
  close_modal();
  g_modal = box(lv_layer_top(), 240, 320, 0x000000, 0);
  lv_obj_set_style_bg_opa(g_modal, LV_OPA_70, 0);
  lv_obj_add_flag(g_modal, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_t* card = col(g_modal, 200, LV_SIZE_CONTENT, 10);
  lv_obj_center(card);
  lv_obj_set_style_bg_color(card, lv_color_hex(C_CARD), 0);
  lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(card, 12, 0);
  lv_obj_set_style_pad_all(card, 12, 0);
  label(card, "Time zone", &F16B, C_TXT);
  static char opts[27 * 8];
  opts[0] = 0;
  for (int h = -12; h <= 14; h++) {
    char o[12]; snprintf(o, sizeof(o), h == 0 ? "UTC" : "UTC%+d", h);
    strcat(opts, o); if (h < 14) strcat(opts, "\n");
  }
  lv_obj_t* rl = lv_roller_create(card);
  lv_roller_set_options(rl, opts, LV_ROLLER_MODE_NORMAL);
  lv_roller_set_visible_row_count(rl, 4);
  lv_obj_set_width(rl, lv_pct(100));
  lv_obj_set_style_bg_color(rl, lv_color_hex(C_BG), 0);
  lv_obj_set_style_border_width(rl, 0, 0);
  lv_obj_set_style_text_color(rl, lv_color_hex(C_TXT2), 0);
  lv_obj_set_style_text_font(rl, &F16B, 0);
  lv_obj_set_style_bg_color(rl, lv_color_hex(C_ACC_SOFT), LV_PART_SELECTED);
  lv_obj_set_style_text_color(rl, lv_color_hex(C_ACCENT), LV_PART_SELECTED);
  lv_roller_set_selected(rl, g_ui->prefs().tz_hours + 12, LV_ANIM_OFF);
  lv_obj_t* ok = row(card, 36, 0);
  lv_obj_set_style_bg_color(ok, lv_color_hex(C_ACCENT), 0);
  lv_obj_set_style_bg_opa(ok, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(ok, 10, 0);
  lv_obj_set_flex_align(ok, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  pressable(ok, 0x8AD8FF);
  label(ok, "Done", &F12B, C_ACC_INK);
  lv_obj_add_event_cb(ok, [](lv_event_t* e) {
    lv_obj_t* rl = (lv_obj_t*)lv_event_get_user_data(e);
    g_ui->prefs().tz_hours = (int8_t)lv_roller_get_selected(rl) - 12;
    g_ui->prefsChanged();
    close_modal();
    g_ui->show(CydScreen::Settings);
  }, LV_EVENT_CLICKED, rl);
}

static lv_obj_t* g_time_lbl = nullptr;
static void time_refresh_label() {
  if (!g_time_lbl) return;
  char b[40], hm[8];
  if (clock_valid()) {
    time_t t = (time_t)now_epoch() + (time_t)g_ui->prefs().tz_hours * 3600;
    struct tm tm; gmtime_r(&t, &tm);
    snprintf(b, sizeof(b), "%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
  } else { fmt_hm(0, hm, sizeof(hm)); snprintf(b, sizeof(b), "%s", hm); }
  lv_label_set_text(g_time_lbl, b);
}

static void time_adjust_cb(lv_event_t* e) {
  int32_t d = (int32_t)(intptr_t)lv_event_get_user_data(e);
  rtc_clock.setCurrentTime(now_epoch() + d);
  the_mesh.clock_trusted = true;
  time_refresh_label();
}

static void time_modal() {
  close_modal();
  g_modal = box(lv_layer_top(), 240, 320, 0x000000, 0);
  lv_obj_set_style_bg_opa(g_modal, LV_OPA_70, 0);
  lv_obj_add_flag(g_modal, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_t* card = col(g_modal, 216, LV_SIZE_CONTENT, 10);
  lv_obj_center(card);
  lv_obj_set_style_bg_color(card, lv_color_hex(C_CARD), 0);
  lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(card, 12, 0);
  lv_obj_set_style_pad_all(card, 12, 0);
  lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  label(card, "Adjust clock", &F16B, C_TXT);
  g_time_lbl = label(card, "", &inter_17b, C_ACCENT);
  time_refresh_label();
  lv_obj_t* r = row(card, 36, 6);
  lv_obj_set_flex_align(r, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  const char* lbl[] = { "\xE2\x88\x92" "10m", "\xE2\x88\x92" "1m", "+1m", "+10m" };
  const int32_t d[] = { -600, -60, 60, 600 };
  for (int i = 0; i < 4; i++) {
    lv_obj_t* b = box(r, 44, 34, C_CARD2, 8);
    pressable(b, C_KEY);
    lv_obj_center(label(b, lbl[i], &F12B, C_TXT));
    lv_obj_add_event_cb(b, time_adjust_cb, LV_EVENT_CLICKED, (void*)(intptr_t)d[i]);
  }
  int32_t off = 0; int n = 0;
  bool have = mesh_time_offset(&off, &n);
  lv_obj_t* mb = row(card, 36, 6);
  lv_obj_set_style_bg_color(mb, lv_color_hex(C_CARD2), 0);
  lv_obj_set_style_bg_opa(mb, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(mb, 10, 0);
  lv_obj_set_flex_align(mb, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  char mt[48];
  if (have) snprintf(mt, sizeof(mt), "Use mesh time (%+ld s, %d nodes)", (long)off, n);
  else snprintf(mt, sizeof(mt), "No recent nodes for mesh time");
  label(mb, mt, &F12, have ? C_TXT : C_TXT3);
  if (have) {
    pressable(mb, C_KEY);
    lv_obj_add_event_cb(mb, [](lv_event_t* e) {
      int32_t o = 0; int k = 0;
      if (mesh_time_offset(&o, &k)) { rtc_clock.setCurrentTime(now_epoch() + o); the_mesh.clock_trusted = true; }
      time_refresh_label();
      g_ui->toast("Clock set to mesh time");
    }, LV_EVENT_CLICKED, nullptr);
  }
  lv_obj_t* hint = label(card, "After a reboot the phone app or mesh can correct the clock either way. Once confirmed, the app only moves it forward.", &F10, C_TXT2);
  lv_obj_set_style_text_font(hint, &inter_10, 0);
  lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
  lv_obj_set_width(hint, lv_pct(100));
  lv_obj_t* ok = row(card, 36, 0);
  lv_obj_set_style_bg_color(ok, lv_color_hex(C_ACCENT), 0);
  lv_obj_set_style_bg_opa(ok, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(ok, 10, 0);
  lv_obj_set_flex_align(ok, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  pressable(ok, 0x8AD8FF);
  label(ok, "Done", &F12B, C_ACC_INK);
  lv_obj_add_event_cb(ok, [](lv_event_t* e) { g_time_lbl = nullptr; close_modal(); g_ui->show(CydScreen::Settings); }, LV_EVENT_CLICKED, nullptr);
}

void UITask::buildSettings() {
  close_modal();
  lv_obj_t* root = screen_root();
  title_bar(root, "Settings");
  lv_obj_t* body = col(root, 240, 1, 6);
  lv_obj_set_flex_grow(body, 1);
  lv_obj_set_style_pad_hor(body, 8, 0);
  lv_obj_set_style_pad_bottom(body, 6, 0);
  lv_obj_add_flag(body, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_scroll_dir(body, LV_DIR_VER);
  style_scrollbar(body);

  lv_obj_t* g1 = group_box(body);
  settings_row(g1, I_USER, C_ACCENT, "Node name", _node_prefs->node_name, false,
               [](lv_event_t* e) { g_ui->show(CydScreen::EditName); });
  char radio[40];
  snprintf(radio, sizeof(radio), "%.3f \xC2\xB7 SF%d", _node_prefs->freq, _node_prefs->sf);
  settings_row(g1, I_SIGNAL, C_GREEN, "Radio", radio, false, nullptr);
  char bt[24];
  if (!isBluetoothEnabled()) snprintf(bt, sizeof(bt), "Off");
  else if (hasConnection()) snprintf(bt, sizeof(bt), "Connected");
  else snprintf(bt, sizeof(bt), "PIN %06lu", (unsigned long)the_mesh.getBLEPin());
  settings_row(g1, I_BT, C_AMBER, "Bluetooth", bt, true, [](lv_event_t* e) { g_ui->toggleBluetooth(); }, false);

  // brightness
  lv_obj_t* g2 = group_box(body);
  lv_obj_t* br = row(g2, 36, 9);
  lv_obj_set_style_pad_hor(br, 10, 0);
  lv_obj_t* ic = box(br, 20, 20, 0xB392F0, 6);
  lv_obj_center(label(ic, I_SUN, &icons_14, C_BG));
  label(br, "Brightness", &F12, C_TXT);
  lv_obj_t* sl = lv_slider_create(br);
  lv_obj_set_flex_grow(sl, 1);
  lv_obj_set_height(sl, 6);
  lv_slider_set_range(sl, 10, 255);
  lv_slider_set_value(sl, _prefs.brightness, LV_ANIM_OFF);
  lv_obj_set_style_bg_color(sl, lv_color_hex(0x2D3640), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(sl, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_bg_color(sl, lv_color_hex(C_ACCENT), LV_PART_INDICATOR);
  lv_obj_set_style_bg_color(sl, lv_color_hex(C_TXT), LV_PART_KNOB);
  lv_obj_set_style_pad_all(sl, 6, LV_PART_KNOB);
  lv_obj_set_ext_click_area(sl, 14);
  lv_obj_add_event_cb(sl, [](lv_event_t* e) {
    lv_obj_t* s = lv_event_get_target(e);
    g_ui->prefs().brightness = lv_slider_get_value(s);
    display.gfx()->setBrightness(g_ui->prefs().brightness);
  }, LV_EVENT_VALUE_CHANGED, nullptr);
  lv_obj_add_event_cb(sl, [](lv_event_t* e) { g_ui->prefsChanged(); }, LV_EVENT_RELEASED, nullptr);

  lv_obj_t* g3 = group_box(body);
  settings_row(g3, I_LOCK, 0xB392F0, "Screen off", SCREEN_OFF_TXT[_prefs.screen_off_idx], false, [](lv_event_t* e) {
    g_ui->prefs().screen_off_idx = (g_ui->prefs().screen_off_idx + 1) % 5;
    g_ui->prefsChanged();
    g_ui->show(CydScreen::Settings);
  }, false);
  char tz[12]; snprintf(tz, sizeof(tz), _prefs.tz_hours == 0 ? "UTC" : "UTC%+d", _prefs.tz_hours);
  char clk[12]; fmt_hm(clock_valid() ? now_epoch() : 0, clk, sizeof(clk));
  settings_row(g3, I_CLOCK, C_GREEN, "Clock", clk, false, [](lv_event_t* e) { time_modal(); });
  settings_row(g3, I_CLOCK, C_ACCENT, "Time zone", tz, false, [](lv_event_t* e) { tz_modal(); });
  settings_row(g3, I_BELL, C_RED, "Message LED", _prefs.msg_led ? "On" : "Off", true, [](lv_event_t* e) {
    g_ui->prefs().msg_led = !g_ui->prefs().msg_led;
    g_ui->prefsChanged();
    g_ui->show(CydScreen::Settings);
  }, false);

  lv_obj_t* g4 = group_box(body);
  char about[48];
  snprintf(about, sizeof(about), "MeshSyd " MESHSYD_VERSION " \xC2\xB7 %u mV", getBattMilliVolts());
  settings_row(g4, I_INFO, C_TXT2, "About", about, true, nullptr);

  tab_bar(root, CydScreen::Settings, totalUnread());
}

// =====================================================================
// navigation + loop
// =====================================================================
void UITask::show(CydScreen s) {
  if (g_toast && s != _screen) { /* keep toast across screens */ }
  _screen = s;
  g_ta = nullptr; g_count = nullptr;
  g_noise_lbl = nullptr; g_rx_lbl = nullptr; g_rx_shown = 1;
  lv_obj_set_user_data(lv_scr_act(), nullptr);
  switch (s) {
    case CydScreen::Home:         buildHome(); break;
    case CydScreen::Chats:        buildChats(); break;
    case CydScreen::Conversation: if (_open_conv >= 0) _convs[_open_conv].unread = 0; buildConversation(); break;
    case CydScreen::Compose:      buildCompose(); break;
    case CydScreen::Contacts:     buildContacts(); break;
    case CydScreen::Settings:     buildSettings(); break;
    case CydScreen::EditName:     buildEditName(); break;
    case CydScreen::ContactDetail: buildContactDetail(); break;
    case CydScreen::Login:        buildLogin(); break;
    case CydScreen::Status:       buildStatus(); break;
    case CydScreen::Console:      buildConsole(); break;
    case CydScreen::CliInput:     buildCliInput(); break;
    case CydScreen::PathEdit:     buildPathEdit(); break;
    case CydScreen::PathInput:    buildPathInput(); break;
    case CydScreen::ChannelName:  buildChannelName(); break;
    case CydScreen::ChannelKey:   buildChannelKey(); break;
    case CydScreen::ChannelInfo:  buildChannelInfo(); break;
    case CydScreen::ContactName:  input_screen("New contact: name", "", 31, false, 8, CydScreen::Contacts, "How this contact will appear on your device."); break;
    case CydScreen::ContactKey:   input_screen("Public key (64 hex)", "", 80, false, 9, CydScreen::ContactName, "From their app: Settings \xE2\x80\xBA public key. Spaces are fine."); break;
    case CydScreen::ContactType:  buildContactType(); break;
    case CydScreen::SharePick:    buildSharePick(); break;
  }
  _dirty = false;
#ifdef MESH_DEBUG
  Serial.printf("MeshSyd: screen %d built, heap free %u, largest %u, min %u\n", (int)s, ESP.getFreeHeap(),
                heap_caps_get_largest_free_block(MALLOC_CAP_8BIT), ESP.getMinFreeHeap());
#endif
}

static void splash() {
  lv_obj_t* root = screen_root();
  lv_obj_set_flex_align(root, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_row(root, 8, 0);
  lv_obj_t* logo = box(root, 64, 64, C_ACC_SOFT, 18);
  lv_obj_center(label(logo, I_TOWER, &icons_18, C_ACCENT));
  label(root, "MeshSyd", &F16B, C_TXT);
  lv_obj_t* v = label(root, "MeshCore \xC2\xB7 " MESHSYD_VERSION, &F10, C_TXT3);
  lv_obj_set_style_text_font(v, &inter_10, 0);
  lv_refr_now(NULL);
}

void UITask::begin(DisplayDriver* disp, SensorManager* sensors, NodePrefs* node_prefs) {
  coreBegin(disp, sensors, node_prefs);
  buf1 = (lv_color_t*)heap_caps_malloc(240 * BUF_LINES * sizeof(lv_color_t), MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
  lv_init();
  lv_disp_draw_buf_init(&draw_buf, buf1, nullptr, 240 * BUF_LINES);
  lv_disp_drv_init(&disp_drv);
  disp_drv.hor_res = 240;
  disp_drv.ver_res = 320;
  disp_drv.flush_cb = flush_cb;
  disp_drv.draw_buf = &draw_buf;
  lv_disp_drv_register(&disp_drv);
  lv_indev_drv_init(&indev_drv);
  indev_drv.type = LV_INDEV_TYPE_POINTER;
  indev_drv.read_cb = touch_cb;
  indev_drv.scroll_limit = 6;   // start scrolling sooner on the resistive panel
  lv_indev_drv_register(&indev_drv);

  user_btn.begin();
  applyBrightness();
  splash();
  refreshChannels();
  _last_touch = millis();
  _next_tick = millis() + 1200;   // let the splash breathe
  _screen = CydScreen::Home;
  _dirty = true;
#ifdef MESH_DEBUG
  Serial.printf("MeshSyd: heap free %u, largest %u, min %u\n", ESP.getFreeHeap(), heap_caps_get_largest_free_block(MALLOC_CAP_8BIT), ESP.getMinFreeHeap());
#endif
}

// Screens with typed input or an open modal: a rebuild would throw away what's being edited.
bool UITask::isTypingScreen() const {
  return _screen == CydScreen::Compose || _screen == CydScreen::EditName || _screen == CydScreen::Login ||
         _screen == CydScreen::CliInput || _screen == CydScreen::PathInput ||
         _screen == CydScreen::ChannelName || _screen == CydScreen::ChannelKey ||
         _screen == CydScreen::ContactName || _screen == CydScreen::ContactKey || g_modal;
}

void UITask::loop() {
  if (!_screen_on && !_wake_pending) delay(1);   // dark: let the idle task halt the CPU between events
  lv_timer_handler();
  unsigned long now = millis();

  ledLoop(now);

  // BOOT button: click = screen on/off, hold = wake and go Home
  int ev = user_btn.check();
  if (ev == BUTTON_EVENT_CLICK) {
    if (_screen_on) screenOff();
    else wake();
  } else if (ev == BUTTON_EVENT_LONG_PRESS) {
    wake();
    show(CydScreen::Home);
  }

  // Screen just woke: bring the content up to date (clock, "ago" labels, new messages) and push it to
  // the panel before the backlight comes on, so the old frame from when it went dark is never shown.
  if (_wake_pending) {
    _wake_pending = false;
    if (!isTypingScreen()) show(_screen);
    else if (g_time_lbl) time_refresh_label();
    _last_minute = now_epoch() / 60;
    lv_refr_now(NULL);
    display.gfx()->setBrightness(_prefs.brightness);
  }

  if (now < _next_tick) return;
  _next_tick = now + 5;

  if (g_toast && now > _toast_until) { lv_obj_del(g_toast); g_toast = nullptr; }
  static unsigned long tl = 0;
  if (g_time_lbl && now - tl > 1000) { tl = now; time_refresh_label(); }
  static unsigned long rl = 0;
  if (_screen_on && now - rl > 1000) { rl = now; radio_refresh_labels(_node_prefs->bw); }
  coreTick(now);

  // While dark, poll the touch controller directly (not via LVGL) so any press wakes the screen.
  if (!_screen_on) {
    static unsigned long next_poll = 0;
    if (now >= next_poll) {
      next_poll = now + 50;
      uint16_t tx, ty;
      if (display.gfx()->getTouch(&tx, &ty) > 0) {
#ifdef MESH_DEBUG
        Serial.printf("MeshSyd: wake by touch %u,%u\n", tx, ty);
#endif
        wake();
        _swallow_touch = true;   // the waking press must not click whatever is under it
      }
    }
  }

  // screen timeout
  unsigned long off = screenOffMillis();
  if (_screen_on && off && now - _last_touch > off) {
    screenOff();
    if (_screen == CydScreen::Compose || _screen == CydScreen::EditName) { /* keep */ }
  }

#ifdef MESH_DEBUG
  static unsigned long hb = 0;
  if (now - hb > 30000) {
    hb = now;
    uint16_t tx, ty; uint8_t t = display.gfx()->getTouch(&tx, &ty);
    Serial.printf("MeshSyd: alive, screen %d %s, touch %u, reads %lu, heap %u (min %u)\n", (int)_screen, _screen_on ? "on" : "off",
                  t, (unsigned long)g_touch_reads, ESP.getFreeHeap(), ESP.getMinFreeHeap());
    g_touch_reads = 0;
  }
#endif

  // rebuild on data changes, but never under the user's finger or while typing
  static unsigned long last_build = 0;
  if (_dirty && _screen_on && !isTypingScreen() && now - _last_touch > 600 && now - last_build > 400) {
    last_build = now;
    show(_screen);
  }
}
