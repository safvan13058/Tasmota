// Native contract tests: compile this file, not a copy/reimplementation of the driver.
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include <stdint.h>

#define USE_AIZO_MCU
#ifdef TEST_WITH_FILESYSTEM
#define USE_UFILESYS
#endif
#define AIZO_MCU_RELAY_MAP "1,3,20"
#define PROGMEM
#define PSTR(value) value
using String = std::string;
using power_t = uint32_t;
enum { GPIO_AIZO_RX, GPIO_AIZO_TX };
enum { LOG_LEVEL_ERROR, LOG_LEVEL_INFO, RESULT_OR_TELE, POWER_OFF = 0, POWER_ON = 1, SRC_SWITCH = 10 };
enum { FUNC_MODULE_INIT, FUNC_PRE_INIT, FUNC_SET_DEVICE_POWER, FUNC_LOOP, FUNC_SLEEP_LOOP,
       FUNC_EVERY_100_MSECOND, FUNC_COMMAND, FUNC_RESET_SETTINGS, FUNC_ACTIVE };

struct { power_t power = 0; uint8_t devices_present = 0; uint8_t restart_flag = 0; } TasmotaGlobal;
struct { uint32_t index = 0; int32_t payload = 0; size_t data_len = 0; char *data = nullptr; } XdrvMailbox;
static uint32_t now_ms = 0;
static bool pins_used = true;
static bool claimed = false;
static bool interlock = false;
static power_t locked = 0;
static uint32_t feedback_calls = 0;
static std::string response;
static std::string published;
static std::map<std::string, std::string> files;
static bool disk_available = true;

uint32_t millis() { return now_ms; }
bool PinUsed(uint32_t) { return pins_used; }
int Pin(uint32_t pin) { return pin; }
void ClaimSerial() { claimed = true; }
void AddLog(uint32_t, const char *, ...) {}
void UpdateDevicesPresent(uint32_t count) { TasmotaGlobal.devices_present += count; }
void FormatResponse(bool append, const char *format, va_list args) {
  char text[2048];
  vsnprintf(text, sizeof(text), format, args);
  if (append) { response += text; } else { response = text; }
}
void Response_P(const char *format, ...) {
  va_list args; va_start(args, format); FormatResponse(false, format, args); va_end(args);
}
void ResponseAppend_P(const char *format, ...) {
  va_list args; va_start(args, format); FormatResponse(true, format, args); va_end(args);
}
void ResponseCmndChar(const char *text) { response = text; }
void ResponseCmndDone() { response = "Done"; }
void MqttPublishPrefixTopic_P(uint32_t, const char *) { published = response; }
bool DecodeCommand(const char *, void (* const *)(void)) { return false; }
String TfsLoadString(const char *name) { return files[name]; }
bool TfsFileExists(const char *name) { return files.count(name) != 0; }
bool TfsSaveFile(const char *name, const uint8_t *data, uint32_t size) {
  if (!disk_available) { return false; }
  files[name] = std::string(reinterpret_cast<const char *>(data), size);
  return true;
}
bool TfsRenameFile(const char *from, const char *to) {
  if (!disk_available) { return false; }
  files[to] = files[from]; files.erase(from); return true;
}
void TfsDeleteFile(const char *name) { files.erase(name); }
void ExecuteCommandPower(uint32_t device, uint32_t state, uint32_t source);

#include "../../tasmota/tasmota_xdrv_driver/xdrv_123_aizo_mcu.ino"

// The native power API contract. Real Timer/PulseTime/Rules are intentionally not
// reimplemented here: all sources enter the same driver's power hook.
void NativePower(power_t power, uint32_t source) {
  TasmotaGlobal.power = power;
  XdrvMailbox.index = power;
  XdrvMailbox.payload = source;
  assert(Xdrv123(FUNC_SET_DEVICE_POWER));
}
void ExecuteCommandPower(uint32_t device, uint32_t state, uint32_t source) {
  feedback_calls++;
  power_t mask = 1UL << (device - 1);
  if (locked & mask) { return; }
  power_t power = TasmotaGlobal.power;
  if (state) { power = interlock ? mask : power | mask; } else { power &= ~mask; }
  NativePower(power, source);
}

