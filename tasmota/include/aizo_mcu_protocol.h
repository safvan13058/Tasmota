/* Aizo MCU wire helpers. No Arduino dependencies, so framing can be tested on a host. */
#ifndef AIZO_MCU_PROTOCOL_H_
#define AIZO_MCU_PROTOCOL_H_

#include <stdint.h>
#include <stddef.h>
#include <string.h>

namespace AizoMcuProtocol {

static const uint8_t kMaxNodes = 20;
static const uint8_t kMaxFrame = 23;

inline bool ParseMap(const char *text, uint8_t *nodes, uint8_t &count) {
  uint8_t parsed[kMaxNodes];
  uint8_t length = 0;
  uint32_t used = 0;
  if (!text) { return false; }
  while (true) {
    while (*text == ' ' || *text == '\t') { text++; }
    if (*text < '0' || *text > '9' || length == kMaxNodes) { return false; }
    uint32_t node = 0;
    do {
      node = node * 10 + (*text++ - '0');
      if (node > kMaxNodes) { return false; }
    } while (*text >= '0' && *text <= '9');
    if (!node || (used & (1UL << (node - 1)))) { return false; }
    used |= 1UL << (node - 1);
    parsed[length++] = node;
    while (*text == ' ' || *text == '\t') { text++; }
    if (!*text) { break; }
    if (*text++ != ',') { return false; }
  }
  memcpy(nodes, parsed, length);
  count = length;
  return true;
}

inline void BuildPowerFrame(uint8_t node, bool on, uint8_t source, uint8_t *frame) {
  const uint8_t initial[] = {'{', 0x00, 0x02, node, uint8_t(on ? 0xFF : 0x00), 0xFF, source, '}'};
  memcpy(frame, initial, sizeof(initial));
}

class Parser {
 public:
  uint8_t frame[kMaxFrame] = {};
  uint8_t length = 0;

  void Reset() { length = 0; }

  // Returns a complete frame's length. The frame remains valid until the next Push().
  uint8_t Push(uint8_t value) {
    if (!length) {
      if (value == '{') { frame[length++] = value; }
      return 0;
    }
    frame[length++] = value;
    if (length == 2 && frame[1] != 0x00 && frame[1] != 0x03) {
      Resync();
    } else if (frame[1] == 0x00 && length == 8) {
      if (value == '}') { length = 0; return 8; }
      Resync();
    } else if (frame[1] == 0x03 && length >= 15 && value == '}') {
      uint8_t size = length;
      length = 0;
      return size;
    } else if (length == kMaxFrame) {
      Resync();
    }
    return 0;
  }

 private:
  void Resync() {
    for (uint8_t i = 1; i < length; i++) {
      if (frame[i] == '{' && (i + 1 == length || frame[i + 1] == 0x00 || frame[i + 1] == 0x03)) {
        length -= i;
        memmove(frame, frame + i, length);
        return;
      }
    }
    length = 0;
  }
};

}  // namespace AizoMcuProtocol
#endif  // AIZO_MCU_PROTOCOL_H_
