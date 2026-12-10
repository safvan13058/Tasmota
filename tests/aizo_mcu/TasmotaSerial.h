#pragma once
#include <stdint.h>
#include <stddef.h>
#include <deque>
#include <vector>

// Host double for the UART only; the actual production driver is included in the tests.
class TasmotaSerial {
 public:
  std::deque<uint8_t> rx;
  std::vector<std::vector<uint8_t> > tx;
  TasmotaSerial(int, int, int) {}
  bool begin(uint32_t) { return true; }
  bool hardwareSerial() { return true; }
  int available() { return int(rx.size()); }
  int read() {
    if (rx.empty()) { return -1; }
    int result = rx.front();
    rx.pop_front();
    return result;
  }
  size_t write(const uint8_t *data, size_t length) {
    tx.emplace_back(data, data + length);
    return length;
  }
};
