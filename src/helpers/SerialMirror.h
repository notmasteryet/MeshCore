#pragma once

#include <Arduino.h>

/**
 * Tees a text console across two streams: writes go to both, reads are taken
 * from whichever has data pending.
 *
 * This is for boards where the Arduino core binds the global Serial object to
 * the native USB peripheral (ARDUINO_USB_CDC_ON_BOOT on ESP32-C3/S3), which
 * leaves the UART pins without a console. Mirroring puts the CLI on both.
 */
class SerialMirror : public Stream {
  Stream* _a;
  Stream* _b;

public:
  SerialMirror(Stream& a, Stream& b) : _a(&a), _b(&b) { }

  int available() override { return _a->available() + _b->available(); }
  int read() override { return _a->available() ? _a->read() : _b->read(); }
  int peek() override { return _a->available() ? _a->peek() : _b->peek(); }
  void flush() override { _a->flush(); _b->flush(); }

  size_t write(uint8_t b) override {
    size_t n = _a->write(b);
    size_t m = _b->write(b);
    return n > m ? n : m;   // a disconnected stream can short-write, don't let it fail the print
  }
  size_t write(const uint8_t* buf, size_t size) override {
    size_t n = _a->write(buf, size);
    size_t m = _b->write(buf, size);
    return n > m ? n : m;
  }
};

#ifdef WITH_UART_MIRROR
  extern SerialMirror serial_console;
  #define SERIAL_CLI serial_console
#else
  #define SERIAL_CLI Serial
#endif
