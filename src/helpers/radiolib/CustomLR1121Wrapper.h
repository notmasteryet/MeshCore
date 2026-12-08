#pragma once

#include "CustomLR1121.h"
#include "RadioLibWrappers.h"
#include "LR11x0Reset.h"

class CustomLR1121Wrapper : public RadioLibWrapper {
public:
  CustomLR1121Wrapper(CustomLR1121& radio, mesh::MainBoard& board) : RadioLibWrapper(radio, board) { }

  void setParams(float freq, float bw, uint8_t sf, uint8_t cr) override {
    ((CustomLR1121 *)_radio)->setFrequency(freq);
    ((CustomLR1121 *)_radio)->setSpreadingFactor(sf);
    ((CustomLR1121 *)_radio)->setBandwidth(bw);
    ((CustomLR1121 *)_radio)->setCodingRate(cr);
    updatePreamble(sf);
    PacketMillis pm = calcMaxPacketMillis(sf, bw, cr, preambleLengthForSF(sf));
    ((CustomLR1121 *)_radio)->setPreambleMillis(pm.preambleMillis);
    ((CustomLR1121 *)_radio)->setMaxPayloadMillis(pm.payloadMillis);
  }

  void doResetAGC() override { lr11x0ResetAGC((LR11x0 *)_radio, ((CustomLR1121 *)_radio)->getFreqMHz(), getRxBoostedGainMode()); }
  bool lastRxHadCRC() override {
    bool crc = true;
    ((CustomLR1121 *)_radio)->getLoRaRxHeaderInfo(NULL, &crc);
    return crc;
  }
  bool isReceivingPacket() override {
    return ((CustomLR1121 *)_radio)->isReceiving();
  }
  float getCurrentRSSI() override {
    float rssi = -110;
    ((CustomLR1121 *)_radio)->getRssiInst(&rssi);
    return rssi;
  }

  void onSendFinished() override {
    RadioLibWrapper::onSendFinished();
    _radio->setPreambleLength(preambleLengthForSF(getSpreadingFactor())); // overcomes weird issues with small and big pkts
  }

  uint32_t getEstAirtimeFor(int len_bytes) override {
    auto airtime = RadioLibWrapper::getEstAirtimeFor(len_bytes);
    return airtime < 200 ? 200 : airtime;   // at least 200 millis
  }

  float getLastRSSI() const override { return ((CustomLR1121 *)_radio)->getRSSI(); }
  float getLastSNR() const override { return ((CustomLR1121 *)_radio)->getSNR(); }

  uint8_t getSpreadingFactor() const override { return ((CustomLR1121 *)_radio)->getSpreadingFactor(); }
  
#ifdef MESHSYD_FEI_PROBE
  // Debug: LR11xx has no documented frequency error. After each packet, read register blocks and print the
  // 32-bit words that changed since the previous packet (all of them the first time), tagged with the packet
  // hash; a receiver with a known FEI (SX1262) logs the same hashes, and the logs are correlated offline.
  float readFreqError() override {
    static const struct { uint32_t base; uint16_t words; } R[] = { { 0x00F20000, 512 }, { 0x00F30000, 128 } };
    static uint32_t prev[640]; static bool have = false;
    static uint8_t ok[640]; static bool mapped = false;   // readable words (a block read fails if any word isn't)
    CustomLR1121* rad = (CustomLR1121 *)_radio;
    uint32_t cur[640]; int k = 0;
    for (auto& r : R)
      for (uint16_t w = 0; w < r.words; w += 32, k += 32) {
        bool all = true;
        if (mapped) for (int j = 0; j < 32; j++) all = all && ok[k + j];
        if ((!mapped || all) && rad->probeReadRegs(r.base + w * 4, &cur[k], 32) == RADIOLIB_ERR_NONE) {
          if (!mapped) for (int j = 0; j < 32; j++) ok[k + j] = 1;
          continue;
        }
        for (int j = 0; j < 32; j++) {   // word by word
          if (mapped && !ok[k + j]) { cur[k + j] = 0xDEADBEEF; continue; }
          bool r1 = rad->probeReadRegs(r.base + (w + j) * 4, &cur[k + j], 1) == RADIOLIB_ERR_NONE;
          if (!mapped) ok[k + j] = r1;
          if (!r1) cur[k + j] = 0xDEADBEEF;
        }
      }
    if (!mapped) {
      int n = 0; for (int i = 0; i < 640; i++) n += ok[i];
      Serial.printf("REGMAP %d of 640 words readable\n", n);
      mapped = true;
    }
    int printed = 0; k = 0;
    for (auto& r : R)
      for (uint16_t w = 0; w < r.words; w++, k++) {
        if (have && cur[k] == prev[k]) continue;
        if (printed % 12 == 0) Serial.printf(printed ? "\nREG %08lx" : "REG %08lx", (unsigned long)_probe_hash);
        Serial.printf(" %06lx=%08lx", (unsigned long)((r.base + w * 4) & 0xFFFFFF), (unsigned long)cur[k]);
        printed++;
      }
    if (printed) Serial.println();
    memcpy(prev, cur, sizeof(prev)); have = true;
    return rad->getFreqErrorHz();
  }
#else
  float readFreqError() override { return ((CustomLR1121 *)_radio)->getFreqErrorHz(); }   // right after readData()
#endif

  bool supportsRxBoostedGain() const override { return true; }
  bool setRxBoostedGainMode(bool en) override {
    return ((CustomLR1121 *)_radio)->setRxBoostedGainMode(en) == RADIOLIB_ERR_NONE;
  }
  bool getRxBoostedGainMode() const override {
    return ((CustomLR1121 *)_radio)->getRxBoostedGainMode();
  }
};
