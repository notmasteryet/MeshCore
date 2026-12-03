#pragma once
// MeshSyd shared UI bits: palette, icons, fonts, LVGL builders, time/route helpers.
#include "UITask.h"
#include "target.h"
#include <lvgl.h>
#include <time.h>
#include <math.h>
#include "../MyMesh.h"

#define MESHSYD_VERSION "0.2"
#define INVITE_PREFIX "Join channel \""
#define CLOCK_SEED 1772323200UL   // ESP32RTCClock restarts here (1 Mar 2026) after a reboot without the phone

extern MyMesh the_mesh;
extern UITask* g_ui;

LV_FONT_DECLARE(inter_10)
LV_FONT_DECLARE(inter_12)
LV_FONT_DECLARE(inter_12b)
LV_FONT_DECLARE(inter_14)
LV_FONT_DECLARE(inter_16b)
LV_FONT_DECLARE(inter_17b)
LV_FONT_DECLARE(inter_46b)
LV_FONT_DECLARE(icons_14)
LV_FONT_DECLARE(icons_18)
// Text fonts with the icon font as fallback, so labels can mix text and icons (set up in UITask::begin).
extern lv_font_t F10, F12, F12B, F14, F16B;
extern const unsigned long SCREEN_OFF_MS[];
extern const char* SCREEN_OFF_TXT[];

// ---- palette (matches the approved mockup) ----
#define C_BG        0x0D1117
#define C_CARD      0x161B22
#define C_CARD2     0x1F2630
#define C_KEY       0x2A323D
#define C_BORDER    0x222A33
#define C_DIVIDER   0x1A2028
#define C_TXT       0xE6EDF3
#define C_TXT2      0x9DA7B3
#define C_TXT3      0x6E7681
#define C_ACCENT    0x4CC2FF
#define C_ACC_INK   0x04121C
#define C_ACC_SOFT  0x13344A
#define C_OUT       0x0F3A55
#define C_OUT_META  0x8AD8FF
#define C_AMBER     0xF5A524
#define C_AMBER_BG  0x2A2111
#define C_AMBER_TXT 0xF5C463
#define C_AMBER_INK 0x1A1204
#define C_GREEN     0x3FB950
#define C_RED       0xFF8A80

// ---- FontAwesome 5 glyphs (UTF-8) ----
#define I_HOME     "\xEF\x80\x95"
#define I_CHAT     "\xEF\x81\xB5"
#define I_USERS    "\xEF\x83\x80"
#define I_SLIDERS  "\xEF\x87\x9E"
#define I_BT       "\xEF\x8A\x94"
#define I_SIGNAL   "\xEF\x80\x92"
#define I_BOLT     "\xEF\x83\xA7"
#define I_TOWER    "\xEF\x94\x99"
#define I_LEFT     "\xEF\x81\x93"
#define I_RIGHT    "\xEF\x81\x94"
#define I_SEND     "\xEF\x87\x98"
#define I_PLUS     "\xEF\x81\xA7"
#define I_CLOSE    "\xEF\x80\x8D"
#define I_CHECK    "\xEF\x80\x8C"
#define I_BKSP     "\xEF\x95\x9A"
#define I_SHIFT    "\xEF\x81\xA2"
#define I_ENTER    "\xEF\x8E\xBE"
#define I_SUN      "\xEF\x86\x85"
#define I_USER     "\xEF\x80\x87"
#define I_CLOCK    "\xEF\x80\x97"
#define I_BELL     "\xEF\x83\xB3"
#define I_INFO     "\xEF\x81\x9A"
#define I_HASH     "\xEF\x8A\x92"
#define I_LOCK     "\xEF\x80\xA3"
#define I_SYNC     "\xEF\x8B\xB1"
static const char* I_BATT[] = { "\xEF\x89\x84", "\xEF\x89\x83", "\xEF\x89\x82", "\xEF\x89\x81", "\xEF\x89\x80" };

// message LED colours
#define LED_RED   1
#define LED_GREEN 2
#define LED_AMBER (LED_RED | LED_GREEN)

// ---- helpers (MeshSydCore.cpp) ----
uint32_t now_epoch();
bool clock_valid();
void local_tm(uint32_t epoch, struct tm* out);
void fmt_hm(uint32_t epoch, char* buf, size_t n);
void fmt_when(uint32_t epoch, char* buf, size_t n);
void fmt_ago(uint32_t epoch, char* buf, size_t n);
void route_text(const ContactInfo& ci, char* buf, size_t n);
int  batt_percent(uint16_t mv);
bool mesh_time_offset(int32_t* out, int* samples);
void close_modal_ext();   // each view: close its modal, if any