void Reset() {
  delete AizoSerial; AizoSerial = nullptr;
  Aizo = {};
  TasmotaGlobal = {};
  XdrvMailbox = {};
  now_ms = 0; pins_used = true; claimed = false; interlock = false;
  locked = 0; feedback_calls = 0; response.clear(); published.clear(); files.clear(); disk_available = true;
}
void Tick() { now_ms += 100; Xdrv123(FUNC_EVERY_100_MSECOND); }
void Start(power_t initial = 0) {
  Reset();
  assert(Xdrv123(FUNC_MODULE_INIT));
  assert(TasmotaGlobal.devices_present == 3);
  Xdrv123(FUNC_PRE_INIT);
  assert(claimed && Xdrv123(FUNC_ACTIVE));
  NativePower(initial, 0);
  assert(AizoSerial->tx.empty());
  now_ms = 900;
  for (uint32_t i = 0; i < 5; i++) { Tick(); }
  assert(!Aizo.initial_sync && Aizo.pending == 0);
  assert(AizoSerial->tx.size() == 3);
  AizoSerial->tx.clear();
}
void Receive(const std::vector<uint8_t> &frame) {
  AizoSerial->rx.insert(AizoSerial->rx.end(), frame.begin(), frame.end());
  Xdrv123(FUNC_LOOP);
}
std::vector<uint8_t> State(uint8_t node, uint8_t state, uint8_t value = 255) {
  return {'{', 0x00, 0x02, node, state, value, 1, '}'};
}
void CommandMap(const char *map) {
  XdrvMailbox.data = const_cast<char *>(map);
  XdrvMailbox.data_len = strlen(map);
  CmndAizoMap();
}

void TestWireAndMap() {
  uint8_t nodes[20] = {};
  uint8_t count = 0;
  assert(AizoMcuProtocol::ParseMap("1, 3,20", nodes, count) && count == 3 && nodes[2] == 20);
  for (const char *bad : {"", "0", "21", "1,1", "1,", ",1", "1,,2", "1;2", "-1", "1 2", "999999999999999"}) {
    assert(!AizoMcuProtocol::ParseMap(bad, nodes, count));
    assert(count == 3 && nodes[2] == 20);  // Invalid input is transactional.
  }
  uint8_t frame[8];
  AizoMcuProtocol::BuildPowerFrame(1, true, 4, frame);
  const uint8_t expected[] = {0x7B, 0, 2, 1, 255, 255, 4, 0x7D};
  assert(memcmp(frame, expected, 8) == 0);

  AizoMcuProtocol::Parser parser;
  // A '}' inside a fixed-length binary payload must not terminate a frame.
  const uint8_t embedded[] = {'{', 0, 2, 1, '}', '{', 1, '}'};
  for (uint32_t i = 0; i < 8; i++) { assert(parser.Push(embedded[i]) == (i == 7 ? 8 : 0)); }
  // Resynchronize a truncated packet when followed by a real frame.
  parser.Push('{'); parser.Push(0); parser.Push(2);
  uint32_t completed = 0;
  for (uint8_t byte : expected) { completed += parser.Push(byte) != 0; }
  assert(completed == 1);
  uint32_t seed = 1234;
  for (uint32_t i = 0; i < 100000; i++) {
    seed = seed * 1664525U + 1013904223U;
    parser.Push(uint8_t(seed >> 24));
    assert(parser.length < AizoMcuProtocol::kMaxFrame);
  }
}

void TestNativePower() {
  Start(5);  // Native PowerOnState is restored, including the high mapped node.
  assert(Aizo.desired == 5);
  NativePower(7, 77);  // A web/MQTT/rule/timer source uses the same API.
  assert(AizoSerial->tx.size() == 1 && AizoSerial->tx[0][3] == 3 && AizoSerial->tx[0][4] == 255);
  NativePower(5, 78);  // A short PulseTime OFF must not coalesce with the ON.
  assert(AizoSerial->tx.size() == 2 && AizoSerial->tx[1][4] == 0);
  NativePower(5, 78);
  assert(AizoSerial->tx.size() == 2);  // No redundant UART writes.

  auto stale_echo = State(3, 255);
  stale_echo[6] = 4;
  Receive(stale_echo);
  assert(TasmotaGlobal.power == 5 && feedback_calls == 0);
  Tick();
  assert(AizoSerial->tx.back()[3] == 3 && AizoSerial->tx.back()[4] == 0);

  AizoSerial->tx.clear();
  NativePower(2, 79);
  assert(AizoSerial->tx.size() == 3);
  assert(AizoSerial->tx[0][4] == 0 && AizoSerial->tx[1][4] == 0 && AizoSerial->tx[2][4] == 255);
}

