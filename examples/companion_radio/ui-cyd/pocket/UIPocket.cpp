// MeshSyd pocket view: Waveshare ESP32-C6-LCD-1.47 (ST7789 320x172 landscape) + rotary encoder.
// Turn = move focus, press = select, hold press = back. BOOT: click = screen on/off, hold = Home.
// Data and mesh logic live in ../MeshSydCore.cpp (shared with the CYD touch view).
#include "meshsyd_ui.h"
#include <SPIFFS.h>
#include <helpers/AdvertDataHelpers.h>
#include <helpers/TxtDataHelpers.h>
#include "driver/pulse_cnt.h"
#include "driver/gpio.h"

#define SCR_W 320
#define SCR_H 172
// The panel has rounded corners: text and icons stay this far from the left/right edges.
#ifndef POCKET_CORNER
  #define POCKET_CORNER 18
#endif
#define PAD_X   POCKET_CORNER
#define RAIL_W  40
#ifndef ENC_COUNTS_PER_STEP
  #define ENC_COUNTS_PER_STEP 4     // quadrature edges per detent (x4 decoding)
#endif
#ifndef ENC_LONG_MS
  #define ENC_LONG_MS 600
#endif
#ifndef POCKET_NEO_SWAP_RG
  #define POCKET_NEO_SWAP_RG 1      // the pixel is wired RGB; rgbLedWrite() sends GRB
#endif

static lv_obj_t* g_toast = nullptr;
static lv_obj_t* g_ta = nullptr;       // text being entered
static lv_obj_t* g_count = nullptr;    // compose char counter
static lv_obj_t* g_modal = nullptr;
static lv_group_t* g_grp = nullptr;
static bool g_typing = false;          // Compose: character wheel instead of quick replies
static int  g_focus_keep = -1;         // focus index to restore after a rebuild of the same screen
static void close_modal() { if (g_modal) { lv_obj_del(g_modal); g_modal = nullptr; } }
// Called by the core after a dialog action (e.g. share advert): close it and give the screen its focus back.
void close_modal_ext() { if (g_modal) { close_modal(); if (g_ui) g_ui->show(g_ui->screen()); } }
static void share_me_modal();
static void input_screen(const char* title, const char* initial, int max_len, int mode, const char* hint);

// =====================================================================
// display + encoder glue
// =====================================================================
#define BUF_LINES 20
static lv_disp_draw_buf_t draw_buf;
static lv_color_t* buf1 = nullptr;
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

// Rotary encoder on the PCNT peripheral (x4 quadrature), so no edges are lost while the UI is busy.
static pcnt_unit_handle_t g_pcnt = nullptr;
static int g_enc_last = 0;

static void encoder_init() {
  pcnt_unit_config_t ucfg = {};
  ucfg.low_limit = -30000;
  ucfg.high_limit = 30000;
  if (pcnt_new_unit(&ucfg, &g_pcnt) != ESP_OK) { g_pcnt = nullptr; Serial.println("MeshSyd: PCNT init failed"); return; }
  pcnt_glitch_filter_config_t f = {};
  f.max_glitch_ns = 1000;
  pcnt_unit_set_glitch_filter(g_pcnt, &f);
  pcnt_chan_config_t ca = {}; ca.edge_gpio_num = PIN_ENC_A; ca.level_gpio_num = PIN_ENC_B;
  pcnt_chan_config_t cb = {}; cb.edge_gpio_num = PIN_ENC_B; cb.level_gpio_num = PIN_ENC_A;
  pcnt_channel_handle_t cha, chb;
  pcnt_new_channel(g_pcnt, &ca, &cha);
  pcnt_new_channel(g_pcnt, &cb, &chb);
  pcnt_channel_set_edge_action(cha, PCNT_CHANNEL_EDGE_ACTION_DECREASE, PCNT_CHANNEL_EDGE_ACTION_INCREASE);
  pcnt_channel_set_level_action(cha, PCNT_CHANNEL_LEVEL_ACTION_KEEP, PCNT_CHANNEL_LEVEL_ACTION_INVERSE);
  pcnt_channel_set_edge_action(chb, PCNT_CHANNEL_EDGE_ACTION_INCREASE, PCNT_CHANNEL_EDGE_ACTION_DECREASE);
  pcnt_channel_set_level_action(chb, PCNT_CHANNEL_LEVEL_ACTION_KEEP, PCNT_CHANNEL_LEVEL_ACTION_INVERSE);
  gpio_pullup_en((gpio_num_t)PIN_ENC_A);
  gpio_pullup_en((gpio_num_t)PIN_ENC_B);
  pcnt_unit_enable(g_pcnt);
  pcnt_unit_clear_count(g_pcnt);
  pcnt_unit_start(g_pcnt);
  pinMode(PIN_ENC_BTN, INPUT_PULLUP);
}

// whole detents turned since the last call (+ = clockwise, flip with ENC_REVERSE)
static int encoder_steps() {
  if (!g_pcnt) return 0;
  int c = 0;
  pcnt_unit_get_count(g_pcnt, &c);
  int d = c - g_enc_last;
  int steps = d / ENC_COUNTS_PER_STEP;
  g_enc_last += steps * ENC_COUNTS_PER_STEP;
  if (c > 20000 || c < -20000) { pcnt_unit_clear_count(g_pcnt); g_enc_last -= c; }
#ifdef ENC_REVERSE
  steps = -steps;
#endif
  return steps;
}

static bool encoder_btn() {
  static bool st = false; static unsigned long t = 0;
  bool raw = digitalRead(PIN_ENC_BTN) == LOW;
  if (raw != st && millis() - t > 25) { st = raw; t = millis(); }
  return st;
}

static bool wheel_active();
static void wheel_turn(int steps);
static void wheel_press();

// Press is reported to LVGL on release, so a hold can mean "back" without also clicking.
static void enc_read_cb(lv_indev_drv_t* drv, lv_indev_data_t* data) {
  static bool down = false, long_fired = false;
  static unsigned long t0 = 0;
  static uint8_t pending = 0;   // 2 = report press now, 1 = report release next
  int steps = encoder_steps();
  bool btn = encoder_btn();
  unsigned long now = millis();
#ifdef ENC_DEBUG   // per-step encoder log
  { static bool pb = false;
    if (steps) Serial.printf("MeshSyd: encoder %+d\n", steps);
    if (btn != pb) { pb = btn; Serial.printf("MeshSyd: knob %s\n", btn ? "down" : "up"); } }
#endif
  data->enc_diff = 0;
  data->state = LV_INDEV_STATE_REL;
  if (!g_ui) return;

  if (steps || btn) {
    g_ui->onTouchActivity();                    // wakes the screen if dark (and arms the swallow)
    if (g_ui->consumeWakeTouch()) {             // the input that woke the screen does nothing else
      if (!btn) g_ui->endWakeTouch();
      down = btn; long_fired = true; pending = 0;
      return;
    }
  } else if (g_ui->consumeWakeTouch()) {
    g_ui->endWakeTouch();
    down = false; return;
  }

  if (steps) {
    if (abs(steps) >= 2) steps *= 2;            // fast spin: go further
    if (wheel_active() && !g_modal) wheel_turn(steps);
    else data->enc_diff = steps;
  }

  if (btn && !down) { down = true; t0 = now; long_fired = false; }
  if (btn && down && !long_fired && now - t0 > ENC_LONG_MS) { long_fired = true; g_ui->goBack(); }
  if (!btn && down) {
    down = false;
    if (!long_fired) {
      if (wheel_active() && !g_modal) wheel_press();
      else pending = 2;
    }
  }
  if (pending == 2) { data->state = LV_INDEV_STATE_PR; pending = 1; }
  else if (pending == 1) { pending = 0; }
}

// =====================================================================
// focus + chrome
// =====================================================================
static lv_style_t st_focus, st_ring, st_ring_w;
enum FocusLook : uint8_t { F_TINT, F_RING, F_RING_W };

static void styles_init() {
  lv_style_init(&st_focus);
  lv_style_set_bg_color(&st_focus, lv_color_hex(C_ACC_SOFT));
  lv_style_set_bg_opa(&st_focus, LV_OPA_COVER);
  lv_style_set_border_color(&st_focus, lv_color_hex(C_ACCENT));
  lv_style_set_border_width(&st_focus, 2);
  lv_style_set_border_side(&st_focus, LV_BORDER_SIDE_FULL);
  lv_style_set_border_opa(&st_focus, LV_OPA_COVER);
  lv_style_set_radius(&st_focus, 8);
  lv_style_init(&st_ring);
  lv_style_set_border_color(&st_ring, lv_color_hex(C_ACCENT));
  lv_style_set_border_width(&st_ring, 2);
  lv_style_set_border_side(&st_ring, LV_BORDER_SIDE_FULL);
  lv_style_set_border_opa(&st_ring, LV_OPA_COVER);
  lv_style_init(&st_ring_w);
  lv_style_set_border_color(&st_ring_w, lv_color_hex(C_TXT));
  lv_style_set_border_width(&st_ring_w, 2);
  lv_style_set_border_side(&st_ring_w, LV_BORDER_SIDE_FULL);
  lv_style_set_border_opa(&st_ring_w, LV_OPA_COVER);
}

