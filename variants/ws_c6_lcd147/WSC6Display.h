#pragma once

#include <helpers/ui/LGFXDisplay.h>

#define LGFX_USE_V1
#include <LovyanGFX.hpp>

#ifndef WS_BRIGHTNESS
  #define WS_BRIGHTNESS 160
#endif
#ifndef WS_ROTATION
  #define WS_ROTATION 3    // landscape 320x172 (1 = landscape flipped, 0/2 = portrait)
#endif

// 1.47" ST7789 172x320 (x offset 34) on SPI2, shared with the SX1262.
class WSC6_LGFX : public lgfx::LGFX_Device {
  lgfx::Panel_ST7789 _panel;
  lgfx::Bus_SPI      _bus;
  lgfx::Light_PWM    _light;

public:
  WSC6_LGFX() {
    {
      auto cfg = _bus.config();
      cfg.spi_host   = SPI2_HOST;
      cfg.spi_mode   = 0;
      cfg.freq_write = TFT_SPI_FREQ;
      cfg.freq_read  = 16000000;
      cfg.spi_3wire  = false;   // 4-wire: MISO belongs to the radio
      cfg.use_lock   = true;
      cfg.dma_channel = SPI_DMA_CH_AUTO;
      cfg.pin_sclk = PIN_TFT_SCK;
      cfg.pin_mosi = PIN_TFT_MOSI;
      cfg.pin_miso = PIN_TFT_MISO;
      cfg.pin_dc   = PIN_TFT_DC;
      _bus.config(cfg);
      _panel.setBus(&_bus);
    }
    {
      auto cfg = _panel.config();
      cfg.pin_cs   = PIN_TFT_CS;
      cfg.pin_rst  = PIN_TFT_RST;
      cfg.pin_busy = -1;
      cfg.memory_width  = 240;
      cfg.memory_height = 320;
      cfg.panel_width   = 172;
      cfg.panel_height  = 320;
      cfg.offset_x = 34;
      cfg.offset_y = 0;
      cfg.offset_rotation = 0;
      cfg.readable  = false;
      cfg.invert    = true;     // as in the Meshtastic port
      cfg.rgb_order = false;
      cfg.dlen_16bit = false;
      cfg.bus_shared = true;    // SX1262 on the same bus
      _panel.config(cfg);
    }
    {
      auto cfg = _light.config();
      cfg.pin_bl = PIN_TFT_BL;
      cfg.invert = false;
      cfg.freq   = 44100;
      cfg.pwm_channel = 0;      // C6 has LEDC channels 0..5
      _light.config(cfg);
      _panel.setLight(&_light);
    }
    setPanel(&_panel);
  }
};

class WSC6Display : public LGFXDisplay {
  WSC6_LGFX disp;
public:
  WSC6Display() : LGFXDisplay((WS_ROTATION & 1) ? 320 : 172, (WS_ROTATION & 1) ? 172 : 320, disp) {}

  bool begin() {
    display->init();
    turnOn();
    display->setRotation(WS_ROTATION);
    display->setBrightness(WS_BRIGHTNESS);
    display->setColorDepth(16);
#ifdef MESHSYD_LVGL
    display->fillScreen(0x0000);
    return true;   // LVGL draws straight to the panel
#else
    buffer.setColorDepth(8);
    buffer.setPsram(false);
    return buffer.createSprite(width(), height()) != nullptr;
#endif
  }

  lgfx::LGFX_Device* gfx() { return display; }

#ifdef MESHSYD_LVGL
  void startFrame(ColorVal bkg = UIColor::window_bkg) override { }
  void setTextSize(int sz) override { }
  void setColor(ColorVal c) override { }
  void setCursor(int x, int y) override { }
  void print(const char* str) override { }
  void fillRect(int x, int y, int w, int h) override { }
  void drawRect(int x, int y, int w, int h) override { }
  void drawXbm(int x, int y, const uint8_t* bits, int w, int h) override { }
  uint16_t getTextWidth(const char* str) override { return 0; }
  void endFrame() override { }
#endif
};