void TestFeedback() {
  Start();
  auto report = State(3, 255);
  Receive(std::vector<uint8_t>(report.begin(), report.begin() + 4));
  assert(TasmotaGlobal.power == 0);
  Receive(std::vector<uint8_t>(report.begin() + 4, report.end()));
  assert(TasmotaGlobal.power == 2 && feedback_calls == 1 && AizoSerial->tx.empty());
  Receive(report);
  assert(feedback_calls == 1);  // Duplicate feedback must not restart native PulseTime.
  Receive(State(0, 1)); Receive(State(21, 1)); Receive(State(2, 1));
  Receive(State(1, 25)); Receive(State(1, 255, 50));
  assert(TasmotaGlobal.power == 2 && feedback_calls == 1);

  // Faceplate action can cause Tasmota to turn OFF another interlocked channel;
  // only the reported channel is suppressed, not those other native changes.
  interlock = true;
  Receive(State(1, 1));
  assert(TasmotaGlobal.power == 1 && AizoSerial->tx.size() == 1);
  assert(AizoSerial->tx[0][3] == 3 && AizoSerial->tx[0][4] == 0);

  AizoSerial->tx.clear();
  locked = 1;
  Receive(State(1, 0));
  Tick();
  assert(TasmotaGlobal.power == 1 && AizoSerial->tx.size() == 1 && AizoSerial->tx[0][4] == 255);

  // The parser discards a timed-out partial frame, then accepts the next one.
  Receive({'{', 0, 2}); now_ms += 101; Receive(State(1, 1));
  assert(Aizo.parser.length == 0);
}

void TestDiscoveryAndConfig() {
  Start();
  CmndAizoDiscover(); Tick();
  assert(AizoSerial->tx.size() == 1 && AizoSerial->tx[0] == std::vector<uint8_t>({'{', 3, '}'}));
  std::vector<uint8_t> model(15, 0);
  model[0] = '{'; model[1] = 3; model[2] = 2; model[6] = 2; model[7] = 1; model[9] = 1;
  model[11] = 255; model[14] = '}';
  Receive(model);
  assert(published.find("\"SuggestedMap\":[1,2,4]") != std::string::npos);
  std::string valid_model = published;
  model[6] = 17;
  Receive(model);
  assert(published == valid_model);  // Reject impossible model counts.
  assert(Aizo.count == 3 && Aizo.nodes[1] == 3 && TasmotaGlobal.restart_flag == 0);
  CommandMap("1,1");
  assert(TasmotaGlobal.restart_flag == 0);
  CommandMap("2,4");
#ifdef USE_UFILESYS
  assert(files[kAizoMapFile] == "2,4" && TasmotaGlobal.restart_flag == 2);
  assert(Aizo.count == 3 && Aizo.nodes[1] == 3);  // No live relay renumbering.
  disk_available = false; TasmotaGlobal.restart_flag = 0;
  CommandMap("5");
  assert(TasmotaGlobal.restart_flag == 0 && files[kAizoMapFile] == "2,4");
  // Emulate a reboot, preserving only the driver's saved map.
  delete AizoSerial; AizoSerial = nullptr; Aizo = {}; TasmotaGlobal = {};
  assert(Xdrv123(FUNC_MODULE_INIT));
  assert(Aizo.count == 2 && Aizo.nodes[0] == 2 && Aizo.nodes[1] == 4);
  Xdrv123(FUNC_RESET_SETTINGS);
  assert(files.count(kAizoMapFile) == 0);
  Reset(); files[kAizoMapFile] = "corrupt";
  assert(!Xdrv123(FUNC_MODULE_INIT) && !Aizo.active);
  Reset(); files[kAizoMapFile] = "";
  assert(!Xdrv123(FUNC_MODULE_INIT) && !Aizo.active);
#else
  assert(response.find("USE_UFILESYS") != std::string::npos && TasmotaGlobal.restart_flag == 0);
#endif
  Reset(); pins_used = false;
  assert(!Xdrv123(FUNC_MODULE_INIT));
  Reset(); TasmotaGlobal.devices_present = 1;
  assert(!Xdrv123(FUNC_MODULE_INIT));
}

void TestTwentyChannels() {
#ifdef USE_UFILESYS
  Reset();
  files[kAizoMapFile] = "1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20";
  assert(Xdrv123(FUNC_MODULE_INIT));
  Xdrv123(FUNC_PRE_INIT);
  const power_t highest = 1UL << 19;
  NativePower(highest, 0);
  Receive(State(20, 0));  // Boot feedback must not defeat native PowerOnState.
  assert(TasmotaGlobal.power == highest && feedback_calls == 0);
  now_ms = 900;
  for (uint32_t i = 0; i < 21; i++) { Tick(); }
  assert(AizoSerial->tx.size() == 20 && !Aizo.initial_sync);
  assert(AizoSerial->tx.back()[3] == 20 && AizoSerial->tx.back()[4] == 255);
  AizoSerial->tx.clear();
  NativePower(0, 88);
  assert(AizoSerial->tx.size() == 1 && AizoSerial->tx[0][3] == 20 && AizoSerial->tx[0][4] == 0);
  AizoSerial->tx.clear();
  Receive(State(20, 1));
  assert(TasmotaGlobal.power == highest && AizoSerial->tx.empty());
#endif
}

int main() {
  TestWireAndMap(); TestNativePower(); TestFeedback(); TestDiscoveryAndConfig(); TestTwentyChannels(); Reset();
  puts("Aizo MCU: wire, mapping, native power, feedback, discovery and configuration tests passed");
}