// ---- small LVGL builders ----
// =====================================================================
static inline lv_obj_t* box(lv_obj_t* p, lv_coord_t w, lv_coord_t h, uint32_t bg = 0, lv_coord_t radius = 0, bool opaque = true) {
  lv_obj_t* o = lv_obj_create(p);
  lv_obj_remove_style_all(o);
  lv_obj_set_size(o, w, h);
  if (opaque) {
    lv_obj_set_style_bg_color(o, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
  }
  lv_obj_set_style_radius(o, radius, 0);
  lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
  return o;
}

static inline lv_obj_t* row(lv_obj_t* p, lv_coord_t h, lv_coord_t gap = 6) {
  lv_obj_t* o = box(p, lv_pct(100), h, 0, 0, false);
  lv_obj_set_flex_flow(o, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(o, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_column(o, gap, 0);
  return o;
}

static inline lv_obj_t* col(lv_obj_t* p, lv_coord_t w, lv_coord_t h, lv_coord_t gap = 0) {
  lv_obj_t* o = box(p, w, h, 0, 0, false);
  lv_obj_set_flex_flow(o, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(o, gap, 0);
  return o;
}

static inline lv_obj_t* label(lv_obj_t* p, const char* txt, const lv_font_t* f, uint32_t color) {
  lv_obj_t* l = lv_label_create(p);
  lv_obj_remove_style_all(l);
  lv_label_set_text(l, txt);
  lv_obj_set_style_text_font(l, f, 0);
  lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
  return l;
}

static inline lv_obj_t* spacer(lv_obj_t* p) {
  lv_obj_t* s = box(p, 1, 1, 0, 0, false);
  lv_obj_set_flex_grow(s, 1);
  return s;
}

static inline void style_scrollbar(lv_obj_t* o) {
  lv_obj_set_style_width(o, 3, LV_PART_SCROLLBAR);
  lv_obj_set_style_bg_color(o, lv_color_hex(C_KEY), LV_PART_SCROLLBAR);
  lv_obj_set_style_bg_opa(o, LV_OPA_COVER, LV_PART_SCROLLBAR);
  lv_obj_set_style_radius(o, 2, LV_PART_SCROLLBAR);
  lv_obj_set_style_pad_right(o, 1, LV_PART_SCROLLBAR);
}

// round avatar with an initial
static inline lv_obj_t* avatar(lv_obj_t* p, lv_coord_t size, const char* name, bool square, bool channel) {
  static const uint32_t BG[] = { 0x3A2A12, 0x13344A, 0x2C2340, 0x1B3324, 0x3A1E1E };
  static const uint32_t FG[] = { 0xF5C463, 0x4CC2FF, 0xB392F0, 0x3FB950, 0xFF8A80 };
  uint32_t h = 0;
  for (const char* c = name; *c; c++) h = h * 31 + (uint8_t)*c;
  int k = channel ? 1 : (int)(h % 5);
  lv_obj_t* a = box(p, size, size, BG[k], square ? 7 : size / 2);
  char ini[8] = "#";
  if (!channel) {
    // first UTF-8 character of the name, uppercased if ASCII
    const char* s = name;
    while (*s == ' ' || *s == '#') s++;
    int n = 1;
    if ((uint8_t)*s >= 0xC0) n = ((uint8_t)*s >= 0xE0) ? 3 : 2;
    if (!*s) { ini[0] = '?'; ini[1] = 0; }
    else { memcpy(ini, s, n); ini[n] = 0; if (n == 1) ini[0] = toupper(ini[0]); }
  }
  lv_obj_t* l = label(a, ini, &F12B, FG[k]);
  lv_obj_center(l);
  lv_obj_clear_flag(a, LV_OBJ_FLAG_CLICKABLE);
  return a;
}

static inline lv_obj_t* badge(lv_obj_t* p, int n) {
  char b[8]; snprintf(b, sizeof(b), "%d", n > 99 ? 99 : n);
  lv_obj_t* o = box(p, LV_SIZE_CONTENT, 15, C_AMBER, 8);
  lv_obj_set_style_min_width(o, 15, 0);
  lv_obj_set_style_pad_hor(o, 4, 0);
  lv_obj_t* l = label(o, b, &F10, C_AMBER_INK);
  lv_obj_set_style_text_font(l, &inter_10, 0);
  lv_obj_center(l);
  return o;
}


// ---- radio noise floor ----
// The radio driver re-measures the channel's noise floor every 2 s (average of 64 RSSI samples taken
// while no packet is being received, clamped at -120 dBm). 0 means "not measured yet".
// Colour is judged against thermal noise for the current bandwidth (-174 dBm/Hz + 10log10(BW) + ~6 dB
// receiver noise figure): within 6 dB = quiet (green), within 15 dB = raised (amber), above = interference (red).
static inline int noise_floor_dbm() { return radio_driver.getNoiseFloor(); }
static inline uint32_t noise_color(int nf, float bw_khz) {
  if (nf == 0) return C_TXT3;
  float thermal = -174.0f + 10.0f * log10f(bw_khz * 1000.0f) + 6.0f;
  float excess = nf - thermal;
  return excess <= 6.0f ? C_GREEN : excess <= 15.0f ? C_AMBER_TXT : C_RED;
}
// "−112" (true minus sign), or "--" when unknown; unit appended when asked.
static inline void fmt_dbm(char* b, size_t n, int v, bool unit) {
  if (v >= 0) { snprintf(b, n, "--"); return; }
  snprintf(b, n, unit ? "\xE2\x88\x92%d dBm" : "\xE2\x88\x92%d", -v);
}