static lv_obj_t* focusable(lv_obj_t* o, lv_event_cb_t cb = nullptr, void* ud = nullptr, FocusLook look = F_TINT) {
  lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_flag(o, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
  lv_obj_add_style(o, look == F_TINT ? &st_focus : look == F_RING ? &st_ring : &st_ring_w, LV_STATE_FOCUSED);
  if (cb) lv_obj_add_event_cb(o, cb, LV_EVENT_CLICKED, ud);
  lv_group_add_obj(g_grp, o);
  return o;
}

static int focus_index() {
  lv_obj_t* f = lv_group_get_focused(g_grp);
  if (!f) return -1;
  int i = 0;
  for (lv_obj_t** p = (lv_obj_t**)_lv_ll_get_head(&g_grp->obj_ll); p; p = (lv_obj_t**)_lv_ll_get_next(&g_grp->obj_ll, p), i++)
    if (*p == f) return i;
  return -1;
}

static void focus_nth(int n) {
  int i = 0;
  lv_obj_t* last = nullptr;
  for (lv_obj_t** p = (lv_obj_t**)_lv_ll_get_head(&g_grp->obj_ll); p; p = (lv_obj_t**)_lv_ll_get_next(&g_grp->obj_ll, p), i++) {
    last = *p;
    if (i == n) { lv_group_focus_obj(*p); return; }
  }
  if (last) lv_group_focus_obj(last);
}

static void nav_cb(lv_event_t* e) { g_ui->show((CydScreen)(intptr_t)lv_event_get_user_data(e)); }

static void scroll_list(lv_obj_t* o) {
  lv_obj_add_flag(o, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_scroll_dir(o, LV_DIR_VER);
  lv_obj_set_scrollbar_mode(o, LV_SCROLLBAR_MODE_OFF);
}

// Left icon rail for the four top-level screens. Icons sit in the middle band, clear of the corners.
static void rail(lv_obj_t* parent, CydScreen active, int unread) {
  lv_obj_t* r = col(parent, RAIL_W, SCR_H, 6);
  lv_obj_set_style_bg_color(r, lv_color_hex(C_CARD), 0);
  lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
  lv_obj_set_style_border_side(r, LV_BORDER_SIDE_RIGHT, 0);
  lv_obj_set_style_border_width(r, 1, 0);
  lv_obj_set_style_border_color(r, lv_color_hex(C_BORDER), 0);
  lv_obj_set_flex_align(r, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  struct T { CydScreen s; const char* icon; } tabs[] = {
    { CydScreen::Home, I_HOME }, { CydScreen::Chats, I_CHAT }, { CydScreen::Contacts, I_USERS }, { CydScreen::Settings, I_SLIDERS } };
  for (auto& t : tabs) {
    bool on = t.s == active;
    lv_obj_t* b = box(r, 32, 30, on ? C_ACC_SOFT : 0, 8, on);
    focusable(b, nav_cb, (void*)(intptr_t)t.s);
    lv_obj_center(label(b, t.icon, &icons_18, on ? C_ACCENT : C_TXT2));
    if (t.s == CydScreen::Chats && unread > 0) {
      lv_obj_t* bd = badge(b, unread);
      lv_obj_align(bd, LV_ALIGN_TOP_RIGHT, 4, -3);
    }
  }
}

// Clears the screen. With a rail: returns the content column right of it; without: a full-width column.
// Either way the content keeps PAD_X from the right edge (and the left edge when there's no rail).
static lv_obj_t* screen_root(bool with_rail = false, CydScreen active = CydScreen::Home, int unread = 0) {
  lv_obj_t* scr = lv_scr_act();
  lv_group_remove_all_objs(g_grp);
  lv_group_set_editing(g_grp, false);
  lv_obj_clean(scr);
  lv_obj_set_style_bg_color(scr, lv_color_hex(C_BG), 0);
  lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
  if (!with_rail) {
    lv_obj_t* root = col(scr, SCR_W, SCR_H);
    lv_obj_set_style_pad_hor(root, PAD_X, 0);
    return root;
  }
  lv_obj_t* base = row(scr, SCR_H, 0);
  lv_obj_set_width(base, SCR_W);
  lv_obj_set_flex_align(base, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
  rail(base, active, unread);
  lv_obj_t* content = col(base, SCR_W - RAIL_W, SCR_H);
  lv_obj_set_style_pad_left(content, 6, 0);
  lv_obj_set_style_pad_right(content, PAD_X, 0);
  return content;
}

// Title row: optional back chevron (a hint only: hold the knob to go back), title, then the caller's extras.
static lv_obj_t* header(lv_obj_t* root, const char* title, bool back) {
  lv_obj_t* r = row(root, 26, 5);
  lv_obj_set_style_pad_top(r, 2, 0);
  if (back) label(r, I_LEFT, &icons_14, C_TXT3);
  lv_obj_t* t = label(r, title, &F16B, C_TXT);
  lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
  lv_obj_set_style_max_width(t, 200, 0);
  spacer(r);
  return r;
}

static lv_obj_t* icon_btn(lv_obj_t* p, const char* icon, lv_coord_t w, lv_coord_t h, lv_event_cb_t cb, void* ud) {
  lv_obj_t* b = box(p, w, h, C_CARD2, 7);
  focusable(b, cb, ud);
  lv_obj_center(label(b, icon, &icons_14, C_ACCENT));
  return b;
}

// Text button. Accent buttons get a white focus ring, the others a tinted fill.
static lv_obj_t* btn(lv_obj_t* p, const char* text, lv_coord_t w, lv_coord_t h, uint32_t bg, uint32_t fg,
                     lv_event_cb_t cb, void* ud = nullptr, const lv_font_t* font = nullptr) {
  lv_obj_t* b = box(p, w, h, bg, 8);
  focusable(b, cb, ud, bg == C_ACCENT ? F_RING_W : F_TINT);
  lv_obj_t* l = label(b, text, font ? font : &F12B, fg);
  lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
  lv_obj_set_style_max_width(l, w - 8, 0);
  lv_obj_center(l);
  return b;
}

static lv_obj_t* small(lv_obj_t* p, const char* txt, uint32_t color) {
  lv_obj_t* l = label(p, txt, &F10, color);
  lv_obj_set_style_text_font(l, &inter_10, 0);
  return l;
}

void UITask::toast(const char* text) {
  if (g_toast) { lv_obj_del(g_toast); g_toast = nullptr; }
  g_toast = box(lv_layer_top(), LV_SIZE_CONTENT, 26, C_KEY, 13);
  lv_obj_set_style_pad_hor(g_toast, 12, 0);
  lv_obj_set_style_max_width(g_toast, SCR_W - 2 * PAD_X - 20, 0);
  lv_obj_t* l = label(g_toast, text, &F12B, C_TXT);
  lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
  lv_obj_set_style_max_width(l, SCR_W - 2 * PAD_X - 44, 0);
  lv_obj_center(l);
  lv_obj_align(g_toast, LV_ALIGN_BOTTOM_MID, 0, -10);
  _toast_until = millis() + 1800;
}

// ---- message LED: one NeoPixel on GPIO8 ----
void UITask::ledSet(uint8_t color) {
#ifdef PIN_NEOPIXEL
  uint8_t r = (color & LED_RED) ? 48 : 0;
  uint8_t g = (color == LED_AMBER) ? 14 : (color & LED_GREEN) ? 36 : 0;
  #if POCKET_NEO_SWAP_RG
    neopixelWrite(PIN_NEOPIXEL, g, r, 0);
  #else
    neopixelWrite(PIN_NEOPIXEL, r, g, 0);
  #endif
#endif
}

// =====================================================================
// character wheel (text entry with the knob)
// =====================================================================
enum WSet : uint8_t { WS_LOWER, WS_UPPER, WS_NUM, WS_SYM, WS_HEX };
static const char* WSET_CHARS[] = {
  "abcdefghijklmnopqrstuvwxyz", "ABCDEFGHIJKLMNOPQRSTUVWXYZ", "0123456789.,?!-:/@",
  "#.,?!'\"-:;/@&()+=*%_~<>$[]", "0123456789abcdef" };
static const char* WSET_NAME[] = { "abc", "ABC", "123", "#+=" };
#define W_CELLS 9
static bool g_wheel = false;
static uint8_t g_wset = WS_LOWER;
static int g_wsel = 0;
static lv_obj_t* g_wcell[W_CELLS];
static lv_obj_t* g_wlbl[W_CELLS];

static bool wheel_active() { return g_wheel && g_ta; }

// items: the set's characters, space, set switches, OK, delete (OK and delete are 1-2 clicks back from the start)
static int wheel_count() {
  int n = strlen(WSET_CHARS[g_wset]) + 1 + 2;
  if (g_wset != WS_HEX) n += 3;
  return n;
}

// returns item text; *tok: 0 char, 1 space, 2 set switch (*arg = set), 3 OK, 4 delete
static const char* wheel_item(int i, int* tok, int* arg) {
  static char ch[2];
  const char* cs = WSET_CHARS[g_wset];
  int nc = strlen(cs);
  *tok = 0; *arg = 0;
  if (i < nc) { ch[0] = cs[i]; ch[1] = 0; return ch; }
  i -= nc;
  if (i == 0) { *tok = 1; return "spc"; }
  i--;
  if (g_wset != WS_HEX) {
    if (i < 3) {
      static const uint8_t order[4][3] = { { WS_UPPER, WS_NUM, WS_SYM }, { WS_LOWER, WS_NUM, WS_SYM },
                                           { WS_LOWER, WS_UPPER, WS_SYM }, { WS_LOWER, WS_UPPER, WS_NUM } };
      *tok = 2; *arg = order[g_wset][i];
      return WSET_NAME[*arg];
    }
    i -= 3;
  }
  if (i == 0) { *tok = 3; return I_CHECK; }
  *tok = 4; return I_BKSP;
}

static void wheel_draw() {
  int n = wheel_count();
  for (int k = 0; k < W_CELLS; k++) {
    int off = k - W_CELLS / 2;
    int idx = ((g_wsel + off) % n + n) % n;
    int tok, arg;
    const char* t = wheel_item(idx, &tok, &arg);
    bool center = off == 0;
    lv_label_set_text(g_wlbl[k], t);
    lv_obj_set_style_text_font(g_wlbl[k], tok == 0 ? &F16B : tok == 3 || tok == 4 ? &F14 : &F10, 0);
    uint32_t fg = center ? C_ACC_INK : abs(off) >= 3 ? C_TXT3 : C_TXT2;
    if (!center && (tok == 3)) fg = C_GREEN;
    if (!center && (tok == 4)) fg = C_RED;
    lv_obj_set_style_text_color(g_wlbl[k], lv_color_hex(fg), 0);
    lv_obj_set_style_bg_color(g_wcell[k], lv_color_hex(center ? C_ACCENT : C_CARD), 0);
  }
}

static void wheel_turn(int steps) {
  int n = wheel_count();
  g_wsel = ((g_wsel + steps) % n + n) % n;
  wheel_draw();
}

static void update_count() {
  if (!g_count || !g_ta) return;
  char b[16]; snprintf(b, sizeof(b), "%d / 140", (int)strlen(lv_textarea_get_text(g_ta)));
  lv_label_set_text(g_count, b);
}

static void submit_text();

static void wheel_press() {
  int tok, arg;
  const char* t = wheel_item(g_wsel, &tok, &arg);
  switch (tok) {
    case 0:
      lv_textarea_add_text(g_ta, t);
      if (g_wset == WS_UPPER) { g_wset = WS_LOWER; wheel_draw(); }   // one capital, like shift
      break;
    case 1: lv_textarea_add_char(g_ta, ' '); break;
    case 2: g_wset = arg; g_wsel = 0; wheel_draw(); break;
    case 3: submit_text(); return;
    case 4: lv_textarea_del_char(g_ta); break;
  }
  update_count();
}

static void make_wheel(lv_obj_t* root, bool hex) {
  lv_obj_t* strip = row(root, 36, 3);
  lv_obj_set_flex_align(strip, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_bottom(strip, 4, 0);
  for (int k = 0; k < W_CELLS; k++) {
    g_wcell[k] = box(strip, 28, 32, C_CARD, 7);
    g_wlbl[k] = label(g_wcell[k], "", &F16B, C_TXT2);
    lv_obj_center(g_wlbl[k]);
  }
  g_wheel = true;
  g_wset = hex ? WS_HEX : WS_LOWER;
  g_wsel = 0;
  wheel_draw();
}

// screen user_data = input mode: 1 message, 2 node name, 3 admin password, 4 console command,
// 5 route IDs, 6 channel name, 7 channel key, 8 contact name, 9 contact key
static void submit_text() {
  if (!g_ta) return;
  static char buf[CYD_MSG_LEN];
  strncpy(buf, lv_textarea_get_text(g_ta), sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = 0;
  int mode = (int)(intptr_t)lv_obj_get_user_data(lv_scr_act());
  int n = strlen(buf);
  while (n && buf[n - 1] == ' ') buf[--n] = 0;
  if (!n && mode != 3 && mode != 5 && mode != 7) return;   // empty password (guest), route (direct), key (new) are fine
  g_ta = nullptr; g_count = nullptr; g_wheel = false;
  switch (mode) {
    case 1: g_typing = false; g_ui->sendCompose(buf); break;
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

static lv_obj_t* make_textarea(lv_obj_t* p, lv_coord_t h, const char* initial, int max_len, bool one_line) {
  lv_obj_t* ta = lv_textarea_create(p);
  lv_obj_set_size(ta, lv_pct(100), h);
  lv_obj_set_style_bg_color(ta, lv_color_hex(C_CARD), 0);
  lv_obj_set_style_border_color(ta, lv_color_hex(C_ACCENT), 0);
  lv_obj_set_style_border_width(ta, 1, 0);
  lv_obj_set_style_radius(ta, 8, 0);
  lv_obj_set_style_pad_all(ta, 6, 0);
  lv_obj_set_style_text_color(ta, lv_color_hex(C_TXT), 0);
  lv_obj_set_style_text_font(ta, &F14, 0);
  lv_obj_set_style_bg_color(ta, lv_color_hex(C_ACCENT), LV_PART_CURSOR);
  lv_obj_set_style_border_color(ta, lv_color_hex(C_ACCENT), LV_PART_CURSOR);
  lv_obj_set_scrollbar_mode(ta, LV_SCROLLBAR_MODE_OFF);
  lv_textarea_set_max_length(ta, max_len);
  if (one_line) lv_textarea_set_one_line(ta, true);
  lv_textarea_set_text(ta, initial);
  lv_obj_add_state(ta, LV_STATE_FOCUSED);   // keeps the cursor visible (not in the focus group)
  return ta;
}

// Text entry screen: title, field, hint, wheel. Hold the knob to cancel.
static void input_screen(const char* title, const char* initial, int max_len, int mode, const char* hint) {
  lv_obj_t* root = screen_root();
  lv_obj_set_user_data(lv_scr_act(), (void*)(intptr_t)mode);
  lv_obj_t* hd = header(root, title, true);
  if (mode == 1) {
    g_count = small(hd, "0 / 140", C_TXT3);
  } else g_count = nullptr;
  lv_obj_t* body = col(root, lv_pct(100), 1, 4);
  lv_obj_set_flex_grow(body, 1);
  g_ta = make_textarea(body, mode == 1 ? 62 : 32, initial, max_len, mode != 1);
  lv_obj_t* h = small(body, hint && hint[0] ? hint : "Turn to pick \xC2\xB7 press to add \xC2\xB7 hold to cancel", C_TXT2);
  lv_label_set_long_mode(h, LV_LABEL_LONG_WRAP);
  lv_obj_set_width(h, lv_pct(100));
  make_wheel(root, mode == 5 || mode == 7 || mode == 9);
  update_count();
}

// =====================================================================
// screens
// =====================================================================
// Live radio values on Home (updated in loop() without rebuilding, so focus isn't disturbed).
static lv_obj_t* g_noise_lbl = nullptr;
static lv_obj_t* g_rx_lbl = nullptr;
static int g_noise_shown = 1, g_rx_shown = 1;
static void radio_refresh_labels(float bw) {
  if (g_noise_lbl) {
    int nf = noise_floor_dbm();
    if (nf != g_noise_shown) {
      g_noise_shown = nf;
      char b[16]; fmt_dbm(b, sizeof(b), nf, true);
      lv_label_set_text(g_noise_lbl, b);
      lv_obj_set_style_text_color(g_noise_lbl, lv_color_hex(noise_color(nf, bw)), 0);
    }
  }
  if (g_rx_lbl) {
    float r = radio_driver.getLastRSSI();
    int v = r < -0.5f ? (int)(r - 0.5f) : 0;
    if (v != g_rx_shown) {
      g_rx_shown = v;
      char b[16]; fmt_dbm(b, sizeof(b), v, true);
      lv_label_set_text(g_rx_lbl, b);
    }
  }
}

void UITask::buildHome() {
  int unread = totalUnread();
  lv_obj_t* root = screen_root(true, CydScreen::Home, unread);

  // status line
  lv_obj_t* sb = row(root, 20, 5);
  lv_obj_set_style_pad_top(sb, 3, 0);
  lv_obj_t* nm = label(sb, _node_prefs->node_name, &F12B, C_TXT);
  lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
  lv_obj_set_style_max_width(nm, 150, 0);
  spacer(sb);
  bool conn = hasConnection();
  if (isBluetoothEnabled()) label(sb, I_BT, &icons_14, conn ? C_ACCENT : C_TXT3);
  uint16_t mv = getBattMilliVolts();
  int pct = batt_percent(mv);
  char b[16]; snprintf(b, sizeof(b), "%d%%", pct);
  small(sb, b, C_TXT2);
  label(sb, I_BATT[pct > 87 ? 4 : pct > 62 ? 3 : pct > 37 ? 2 : pct > 12 ? 1 : 0], &icons_14, pct > 20 ? C_GREEN : C_RED);

  lv_obj_t* main = row(root, 1, 8);
  lv_obj_set_flex_grow(main, 1);
  lv_obj_set_flex_align(main, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

  // left: watch face
  lv_obj_t* left = col(main, 132, LV_SIZE_CONTENT, 1);
  char hm[8]; fmt_hm(clock_valid() ? now_epoch() : 0, hm, sizeof(hm));
  lv_obj_t* clk = label(left, hm, &inter_46b, the_mesh.clock_trusted ? C_TXT : C_TXT3);
  lv_obj_set_style_text_letter_space(clk, -2, 0);   // "08:08" is ~139 px at 46 px; keep it inside the column
  char date[40];
  if (clock_valid()) {
    static const char* WD[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    static const char* MO[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    struct tm tm; local_tm(now_epoch(), &tm);
    snprintf(date, sizeof(date), "%s, %d %s", WD[tm.tm_wday], tm.tm_mday, MO[tm.tm_mon]);
  } else snprintf(date, sizeof(date), "Clock not set");
  label(left, date, &F12, C_TXT2);
  if (clock_valid() && !the_mesh.clock_trusted) small(left, "time not confirmed", C_AMBER_TXT);
  if (isBluetoothEnabled() && !conn) {
    char pin[32]; snprintf(pin, sizeof(pin), I_BT " PIN %06lu", (unsigned long)the_mesh.getBLEPin());
    lv_obj_t* pl = label(left, pin, &F12, C_ACCENT);
    lv_obj_set_style_pad_top(pl, 3, 0);
  }

  // right: unread, stats, advert
  lv_obj_t* right = col(main, 1, LV_SIZE_CONTENT, 5);
  lv_obj_set_flex_grow(right, 1);
  lv_obj_t* card = row(right, 32, 6);
  lv_obj_set_style_radius(card, 8, 0);
  lv_obj_set_style_pad_hor(card, 8, 0);
  lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
  if (unread > 0) {
    lv_obj_set_style_bg_color(card, lv_color_hex(C_AMBER_BG), 0);
    focusable(card, nav_cb, (void*)(intptr_t)CydScreen::Chats);
    lv_group_focus_obj(card);   // unread first; otherwise focus stays on the Home rail icon
    lv_obj_t* n = box(card, 20, 20, C_AMBER, 10);
    char nb[8]; snprintf(nb, sizeof(nb), "%d", unread > 99 ? 99 : unread);
    lv_obj_center(label(n, nb, &F12B, C_AMBER_INK));
    char who[48] = "";
    for (int i = 0; i < CYD_MAX_CONVS; i++) {
      if (_convs[i].used && _convs[i].unread) {
        if (who[0]) strncat(who, ", ", sizeof(who) - strlen(who) - 1);
        strncat(who, _convs[i].name, sizeof(who) - strlen(who) - 1);
      }
    }
    lv_obj_t* wl = label(card, who, &F12B, C_AMBER_TXT);
    lv_label_set_long_mode(wl, LV_LABEL_LONG_DOT);
    lv_obj_set_flex_grow(wl, 1);
  } else {
    lv_obj_set_style_bg_color(card, lv_color_hex(C_CARD), 0);
    small(card, "No new messages", C_TXT3);
  }

  int nheard = 0;
  if (clock_valid()) {
    uint32_t since = now_epoch() - 86400UL;
    for (int i = MAX_ANON_CONTACTS; i < the_mesh.getTotalContactSlots(); i++) {
      ContactInfo ci;
      if (the_mesh.getContactByIdx(i, ci) && ci.name[0] && ci.lastmod >= since) nheard++;
    }
  }
  // stats: one compact card (the right column is ~116 px wide)
  lv_obj_t* stats = col(right, lv_pct(100), LV_SIZE_CONTENT, 2);
  lv_obj_set_style_bg_color(stats, lv_color_hex(C_CARD), 0);
  lv_obj_set_style_bg_opa(stats, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(stats, 8, 0);
  lv_obj_set_style_pad_hor(stats, 7, 0);
  lv_obj_set_style_pad_ver(stats, 5, 0);
  char heard[16], rx[16], nfs[16];
  if (clock_valid()) snprintf(heard, sizeof(heard), "%d", nheard); else snprintf(heard, sizeof(heard), "--");
  float rssi = radio_driver.getLastRSSI();
  fmt_dbm(rx, sizeof(rx), rssi < -0.5f ? (int)(rssi - 0.5f) : 0, true);
  int nf = noise_floor_dbm();
  fmt_dbm(nfs, sizeof(nfs), nf, true);
  const char* sk[3] = { "Heard 24h", "Last RX", "Noise" };
  const char* sv[3] = { heard, rx, nfs };
  for (int i = 0; i < 3; i++) {
    lv_obj_t* r = row(stats, 15, 4);   // 3 rows: keeps the right column within 172 px
    small(r, sk[i], C_TXT2);
    spacer(r);
    lv_obj_t* vl = label(r, sv[i], &F12B, i == 2 ? noise_color(nf, _node_prefs->bw) : C_TXT);
    if (i == 1) g_rx_lbl = vl;
    if (i == 2) { g_noise_lbl = vl; g_noise_shown = nf; }
  }

  lv_obj_t* adv = row(right, 28, 6);
  lv_obj_set_style_bg_color(adv, lv_color_hex(C_ACCENT), 0);
  lv_obj_set_style_bg_opa(adv, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(adv, 8, 0);
  lv_obj_set_flex_align(adv, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  focusable(adv, [](lv_event_t* e) { g_ui->sendAdvert(); }, nullptr, F_RING_W);
  label(adv, I_TOWER, &icons_14, C_ACC_INK);
  label(adv, "Send advert", &F12B, C_ACC_INK);

  // radio parameters
  char bw[12];
  float bwv = _node_prefs->bw;
  if (bwv == (int)bwv) snprintf(bw, sizeof(bw), "%d", (int)bwv); else snprintf(bw, sizeof(bw), "%.1f", bwv);
  char rp[64];
  snprintf(rp, sizeof(rp), "%.3f MHz \xC2\xB7 BW%s \xC2\xB7 SF%u \xC2\xB7 CR%u \xC2\xB7 %ddBm",
           _node_prefs->freq, bw, _node_prefs->sf, _node_prefs->cr, _node_prefs->tx_power_dbm);
  lv_obj_t* rl = small(root, rp, C_TXT3);
  lv_obj_set_style_pad_bottom(rl, 4, 0);
}

static void conv_click_cb(lv_event_t* e) { g_ui->openConversation((int)(intptr_t)lv_event_get_user_data(e)); }

void UITask::buildChats() {
  refreshChannels();
  lv_obj_t* root = screen_root(true, CydScreen::Chats, totalUnread());
  lv_obj_t* hd = header(root, "Chats", false);
  char hm[8]; fmt_hm(clock_valid() ? now_epoch() : 0, hm, sizeof(hm));
  small(hd, hm, C_TXT2);
  lv_obj_t* plus = icon_btn(hd, I_PLUS, 28, 22, nav_cb, (void*)(intptr_t)CydScreen::ChannelName);

  lv_obj_t* list = col(root, lv_pct(100), 1, 2);
  lv_obj_set_flex_grow(list, 1);
  lv_obj_set_style_pad_bottom(list, 4, 0);
  scroll_list(list);

  int order[CYD_MAX_CONVS], n = 0;
  for (int i = 0; i < CYD_MAX_CONVS; i++) if (_convs[i].used) order[n++] = i;
  for (int i = 1; i < n; i++) {
    int v = order[i], j = i - 1;
    while (j >= 0 && _convs[order[j]].last_ts < _convs[v].last_ts) { order[j + 1] = order[j]; j--; }
    order[j + 1] = v;
  }
  if (n == 0) {
    lv_obj_t* e = label(list, "No chats yet. Add a channel with +,\nor open a contact.", &F12, C_TXT3);
    lv_obj_set_style_pad_top(e, 16, 0);
  }
  lv_obj_t* first = nullptr;
  for (int i = 0; i < n; i++) {
    const CydConv& c = _convs[order[i]];
    lv_obj_t* r = row(list, 34, 7);
    if (!first) first = r;
    lv_obj_set_style_pad_hor(r, 5, 0);
    lv_obj_set_style_radius(r, 8, 0);
    if (c.unread) { lv_obj_set_style_bg_color(r, lv_color_hex(C_CARD), 0); lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0); }
    focusable(r, conv_click_cb, (void*)(intptr_t)order[i]);
    avatar(r, 24, c.name, false, c.is_channel);
    lv_obj_t* tc = col(r, 1, LV_SIZE_CONTENT, 0);
    lv_obj_set_flex_grow(tc, 1);
    lv_obj_t* nm = label(tc, c.name, &F12B, C_TXT);
    lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
    lv_obj_set_width(nm, lv_pct(100));
    lv_obj_t* last = small(tc, c.last[0] ? c.last : (c.is_channel ? "Channel" : "No messages"), C_TXT2);
    lv_label_set_long_mode(last, LV_LABEL_LONG_DOT);
    lv_obj_set_width(last, lv_pct(100));
    lv_obj_t* rc = col(r, LV_SIZE_CONTENT, LV_SIZE_CONTENT, 2);
    lv_obj_set_flex_align(rc, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    char w[12]; fmt_when(c.last_ts, w, sizeof(w));
    small(rc, w, c.unread ? C_AMBER_TXT : C_TXT3);
    if (c.unread) badge(rc, c.unread);
  }
  // start on the newest chat, or on + when there are none
  lv_group_focus_obj(first ? first : plus);
}

void UITask::buildConversation() {
  if (_open_conv < 0) { show(CydScreen::Chats); return; }
  const CydConv& c = _convs[_open_conv];
  lv_obj_t* root = screen_root();

  lv_obj_t* hd = header(root, c.name, true);
  char sub[40];
  if (c.is_channel) snprintf(sub, sizeof(sub), "channel");
  else {
    ContactInfo* ci = the_mesh.lookupContactByPubKey(c.pub_prefix, 6);
    if (ci) route_text(*ci, sub, sizeof(sub)); else snprintf(sub, sizeof(sub), "flood");
  }
  lv_obj_t* sl = small(hd, sub, c.is_channel ? C_TXT2 : C_GREEN);
  lv_label_set_long_mode(sl, LV_LABEL_LONG_DOT);
  lv_obj_set_style_max_width(sl, 110, 0);

  lv_obj_t* list = col(root, lv_pct(100), 1, 4);
  lv_obj_set_flex_grow(list, 1);
  lv_obj_set_style_pad_bottom(list, 4, 0);
  scroll_list(list);

  int start = (_msg_head + CYD_MAX_MSGS - _msg_count) % CYD_MAX_MSGS;
  int shown = 0;
  const lv_coord_t BW = 214;   // max bubble text width
  for (int i = 0; i < _msg_count; i++) {
    const CydMsg& m = _msgs[(start + i) % CYD_MAX_MSGS];
    if (m.conv != _open_conv) continue;
    shown++;
    lv_obj_t* wrap = row(list, LV_SIZE_CONTENT, 0);
    lv_obj_set_flex_align(wrap, m.out ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_t* b = col(wrap, LV_SIZE_CONTENT, LV_SIZE_CONTENT, 1);
    lv_obj_set_style_bg_color(b, lv_color_hex(m.out ? C_OUT : C_CARD2), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(b, 10, 0);
    lv_obj_set_style_pad_hor(b, 8, 0);
    lv_obj_set_style_pad_ver(b, 4, 0);
    bool invite = !m.out && !c.is_channel && strncmp(m.text, INVITE_PREFIX, strlen(INVITE_PREFIX)) == 0;
    if (invite) focusable(b, [](lv_event_t* e) { g_ui->joinChannelFromText((const char*)lv_event_get_user_data(e)); },
                          (void*)m.text, F_RING);
    else focusable(b, nullptr, nullptr, F_RING);   // focus scrolls the history
    if (c.is_channel && !m.out && m.sender[0]) small(b, m.sender, C_ACCENT);
    lv_obj_t* t = label(b, m.text, &F12, C_TXT);
    lv_label_set_long_mode(t, LV_LABEL_LONG_WRAP);
    lv_point_t sz;
    lv_txt_get_size(&sz, m.text, &F12, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_obj_set_width(t, LV_MIN(sz.x + 1, BW));
    char meta[40], hm[8]; fmt_hm(m.ts, hm, sizeof(hm));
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
    } else if (invite) snprintf(meta, sizeof(meta), "%s \xC2\xB7 press to join", hm);
    else snprintf(meta, sizeof(meta), "%s", hm);
    small(b, meta, m.out ? (m.status == 3 ? C_RED : m.status == 4 ? C_AMBER_TXT : C_OUT_META) : invite ? C_ACCENT : C_TXT3);
  }
  if (!shown) {
    lv_obj_t* e = label(list, c.is_channel ? "No messages on this channel yet" : "Say hello \xE2\x80\x94 messages appear here", &F12, C_TXT3);
    lv_obj_set_style_pad_top(e, 12, 0);
  }

  // actions at the end of the history: focus starts here (newest)
  lv_obj_t* acts = row(list, 30, 6);
  lv_obj_set_flex_align(acts, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  if (c.is_channel) btn(acts, "Key / share", 96, 26, C_CARD2, C_TXT, [](lv_event_t* e) { g_ui->openChannelInfo(); });
  lv_obj_t* reply = btn(acts, I_SEND "  Reply", 96, 26, C_ACCENT, C_ACC_INK,
                        [](lv_event_t* e) { g_typing = false; g_ui->show(CydScreen::Compose); });
  lv_group_focus_obj(reply);
}

// Compose: quick replies first; "Type..." opens the character wheel.
static const char* QUICK[] = { "OK", "Yes", "No", "On my way", "Call me", "Where are you?", "Thanks!" };

void UITask::buildCompose() {
  if (_open_conv < 0) { show(CydScreen::Chats); return; }
  const CydConv& c = _convs[_open_conv];
  if (g_typing) {
    char t[48]; snprintf(t, sizeof(t), "To %s", c.name);
    input_screen(t, "", 140, 1, "");
    return;
  }
  lv_obj_t* root = screen_root();
  char t[48]; snprintf(t, sizeof(t), "Reply to %s", c.name);
  header(root, t, true);
  lv_obj_t* grid = box(root, lv_pct(100), 1, 0, 0, false);
  lv_obj_set_flex_grow(grid, 1);
  lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
  lv_obj_set_style_pad_column(grid, 6, 0);
  lv_obj_set_style_pad_row(grid, 5, 0);
  lv_obj_set_style_pad_bottom(grid, 6, 0);
  lv_coord_t w = (SCR_W - 2 * PAD_X - 6) / 2;
  lv_obj_t* first = btn(grid, I_CHAT "  Type\xE2\x80\xA6", w, 29, C_ACCENT, C_ACC_INK,
                        [](lv_event_t* e) { g_typing = true; g_ui->show(CydScreen::Compose); });
  for (auto q : QUICK)
    btn(grid, q, w, 29, C_CARD2, C_TXT, [](lv_event_t* e) { g_ui->sendCompose((const char*)lv_event_get_user_data(e)); },
        (void*)q, &F12);
  lv_group_focus_obj(first);
}

void UITask::buildEditName() {
  input_screen("Node name", _node_prefs->node_name, 31, 2, "");
}

void UITask::buildLogin() {
  ContactInfo* ci = the_mesh.lookupContactByPubKey(_detail_pub, 32);
  char t[48]; snprintf(t, sizeof(t), "Log in to %s", ci ? ci->name : "node");
  input_screen(t, "", sizeof(_admin_pw) - 1, 3,
               _login_msg[0] ? _login_msg : "Admin password (shown while typing). Empty = guest.");
}

void UITask::buildCliInput() {
  input_screen("Command", "", 120, 4, "e.g. ver, clock, neighbors, get radio, set tx 22");
}

void UITask::buildPathInput() {
  char cur[64] = ""; size_t len = 0;
  for (int i = 0; i < _pe_n && len < sizeof(cur) - 10; i++) {
    if (i) cur[len++] = ' ';
    for (int b = 0; b < _pe_hsz; b++) len += snprintf(cur + len, sizeof(cur) - len, "%02x", _pe_path[i][b]);
  }
  cur[len] = 0;
  input_screen("Route IDs", cur, 60, 5, "Hex IDs in order, spaces between: a3 5f 1c. Empty = direct.");
}

void UITask::buildChannelName() {
  input_screen("New channel: name", "", 31, 6, "#name joins a public hashtag channel (# is first in #+=). Other names: private, key next.");
}

void UITask::buildChannelKey() {
  char t[48]; snprintf(t, sizeof(t), "Key for %s", _new_ch_name);
  input_screen(t, "", 60, 7, "32 hex digits. Empty = new private channel with a random key.");
}

static void contact_click_cb(lv_event_t* e) { g_ui->openContact((int)(intptr_t)lv_event_get_user_data(e)); }

void UITask::buildContacts() {
  lv_obj_t* root = screen_root(true, CydScreen::Contacts, totalUnread());
  lv_obj_t* hd = header(root, "Contacts", false);
  static const char* FN[] = { "All", "People", "Repeaters" };
  lv_obj_t* fb = box(hd, LV_SIZE_CONTENT, 22, C_CARD2, 11);
  lv_obj_set_style_pad_hor(fb, 9, 0);
  focusable(fb, [](lv_event_t* e) {               // press cycles All -> People -> Repeaters
    int* f = (int*)lv_event_get_user_data(e);
    g_ui->setContactFilter((*f + 1) % 3);
  }, &_contact_filter);
  lv_obj_center(small(fb, FN[_contact_filter], C_ACCENT));
  icon_btn(hd, I_TOWER, 28, 22, [](lv_event_t* e) { share_me_modal(); }, nullptr);
  lv_obj_t* plus = icon_btn(hd, I_PLUS, 28, 22, nav_cb, (void*)(intptr_t)CydScreen::ContactName);

  lv_obj_t* list = col(root, lv_pct(100), 1, 0);
  lv_obj_set_flex_grow(list, 1);
  lv_obj_set_style_pad_bottom(list, 4, 0);
  scroll_list(list);

  const int CAP = 24;
  static int idx[CAP]; static uint32_t mod[CAP];
  int n = 0;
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
    lv_obj_t* e = label(list, "Nobody heard yet. Send an advert from Home.", &F12, C_TXT3);
    lv_obj_set_style_pad_top(e, 16, 0);
  }
  lv_obj_t* first = nullptr;
  for (int i = 0; i < n; i++) {
    ContactInfo ci;
    if (!the_mesh.getContactByIdx(idx[i], ci)) continue;
    lv_obj_t* r = row(list, 32, 7);
    lv_obj_set_style_pad_hor(r, 5, 0);
    focusable(r, contact_click_cb, (void*)(intptr_t)idx[i]);
    if (!first) first = r;
    bool person = ci.type == ADV_TYPE_CHAT;
    avatar(r, 22, ci.name, !person, false);
    lv_obj_t* tc = col(r, 1, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(tc, 1);
    lv_obj_t* nm = label(tc, ci.name, &F12B, C_TXT);
    lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
    lv_obj_set_width(nm, lv_pct(100));
    const char* kind = ci.type == ADV_TYPE_REPEATER ? "Repeater \xC2\xB7 " : ci.type == ADV_TYPE_ROOM ? "Room \xC2\xB7 " : ci.type == ADV_TYPE_SENSOR ? "Sensor \xC2\xB7 " : "";
    char route[40], meta[56];
    route_text(ci, route, sizeof(route));
    snprintf(meta, sizeof(meta), "%s%s", kind, route);
    lv_obj_t* ml = small(tc, meta, C_TXT2);
    lv_label_set_long_mode(ml, LV_LABEL_LONG_DOT);
    lv_obj_set_width(ml, lv_pct(100));
    char ago[12]; fmt_ago(ci.lastmod, ago, sizeof(ago));
    small(r, ago, C_TXT3);
  }
  lv_group_focus_obj(first ? first : plus);
}

void UITask::buildContactDetail() {
  ContactInfo* cp = the_mesh.lookupContactByPubKey(_detail_pub, 32);
  if (!cp) { show(CydScreen::Contacts); return; }
  ContactInfo ci = *cp;
  lv_obj_t* root = screen_root();
  bool person = ci.type == ADV_TYPE_CHAT;
  bool node = ci.type == ADV_TYPE_REPEATER || ci.type == ADV_TYPE_ROOM;
  lv_obj_t* hd = header(root, ci.name, true);
  small(hd, ci.type == ADV_TYPE_REPEATER ? "Repeater" : ci.type == ADV_TYPE_ROOM ? "Room server" : ci.type == ADV_TYPE_SENSOR ? "Sensor" : "Person", C_TXT2);

  lv_obj_t* body = row(root, 1, 8);
  lv_obj_set_flex_grow(body, 1);
  lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
  lv_obj_set_style_pad_bottom(body, 6, 0);

  // facts
  lv_obj_t* card = col(body, 120, lv_pct(100), 1);
  lv_obj_set_style_bg_color(card, lv_color_hex(C_CARD), 0);
  lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(card, 8, 0);
  lv_obj_set_style_pad_all(card, 6, 0);
  char route[48]; route_text(ci, route, sizeof(route));
  char ago[16]; fmt_ago(ci.lastmod, ago, sizeof(ago));
  char key[20]; snprintf(key, sizeof(key), "%02X%02X%02X%02X", ci.id.pub_key[0], ci.id.pub_key[1], ci.id.pub_key[2], ci.id.pub_key[3]);
  const char* ks[] = { "Route", "Last heard", "Key", "Ping" };
  const char* vs[] = { route, ago[0] ? ago : "\xE2\x80\x94", key, _ping_result[0] ? _ping_result : "\xE2\x80\x94" };
  for (int i = 0; i < 4; i++) {
    small(card, ks[i], C_TXT3);
    lv_obj_t* v = label(card, vs[i], &F12, i == 3 && _ping_result[0] ? C_ACCENT : C_TXT);
    lv_label_set_long_mode(v, LV_LABEL_LONG_DOT);
    lv_obj_set_width(v, lv_pct(100));
  }

  // actions: 2-column grid
  lv_obj_t* grid = box(body, 1, LV_SIZE_CONTENT, 0, 0, false);
  lv_obj_set_flex_grow(grid, 1);
  lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
  lv_obj_set_style_pad_column(grid, 5, 0);
  lv_obj_set_style_pad_row(grid, 5, 0);
  const lv_coord_t W = 75, H = 27;
  lv_obj_t* first = nullptr;
  auto add = [&](const char* t, uint32_t bg, uint32_t fg, lv_event_cb_t cb) {
    lv_obj_t* b = btn(grid, t, W, H, bg, fg, cb, nullptr, &F12);
    if (!first) first = b;
  };
  if (person || ci.type == ADV_TYPE_ROOM) add("Message", C_ACCENT, C_ACC_INK, [](lv_event_t* e) { g_ui->contactMessage(); });
  if (node) {
    add("Status", C_CARD2, C_TXT, [](lv_event_t* e) { g_ui->adminOpen(CydScreen::Status); });
    add("Console", C_CARD2, C_TXT, [](lv_event_t* e) { g_ui->adminOpen(CydScreen::Console); });
  }
  add("Ping", C_CARD2, C_TXT, [](lv_event_t* e) { g_ui->contactPing(); });
  add("Reset path", C_CARD2, C_TXT, [](lv_event_t* e) { g_ui->contactResetPath(); });
  add("Edit path", C_CARD2, C_TXT, [](lv_event_t* e) { g_ui->pathEditOpen(); });
  if (_delete_armed) add("Confirm", 0x5A1F1F, C_RED, [](lv_event_t* e) { g_ui->contactDelete(); });
  else add("Delete", C_CARD2, C_RED, [](lv_event_t* e) { g_ui->contactDelete(); });
  if (node && (hasSavedPassword(ci.id.pub_key) || isAdminFor(ci.id.pub_key)))
    add(hasSavedPassword(ci.id.pub_key) ? "Forget pw" : "Log out", C_CARD2, C_TXT2, [](lv_event_t* e) { g_ui->forgetPassword(); });
  if (first) lv_group_focus_obj(first);
}

static void fmt_dur(uint32_t s, char* b, size_t n) {
  if (s >= 86400) snprintf(b, n, "%lud %luh", (unsigned long)(s / 86400), (unsigned long)(s % 86400 / 3600));
  else if (s >= 3600) snprintf(b, n, "%luh %lum", (unsigned long)(s / 3600), (unsigned long)(s % 3600 / 60));
  else snprintf(b, n, "%lum %lus", (unsigned long)(s / 60), (unsigned long)(s % 60));
}

void UITask::buildStatus() {
  ContactInfo* ci = the_mesh.lookupContactByPubKey(_detail_pub, 32);
  lv_obj_t* root = screen_root();
  lv_obj_t* hd = header(root, ci ? ci->name : "Status", true);
  char upd[32];
  if (_status_pending) snprintf(upd, sizeof(upd), "refreshing\xE2\x80\xA6");
  else if (_status_len >= 48) snprintf(upd, sizeof(upd), "%lus ago", (millis() - _status_at) / 1000);
  else upd[0] = 0;
  small(hd, upd, C_TXT3);
  lv_obj_t* rb = icon_btn(hd, I_SYNC, 28, 22, [](lv_event_t* e) { g_ui->requestStatus(); }, nullptr);
  lv_group_focus_obj(rb);

  lv_obj_t* body = box(root, lv_pct(100), 1, 0, 0, false);
  lv_obj_set_flex_grow(body, 1);
  lv_obj_set_flex_flow(body, LV_FLEX_FLOW_ROW_WRAP);
  lv_obj_set_style_pad_column(body, 4, 0);
  lv_obj_set_style_pad_row(body, 4, 0);
  if (_status_len < 48) {
    lv_obj_t* l = label(body, _status_pending ? "Requesting status\xE2\x80\xA6" : "No status yet \xE2\x80\x94 press refresh", &F12, C_TXT2);
    lv_obj_set_style_pad_top(l, 16, 0);
    return;
  }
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
                        "Packets in", "Packets out", "Sent fl/dir", "Recv fl/dir", "Dups dir/fl", "Err \xC2\xB7 queue" };
  lv_coord_t w = (SCR_W - 2 * PAD_X - 8) / 3;
  for (int i = 0; i < 12; i++) {
    lv_obj_t* c = col(body, w, 31, 0);
    lv_obj_set_style_bg_color(c, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(c, 6, 0);
    lv_obj_set_style_pad_hor(c, 6, 0);
    lv_obj_set_style_pad_top(c, 2, 0);
    small(c, k[i], C_TXT2);
    lv_obj_t* vl = label(c, v[i], &F12B, C_TXT);
    lv_label_set_long_mode(vl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(vl, lv_pct(100));
  }
}

static void cli_chip_cb(lv_event_t* e) { g_ui->sendCli((const char*)lv_event_get_user_data(e)); }

void UITask::buildConsole() {
  ContactInfo* ci = the_mesh.lookupContactByPubKey(_detail_pub, 32);
  lv_obj_t* root = screen_root();
  char t[48]; snprintf(t, sizeof(t), "Console \xC2\xB7 %s", ci ? ci->name : "");
  header(root, t, true);

  // log: press to scroll it with the knob (amber ring), press again to leave
  lv_obj_t* log = col(root, lv_pct(100), 1, 0);
  lv_obj_set_flex_grow(log, 1);
  lv_obj_set_style_bg_color(log, lv_color_hex(0x080B10), 0);
  lv_obj_set_style_bg_opa(log, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(log, 6, 0);
  lv_obj_set_style_pad_all(log, 5, 0);
  scroll_list(log);
  lv_obj_add_style(log, &st_ring, LV_STATE_FOCUSED);
  lv_obj_set_style_border_color(log, lv_color_hex(C_AMBER), LV_STATE_FOCUSED | LV_STATE_EDITED);
  lv_obj_add_flag(log, LV_OBJ_FLAG_CLICKABLE);
  lv_group_add_obj(g_grp, log);
  lv_obj_add_event_cb(log, [](lv_event_t* e) { lv_group_set_editing(g_grp, false); }, LV_EVENT_CLICKED, nullptr);
  lv_obj_t* last = nullptr;
  if (!_console || !_console[0]) {
    last = label(log, "Run a command on this node. Replies appear here.", &F12, C_TXT3);
  } else {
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
      if (cmd) lv_obj_set_style_pad_top(l, 3, 0);
      last = l;
      p += n + (nl ? 1 : 0);
    }
    if (_cli_pending) last = label(log, "\xE2\x80\xA6", &F12, C_TXT3);
  }

  lv_obj_t* chips = row(root, 32, 5);
  lv_obj_set_style_pad_bottom(chips, 4, 0);
  lv_obj_add_flag(chips, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_scroll_dir(chips, LV_DIR_HOR);
  lv_obj_set_scrollbar_mode(chips, LV_SCROLLBAR_MODE_OFF);
  lv_obj_t* type = box(chips, LV_SIZE_CONTENT, 24, C_ACCENT, 12);
  lv_obj_set_style_pad_hor(type, 10, 0);
  focusable(type, nav_cb, (void*)(intptr_t)CydScreen::CliInput, F_RING_W);
  lv_obj_center(label(type, "Type\xE2\x80\xA6", &F12B, C_ACC_INK));
  static const char* CMDS[] = { "ver", "clock", "neighbors", "get radio", "advert", "clock sync" };
  for (auto c : CMDS) {
    lv_obj_t* b = box(chips, LV_SIZE_CONTENT, 24, C_CARD2, 12);
    lv_obj_set_style_pad_hor(b, 10, 0);
    focusable(b, cli_chip_cb, (void*)c);
    lv_obj_center(label(b, c, &F12, C_TXT));
  }
  lv_group_focus_obj(type);
  if (last) { lv_obj_update_layout(log); lv_obj_scroll_to_view(last, LV_ANIM_OFF); }
}

static void pe_add_cb(lv_event_t* e) { g_ui->pathEditAdd((int)(intptr_t)lv_event_get_user_data(e)); }
static void pe_rm_cb(lv_event_t* e) { g_ui->pathEditRemove((int)(intptr_t)lv_event_get_user_data(e)); }

static lv_obj_t* chip(lv_obj_t* p, const char* text, uint32_t bg, uint32_t fg) {
  lv_obj_t* c = box(p, LV_SIZE_CONTENT, 22, bg, 11);
  lv_obj_set_style_pad_hor(c, 8, 0);
  lv_obj_t* l = label(c, text, &F12, fg);
  lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
  lv_obj_set_style_max_width(l, 100, 0);
  lv_obj_center(l);
  return c;
}

void UITask::buildPathEdit() {
  ContactInfo* cp = the_mesh.lookupContactByPubKey(_detail_pub, 32);
  if (!cp) { show(CydScreen::Contacts); return; }
  lv_obj_t* root = screen_root();
  char t[48]; snprintf(t, sizeof(t), "Route to %s", cp->name);
  header(root, t, true);

  lv_obj_t* body = row(root, 1, 8);
  lv_obj_set_flex_grow(body, 1);
  lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
  lv_obj_set_style_pad_bottom(body, 6, 0);

  // left: current route (press a hop to remove it) + save buttons
  lv_obj_t* left = col(body, 128, lv_pct(100), 5);
  lv_obj_t* rc = box(left, lv_pct(100), 1, C_CARD, 8);
  lv_obj_set_flex_grow(rc, 1);
  lv_obj_set_flex_flow(rc, LV_FLEX_FLOW_ROW_WRAP);
  lv_obj_set_flex_align(rc, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START);
  lv_obj_set_style_pad_all(rc, 5, 0);
  lv_obj_set_style_pad_row(rc, 4, 0);
  lv_obj_set_style_pad_column(rc, 3, 0);
  scroll_list(rc);
  chip(rc, "You", C_ACC_SOFT, C_ACCENT);
  for (int i = 0; i < _pe_n; i++) {
    label(rc, I_RIGHT, &icons_14, C_TXT3);
    char nm[28];
    ContactInfo* r = the_mesh.lookupContactByPubKey(_pe_path[i], _pe_hsz);
    if (r && r->name[0]) snprintf(nm, sizeof(nm), "%s " I_CLOSE, r->name);
    else snprintf(nm, sizeof(nm), "%02X " I_CLOSE, _pe_path[i][0]);
    focusable(chip(rc, nm, C_KEY, C_TXT), pe_rm_cb, (void*)(intptr_t)i);
  }
  label(rc, I_RIGHT, &icons_14, C_TXT3);
  chip(rc, cp->name, C_CARD2, C_TXT);
  lv_obj_t* bar = row(left, 26, 4);
  lv_obj_t* save = btn(bar, "Save", 44, 26, C_ACCENT, C_ACC_INK, [](lv_event_t* e) { g_ui->pathEditSave(false); }, nullptr, &F12B);
  btn(bar, "Flood", 42, 26, C_CARD2, C_TXT, [](lv_event_t* e) { g_ui->pathEditSave(true); }, nullptr, &F12);
  btn(bar, "IDs", 34, 26, C_CARD2, C_TXT, nav_cb, (void*)(intptr_t)CydScreen::PathInput, &F12);

  // right: repeaters to add, most recently heard first
  lv_obj_t* list = col(body, 1, lv_pct(100), 0);
  lv_obj_set_flex_grow(list, 1);
  scroll_list(list);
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
  if (!n) small(list, "No repeaters known yet", C_TXT3);
  for (int i = 0; i < n; i++) {
    ContactInfo r; the_mesh.getContactByIdx(idx[i], r);
    lv_obj_t* rw = row(list, 28, 6);
    lv_obj_set_style_pad_hor(rw, 4, 0);
    focusable(rw, pe_add_cb, (void*)(intptr_t)idx[i]);
    label(rw, I_PLUS, &icons_14, C_ACCENT);
    lv_obj_t* nm = label(rw, r.name, &F12, C_TXT);
    lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
    lv_obj_set_flex_grow(nm, 1);
    char ago[12]; fmt_ago(r.lastmod, ago, sizeof(ago));
    small(rw, ago, C_TXT3);
  }
  lv_group_focus_obj(save);
}

void UITask::buildChannelInfo() {
  ChannelDetails cd;
  if (_info_chan < 0 || !the_mesh.getChannel(_info_chan, cd) || !cd.name[0]) { show(CydScreen::Chats); return; }
  lv_obj_t* root = screen_root();
  header(root, cd.name, true);
  lv_obj_t* body = row(root, 1, 10);
  lv_obj_set_flex_grow(body, 1);
  lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
  lv_obj_t* left = col(body, 168, LV_SIZE_CONTENT, 4);
  small(left, "Channel key (hex):", C_TXT2);
  lv_obj_t* card = col(left, lv_pct(100), LV_SIZE_CONTENT, 2);
  lv_obj_set_style_bg_color(card, lv_color_hex(C_CARD), 0);
  lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(card, 8, 0);
  lv_obj_set_style_pad_all(card, 7, 0);
  for (int line = 0; line < 2; line++) {
    char hx[40]; int n = 0;
    for (int i = 0; i < 8; i++) {
      n += snprintf(hx + n, sizeof(hx) - n, "%02x", cd.channel.secret[line * 8 + i]);
      if (i == 3) hx[n++] = ' ';
    }
    hx[n] = 0;
    label(card, hx, &F14, C_TXT);
  }
  lv_obj_t* h = small(left, "Share it only in direct messages, never in a channel.", C_TXT3);
  lv_label_set_long_mode(h, LV_LABEL_LONG_WRAP);
  lv_obj_set_width(h, lv_pct(100));
  lv_obj_t* right = col(body, 1, LV_SIZE_CONTENT, 8);
  lv_obj_set_flex_grow(right, 1);
  lv_obj_set_style_pad_top(right, 14, 0);
  lv_obj_t* sh = btn(right, "Share via DM", lv_pct(100), 30, C_ACCENT, C_ACC_INK, nav_cb, (void*)(intptr_t)CydScreen::SharePick);
  if (_leave_armed) btn(right, "Confirm leave", lv_pct(100), 30, 0x5A1F1F, C_RED, [](lv_event_t* e) { g_ui->leaveChannel(); });
  else btn(right, "Leave", lv_pct(100), 30, C_CARD2, C_RED, [](lv_event_t* e) { g_ui->leaveChannel(); });
  lv_group_focus_obj(sh);
}

void UITask::buildContactType() {
  lv_obj_t* root = screen_root();
  char t[48]; snprintf(t, sizeof(t), "%s is a\xE2\x80\xA6", _new_ct_name);
  header(root, t, true);
  lv_obj_t* r = row(root, 1, 8);
  lv_obj_set_flex_grow(r, 1);
  lv_obj_set_flex_align(r, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  struct T { const char* icon; const char* name; uint8_t type; } ts[] = {
    { I_USER, "Person", ADV_TYPE_CHAT }, { I_TOWER, "Repeater", ADV_TYPE_REPEATER }, { I_CHAT, "Room", ADV_TYPE_ROOM } };
  for (auto& x : ts) {
    lv_obj_t* b = col(r, 84, 70, 4);
    lv_obj_set_style_bg_color(b, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(b, 10, 0);
    lv_obj_set_flex_align(b, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    focusable(b, [](lv_event_t* e) { g_ui->contactTypeChosen((uint8_t)(intptr_t)lv_event_get_user_data(e)); },
              (void*)(intptr_t)x.type);
    label(b, x.icon, &icons_18, C_ACCENT);
    label(b, x.name, &F12B, C_TXT);
  }
}

static void share_pick_cb(lv_event_t* e) { g_ui->shareChannelTo((int)(intptr_t)lv_event_get_user_data(e)); }

void UITask::buildSharePick() {
  ChannelDetails cd;
  if (!the_mesh.getChannel(_info_chan, cd)) { show(CydScreen::Chats); return; }
  lv_obj_t* root = screen_root();
  char t[48]; snprintf(t, sizeof(t), "Share %s with\xE2\x80\xA6", cd.name);
  lv_obj_t* hd = header(root, t, true);
  small(hd, "encrypted DM", C_TXT3);
  lv_obj_t* list = col(root, lv_pct(100), 1, 0);
  lv_obj_set_flex_grow(list, 1);
  lv_obj_set_style_pad_bottom(list, 4, 0);
  scroll_list(list);
  int shown = 0;
  for (int i = MAX_ANON_CONTACTS; i < the_mesh.getTotalContactSlots() && shown < 30; i++) {
    ContactInfo ci;
    if (!the_mesh.getContactByIdx(i, ci) || !ci.name[0] || ci.type != ADV_TYPE_CHAT) continue;
    shown++;
    lv_obj_t* r = row(list, 30, 7);
    lv_obj_set_style_pad_hor(r, 5, 0);
    focusable(r, share_pick_cb, (void*)(intptr_t)i);
    avatar(r, 22, ci.name, false, false);
    lv_obj_t* nm = label(r, ci.name, &F12B, C_TXT);
    lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
    lv_obj_set_flex_grow(nm, 1);
    label(r, I_SEND, &icons_14, C_ACCENT);
  }
  if (!shown) small(list, "No people in contacts yet", C_TXT3);
}

// ---- modals: overlay on the top layer; the focus group holds only the modal's controls ----
static lv_obj_t* modal_card(const char* title, lv_coord_t w) {
  close_modal();
  lv_group_remove_all_objs(g_grp);
  g_modal = box(lv_layer_top(), SCR_W, SCR_H, 0x000000, 0);
  lv_obj_set_style_bg_opa(g_modal, LV_OPA_70, 0);
  lv_obj_t* card = col(g_modal, w, LV_SIZE_CONTENT, 6);
  lv_obj_center(card);
  lv_obj_set_style_bg_color(card, lv_color_hex(C_CARD), 0);
  lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(card, 12, 0);
  lv_obj_set_style_pad_all(card, 10, 0);
  label(card, title, &F16B, C_TXT);
  return card;
}

static void share_me_modal() {
  lv_obj_t* card = modal_card("Share my contact", 230);
  small(card, "Sends your advert so others can add you.", C_TXT2);
  lv_obj_t* r = row(card, 32, 6);
  btn(r, "Nearby", 100, 30, C_ACCENT, C_ACC_INK, [](lv_event_t* e) { g_ui->shareMe(false); });
  btn(r, "Whole mesh", 100, 30, C_CARD2, C_TXT, [](lv_event_t* e) { g_ui->shareMe(true); });
}

// Time zone: the roller starts in edit mode, so turning changes it; press confirms.
static void tz_modal() {
  lv_obj_t* card = modal_card("Time zone", 160);
  static char opts[27 * 8];
  opts[0] = 0;
  for (int h = -12; h <= 14; h++) {
    char o[12]; snprintf(o, sizeof(o), h == 0 ? "UTC" : "UTC%+d", h);
    strcat(opts, o); if (h < 14) strcat(opts, "\n");
  }
  lv_obj_t* rl = lv_roller_create(card);
  lv_roller_set_options(rl, opts, LV_ROLLER_MODE_NORMAL);
  lv_roller_set_visible_row_count(rl, 3);
  lv_obj_set_width(rl, lv_pct(100));
  lv_obj_set_style_bg_color(rl, lv_color_hex(C_BG), 0);
  lv_obj_set_style_border_width(rl, 0, 0);
  lv_obj_set_style_outline_width(rl, 0, LV_STATE_FOCUS_KEY);
  lv_obj_set_style_text_color(rl, lv_color_hex(C_TXT2), 0);
  lv_obj_set_style_text_font(rl, &F16B, 0);
  lv_obj_set_style_bg_color(rl, lv_color_hex(C_ACC_SOFT), LV_PART_SELECTED);
  lv_obj_set_style_text_color(rl, lv_color_hex(C_ACCENT), LV_PART_SELECTED);
  lv_roller_set_selected(rl, g_ui->prefs().tz_hours + 12, LV_ANIM_OFF);
  lv_group_add_obj(g_grp, rl);
  lv_group_focus_obj(rl);
  lv_group_set_editing(g_grp, true);
  lv_obj_add_event_cb(rl, [](lv_event_t* e) {   // press while turning = set
    g_ui->prefs().tz_hours = (int8_t)lv_roller_get_selected(lv_event_get_target(e)) - 12;
    g_ui->prefsChanged();
    lv_group_set_editing(g_grp, false);
    close_modal();
    g_ui->show(CydScreen::Settings);
  }, LV_EVENT_RELEASED, nullptr);
  small(card, "Turn, then press to set", C_TXT3);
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
  lv_obj_t* card = modal_card("Adjust clock", 250);
  lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  g_time_lbl = label(card, "", &inter_17b, C_ACCENT);
  time_refresh_label();
  lv_obj_t* r = row(card, 28, 5);
  lv_obj_set_flex_align(r, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  const char* lbl[] = { "\xE2\x88\x92" "10m", "\xE2\x88\x92" "1m", "+1m", "+10m" };
  const int32_t d[] = { -600, -60, 60, 600 };
  for (int i = 0; i < 4; i++) btn(r, lbl[i], 52, 26, C_CARD2, C_TXT, time_adjust_cb, (void*)(intptr_t)d[i]);
  int32_t off = 0; int n = 0;
  bool have = mesh_time_offset(&off, &n);
  lv_obj_t* r2 = row(card, 28, 5);
  char mt[40];
  if (have) snprintf(mt, sizeof(mt), "Mesh time (%+lds, %d)", (long)off, n);
  else snprintf(mt, sizeof(mt), "No mesh time");
  lv_obj_t* mb = btn(r2, mt, 150, 26, C_CARD2, have ? C_TXT : C_TXT3, [](lv_event_t* e) {
    int32_t o = 0; int k = 0;
    if (mesh_time_offset(&o, &k)) { rtc_clock.setCurrentTime(now_epoch() + o); the_mesh.clock_trusted = true; }
    time_refresh_label();
    g_ui->toast(k ? "Clock set to mesh time" : "No recent nodes");
  }, nullptr, &F12);
  (void)mb;
  lv_obj_t* done = btn(r2, "Done", 70, 26, C_ACCENT, C_ACC_INK, [](lv_event_t* e) {
    g_time_lbl = nullptr; close_modal(); g_ui->show(CydScreen::Settings);
  });
  lv_group_focus_obj(done);
}

// ---- settings ----
static lv_obj_t* settings_row(lv_obj_t* list, const char* icon, uint32_t icon_bg, const char* text, const char* value,
                              lv_event_cb_t cb) {
  lv_obj_t* r = row(list, 28, 8);
  lv_obj_set_style_pad_hor(r, 6, 0);
  lv_obj_set_style_border_side(r, LV_BORDER_SIDE_BOTTOM, 0);
  lv_obj_set_style_border_width(r, 1, 0);
  lv_obj_set_style_border_color(r, lv_color_hex(C_DIVIDER), 0);
  if (cb) focusable(r, cb, nullptr);
  lv_obj_t* ic = box(r, 18, 18, icon_bg, 5);
  lv_obj_center(label(ic, icon, &icons_14, C_BG));
  lv_obj_t* t = label(r, text, &F12, C_TXT);
  lv_obj_set_flex_grow(t, 1);
  if (value) {
    lv_obj_t* v = label(r, value, &F12, cb ? C_TXT2 : C_TXT3);
    lv_label_set_long_mode(v, LV_LABEL_LONG_DOT);
    lv_obj_set_style_max_width(v, 130, 0);
  }
  return r;
}

static const uint8_t BRIGHT[] = { 30, 70, 120, 180, 255 };

void UITask::buildSettings() {
  close_modal();
  lv_obj_t* root = screen_root(true, CydScreen::Settings, totalUnread());
  header(root, "Settings", false);
  lv_obj_t* list = col(root, lv_pct(100), 1, 0);
  lv_obj_set_flex_grow(list, 1);
  lv_obj_set_style_pad_bottom(list, 4, 0);
  scroll_list(list);

  lv_obj_t* first = settings_row(list, I_USER, C_ACCENT, "Node name", _node_prefs->node_name,
                                 [](lv_event_t* e) { g_ui->show(CydScreen::EditName); });
  char bt[24];
  if (!isBluetoothEnabled()) snprintf(bt, sizeof(bt), "Off");
  else if (hasConnection()) snprintf(bt, sizeof(bt), "Connected");
  else snprintf(bt, sizeof(bt), "PIN %06lu", (unsigned long)the_mesh.getBLEPin());
  settings_row(list, I_BT, C_AMBER, "Bluetooth", bt, [](lv_event_t* e) { g_ui->toggleBluetooth(); });
  int bi = 0;
  for (int i = 0; i < 5; i++) if (_prefs.brightness >= BRIGHT[i]) bi = i;
  char br[12]; snprintf(br, sizeof(br), "%d / 5", bi + 1);
  settings_row(list, I_SUN, 0xB392F0, "Brightness", br, [](lv_event_t* e) {
    int k = 0;
    for (int i = 0; i < 5; i++) if (g_ui->prefs().brightness >= BRIGHT[i]) k = i;
    g_ui->prefs().brightness = BRIGHT[(k + 1) % 5];
    g_ui->prefsChanged();
    g_ui->show(CydScreen::Settings);
  });
  settings_row(list, I_LOCK, 0xB392F0, "Screen off", SCREEN_OFF_TXT[_prefs.screen_off_idx], [](lv_event_t* e) {
    g_ui->prefs().screen_off_idx = (g_ui->prefs().screen_off_idx + 1) % 5;
    g_ui->prefsChanged();
    g_ui->show(CydScreen::Settings);
  });
  char clk[12]; fmt_hm(clock_valid() ? now_epoch() : 0, clk, sizeof(clk));
  settings_row(list, I_CLOCK, C_GREEN, "Clock", clk, [](lv_event_t* e) { time_modal(); });
  char tz[12]; snprintf(tz, sizeof(tz), _prefs.tz_hours == 0 ? "UTC" : "UTC%+d", _prefs.tz_hours);
  settings_row(list, I_CLOCK, C_ACCENT, "Time zone", tz, [](lv_event_t* e) { tz_modal(); });
  settings_row(list, I_BELL, C_RED, "Message LED", _prefs.msg_led ? "On" : "Off", [](lv_event_t* e) {
    g_ui->prefs().msg_led = !g_ui->prefs().msg_led;
    g_ui->prefsChanged();
    g_ui->show(CydScreen::Settings);
  });
  char radio[40];
  snprintf(radio, sizeof(radio), "%.3f \xC2\xB7 SF%d", _node_prefs->freq, _node_prefs->sf);
  settings_row(list, I_SIGNAL, C_GREEN, "Radio", radio, nullptr);
  char about[40];
  snprintf(about, sizeof(about), "MeshSyd " MESHSYD_VERSION " \xC2\xB7 %u mV", getBattMilliVolts());
  settings_row(list, I_INFO, C_TXT2, "About", about, nullptr);
  lv_group_focus_obj(first);
}

// =====================================================================
// navigation + loop
// =====================================================================
static CydScreen back_of(CydScreen s, int open_conv) {
  switch (s) {
    case CydScreen::Chats: case CydScreen::Contacts: case CydScreen::Settings: return CydScreen::Home;
    case CydScreen::Conversation: return CydScreen::Chats;
    case CydScreen::Compose: return CydScreen::Conversation;
    case CydScreen::EditName: return CydScreen::Settings;
    case CydScreen::ContactDetail: return CydScreen::Contacts;
    case CydScreen::Login: case CydScreen::Status: case CydScreen::Console: case CydScreen::PathEdit:
      return CydScreen::ContactDetail;
    case CydScreen::CliInput: return CydScreen::Console;
    case CydScreen::PathInput: return CydScreen::PathEdit;
    case CydScreen::ChannelName: return CydScreen::Chats;
    case CydScreen::ChannelKey: return CydScreen::ChannelName;
    case CydScreen::ChannelInfo: return open_conv >= 0 ? CydScreen::Conversation : CydScreen::Chats;
    case CydScreen::ContactName: return CydScreen::Contacts;
    case CydScreen::ContactKey: return CydScreen::ContactName;
    case CydScreen::ContactType: return CydScreen::ContactKey;
    case CydScreen::SharePick: return CydScreen::ChannelInfo;
    default: return CydScreen::Home;
  }
}

// Hold the knob: leave scroll/edit mode, close a dialog, or go one screen back.
void UITask::goBack() {
  if (g_modal) { g_time_lbl = nullptr; close_modal(); show(_screen); return; }
  if (lv_group_get_editing(g_grp)) { lv_group_set_editing(g_grp, false); return; }
  g_wheel = false; g_ta = nullptr;
  if (_screen == CydScreen::Compose && g_typing) { g_typing = false; show(CydScreen::Compose); return; }
  if (_screen == CydScreen::Home) return;
  _delete_armed = false; _leave_armed = false;
  show(back_of(_screen, _open_conv));
}

void UITask::show(CydScreen s) {
  bool same = s == _screen;
  int keep = same ? focus_index() : -1;
  if (!same && s != CydScreen::Compose) g_typing = false;
  _screen = s;
  g_ta = nullptr; g_count = nullptr; g_wheel = false;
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
    case CydScreen::ContactName:  input_screen("New contact: name", "", 31, 8, "How this contact will appear on your device."); break;
    case CydScreen::ContactKey:   input_screen("Public key (64 hex)", "", 80, 9, "From their app: Settings \xE2\x80\xBA public key."); break;
    case CydScreen::ContactType:  buildContactType(); break;
    case CydScreen::SharePick:    buildSharePick(); break;
  }
  // A rebuild of the same screen (new data) keeps the focus where the user left it.
  if (_screen == s && keep >= 0 && !g_modal) focus_nth(keep);
  lv_obj_update_layout(lv_scr_act());
  lv_obj_t* f = lv_group_get_focused(g_grp);
  if (f) lv_obj_scroll_to_view_recursive(f, LV_ANIM_OFF);
  _dirty = false;
#ifdef MESH_DEBUG
  Serial.printf("MeshSyd: screen %d built, heap free %u, largest %u, min %u\n", (int)s, ESP.getFreeHeap(),
                heap_caps_get_largest_free_block(MALLOC_CAP_8BIT), ESP.getMinFreeHeap());
#endif
}

static void splash() {
  lv_obj_t* root = screen_root();
  lv_obj_set_flex_align(root, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_row(root, 6, 0);
  lv_obj_t* logo = box(root, 52, 52, C_ACC_SOFT, 14);
  lv_obj_center(label(logo, I_TOWER, &icons_18, C_ACCENT));
  label(root, "MeshSyd", &F16B, C_TXT);
  small(root, "MeshCore \xC2\xB7 " MESHSYD_VERSION, C_TXT3);
  lv_refr_now(NULL);
}

void UITask::begin(DisplayDriver* disp, SensorManager* sensors, NodePrefs* node_prefs) {
  coreBegin(disp, sensors, node_prefs);
  styles_init();
  encoder_init();
  ledSet(0);

  buf1 = (lv_color_t*)heap_caps_malloc(SCR_W * BUF_LINES * sizeof(lv_color_t), MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
  lv_init();
  lv_disp_draw_buf_init(&draw_buf, buf1, nullptr, SCR_W * BUF_LINES);
  lv_disp_drv_init(&disp_drv);
  disp_drv.hor_res = SCR_W;
  disp_drv.ver_res = SCR_H;
  disp_drv.flush_cb = flush_cb;
  disp_drv.draw_buf = &draw_buf;
  lv_disp_drv_register(&disp_drv);
  lv_indev_drv_init(&indev_drv);
  indev_drv.type = LV_INDEV_TYPE_ENCODER;
  indev_drv.read_cb = enc_read_cb;
  lv_indev_t* indev = lv_indev_drv_register(&indev_drv);
  g_grp = lv_group_create();
  lv_group_set_wrap(g_grp, true);
  lv_indev_set_group(indev, g_grp);

  user_btn.begin();
  applyBrightness();
  splash();
  refreshChannels();
  _last_touch = millis();
  _next_tick = millis() + 1200;
  _screen = CydScreen::Home;
  _dirty = true;
#ifdef MESH_DEBUG
  Serial.printf("MeshSyd pocket: heap free %u, largest %u, min %u\n", ESP.getFreeHeap(), heap_caps_get_largest_free_block(MALLOC_CAP_8BIT), ESP.getMinFreeHeap());
#endif
}

// Screens that would lose input on a rebuild: text entry, dialogs, scroll mode.
bool UITask::isTypingScreen() const {
  return g_ta != nullptr || g_modal != nullptr || (g_grp && lv_group_get_editing(g_grp)) ||
         (_screen == CydScreen::Compose && g_typing);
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
    close_modal(); g_time_lbl = nullptr;
    show(CydScreen::Home);
  }

  // Redraw before lighting the backlight so the stale frame is never shown.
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

  unsigned long off = screenOffMillis();
  if (_screen_on && off && now - _last_touch > off) {
    screenOff();
  }

#ifdef MESH_DEBUG
  static unsigned long hb = 0;
  if (now - hb > 30000) {
    hb = now;
    Serial.printf("MeshSyd: alive, screen %d %s, heap %u (min %u)\n", (int)_screen, _screen_on ? "on" : "off",
                  ESP.getFreeHeap(), ESP.getMinFreeHeap());
  }
#endif

  static unsigned long last_build = 0;
  if (_dirty && _screen_on && !isTypingScreen() && now - _last_touch > 600 && now - last_build > 400) {
    last_build = now;
    show(_screen);
  }
}
