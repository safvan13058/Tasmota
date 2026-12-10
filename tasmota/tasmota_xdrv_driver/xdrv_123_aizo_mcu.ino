/*
  xdrv_123_aizo_mcu.ino - Aizo switch MCU support for Tasmota

  Copyright (C) 2026
  SPDX-License-Identifier: GPL-3.0-or-later

  Assign Aizo Rx/Tx on a Generic module with no other relays/light drivers.
  PowerN, Timer, PulseTime, PowerOnState and Rules are handled by Tasmota.
  Only binary switch nodes are supported, not fan speeds or motor movement.
*/

#ifdef USE_AIZO_MCU
#define XDRV_123 123

#include <TasmotaSerial.h>
#include "aizo_mcu_protocol.h"

#ifndef AIZO_MCU_BAUDRATE
#define AIZO_MCU_BAUDRATE 115200
#endif
#ifndef AIZO_MCU_RELAY_MAP
#define AIZO_MCU_RELAY_MAP "1"
#endif

TasmotaSerial *AizoSerial = nullptr;

struct {
  AizoMcuProtocol::Parser parser;
  uint8_t nodes[AizoMcuProtocol::kMaxNodes];
  uint8_t count = 0;
  uint8_t feedback_channel = 0;
  bool feedback_on = false;
  bool active = false;
  bool initial_sync = true;
  bool discover = false;
  power_t desired = 0;
  power_t pending = 0;
  uint32_t last_byte = 0;
  uint32_t ready_at = 0;
} Aizo;

#ifdef USE_UFILESYS
const char kAizoMapFile[] = "/.aizo-map";
#endif

power_t AizoMask(void) {
  return (1UL << Aizo.count) - 1;
}

void AizoMapResponse(const uint8_t *nodes, uint8_t count, bool restart) {
  Response_P(PSTR("{\"AizoMap\":{\"Nodes\":["));
  for (uint32_t i = 0; i < count; i++) {
    ResponseAppend_P(PSTR("%s%u"), i ? "," : "", nodes[i]);
  }
  ResponseAppend_P(PSTR("],\"RestartRequired\":%s}}"), restart ? "true" : "false");
}

bool AizoModuleInit(void) {
  if (!PinUsed(GPIO_AIZO_RX) || !PinUsed(GPIO_AIZO_TX)) { return false; }
  if (TasmotaGlobal.devices_present) {
    AddLog(LOG_LEVEL_ERROR, PSTR("AIZ: Use a Generic module without other relays"));
    return false;
  }
  if (!AizoMcuProtocol::ParseMap(AIZO_MCU_RELAY_MAP, Aizo.nodes, Aizo.count)) {
    AddLog(LOG_LEVEL_ERROR, PSTR("AIZ: Invalid AIZO_MCU_RELAY_MAP"));
    return false;
  }
#ifdef USE_UFILESYS
  if (TfsFileExists(kAizoMapFile) &&
      !AizoMcuProtocol::ParseMap(TfsLoadString(kAizoMapFile).c_str(), Aizo.nodes, Aizo.count)) {
    // Do not silently apply a different relay map after damaged configuration.
    AddLog(LOG_LEVEL_ERROR, PSTR("AIZ: Invalid saved map; driver disabled"));
    return false;
  }
#endif
  UpdateDevicesPresent(Aizo.count);
  Aizo.active = true;
  return true;  // Claim the module; native GPIO relay/light initialization must not replace it.
}

void AizoInit(void) {
  AizoSerial = new TasmotaSerial(Pin(GPIO_AIZO_RX), Pin(GPIO_AIZO_TX), 2);
  if (!AizoSerial || !AizoSerial->begin(AIZO_MCU_BAUDRATE)) {
    delete AizoSerial;
    AizoSerial = nullptr;
    AddLog(LOG_LEVEL_ERROR, PSTR("AIZ: UART initialization failed"));
    return;
  }
  if (AizoSerial->hardwareSerial()) { ClaimSerial(); }
  Aizo.ready_at = millis() + 1000;  // Allow the external MCU to boot before restoring native power state.
  Aizo.pending = AizoMask();
  AddLog(LOG_LEVEL_INFO, PSTR("AIZ: %u switches, %u baud"), Aizo.count, AIZO_MCU_BAUDRATE);
}

void AizoSendPending(bool single) {
  // OFFs precede ONs, including changes produced by native interlocks.
  for (uint32_t pass = 0; pass < 2; pass++) {
    for (uint32_t i = 0; i < Aizo.count; i++) {
      power_t mask = 1UL << i;
      bool on = bool(Aizo.desired & mask);
      if (!(Aizo.pending & mask) || on != bool(pass)) { continue; }
      uint8_t frame[8];
      AizoMcuProtocol::BuildPowerFrame(Aizo.nodes[i], on, Aizo.initial_sync ? 0 : 4, frame);
      AizoSerial->write(frame, sizeof(frame));
      Aizo.pending &= ~mask;
      if (single) { return; }
    }
  }
}

bool AizoSetPower(void) {
  power_t desired = power_t(XdrvMailbox.index) & AizoMask();
  Aizo.pending |= desired ^ Aizo.desired;
  Aizo.desired = desired;
  if (Aizo.feedback_channel) {
    power_t mask = 1UL << (Aizo.feedback_channel - 1);
    if (bool(desired & mask) == Aizo.feedback_on) { Aizo.pending &= ~mask; }
  }
  // Do not coalesce normal ON/OFF transitions: native short PulseTime and blink
  // actions must reach the MCU even when both occur within a scheduler tick.
  if (AizoSerial && !Aizo.initial_sync) { AizoSendPending(false); }
  return true;
}

void AizoModelReceived(const uint8_t *frame) {
  const uint8_t counts[] = {frame[10], frame[6], frame[7], frame[8], frame[9], frame[12], frame[13],
                           uint8_t(frame[11] == 255 ? 0 : 1)};
  uint32_t total = 0;
  for (uint32_t i = 0; i < sizeof(counts); i++) {
    if (counts[i] > 16) { return; }
    total += counts[i];
  }
  if (total > AizoMcuProtocol::kMaxNodes) { return; }
  Response_P(PSTR("{\"AizoModel\":{\"Firmware\":%u,\"AC\":%u,\"Lights\":%u,\"Fans\":%u,"
                   "\"Curtains\":%u,\"Sockets\":%u,\"Gates\":%u,\"Thermostats\":%u,\"Bells\":%u,"
                   "\"SuggestedMap\":["),
             frame[2], counts[0], counts[1], counts[2], counts[3], counts[4], counts[5], counts[6], counts[7]);
  uint32_t node = 0;
  bool first = true;
  for (uint32_t group = 0; group < sizeof(counts); group++) {
    for (uint32_t j = 0; j < counts[group]; j++) {
      node++;
      if (group == 0 || group == 1 || group == 4 || group == 7) {
        ResponseAppend_P(PSTR("%s%u"), first ? "" : ",", node);
        first = false;
      }
    }
  }
  ResponseAppend_P(PSTR("]}}"));
  MqttPublishPrefixTopic_P(RESULT_OR_TELE, PSTR("AizoModel"));
}

void AizoFrameReceived(const uint8_t *frame, uint8_t size) {
  if (frame[1] == 0x03) {
    if (size >= 15) { AizoModelReceived(frame); }
    return;
  }
  if (size != 8 || Aizo.initial_sync) { return; }
  // Binary status reports use 00/01/FF. Do not interpret fan speeds as relay states.
  if (frame[4] != 0 && frame[4] != 1 && frame[4] != 255) { return; }
  if (frame[5] == 25 || frame[5] == 50 || frame[5] == 75 || frame[5] == 100 || frame[5] == 150) { return; }
  for (uint32_t i = 0; i < Aizo.count; i++) {
    if (frame[3] != Aizo.nodes[i]) { continue; }
    power_t mask = 1UL << i;
    bool on = frame[4] != 0;
    // Source 4 is an echo of our command, not a new touch. A delayed ON echo
    // must not turn the relay back on after native PulseTime has turned it off.
    // Source 0 is an MCU reboot: restore Tasmota's current requested state.
    if (frame[6] == 4 || frame[6] == 0) {
      if (bool(Aizo.desired & mask) != on) { Aizo.pending |= mask; }
      else { Aizo.pending &= ~mask; }
      return;
    }
    Aizo.feedback_channel = i + 1;
    Aizo.feedback_on = on;
    // Avoid restarting PulseTime on duplicate reports/command echoes.
    if (bool(TasmotaGlobal.power & mask) != on) {
      ExecuteCommandPower(i + 1, on ? POWER_ON : POWER_OFF, SRC_SWITCH);
    }
    Aizo.feedback_channel = 0;
    // Respect native power locks/interlocks/always-on, even if the MCU disagrees.
    if (bool(Aizo.desired & mask) != on) { Aizo.pending |= mask; }
    else { Aizo.pending &= ~mask; }
    return;
  }
}

void AizoSerialInput(void) {
  uint32_t now = millis();
  if (Aizo.parser.length && uint32_t(now - Aizo.last_byte) >= 100) { Aizo.parser.Reset(); }
  // Bound work per loop so a busy UART cannot starve Wi-Fi, rules or timers.
  for (uint32_t budget = 0; budget < 64 && AizoSerial->available(); budget++) {
    int value = AizoSerial->read();
    if (value < 0) { break; }
    Aizo.last_byte = millis();
    uint8_t size = Aizo.parser.Push(uint8_t(value));
    if (size) { AizoFrameReceived(Aizo.parser.frame, size); }
  }
}

void AizoEvery100ms(void) {
  if (int32_t(millis() - Aizo.ready_at) < 0) { return; }
  if (Aizo.pending) {
    // Pace startup restoration without adding delay()/flush() to the main loop.
    AizoSendPending(true);
  } else {
    Aizo.initial_sync = false;
    if (Aizo.discover) {
      const uint8_t query[] = {'{', 0x03, '}'};
      AizoSerial->write(query, sizeof(query));
      Aizo.discover = false;
    }
  }
}

void CmndAizoMap(void) {
  if (!XdrvMailbox.data_len) { AizoMapResponse(Aizo.nodes, Aizo.count, false); return; }
  uint8_t nodes[AizoMcuProtocol::kMaxNodes];
  uint8_t count = 0;
  if (!AizoMcuProtocol::ParseMap(XdrvMailbox.data, nodes, count)) {
    ResponseCmndChar(PSTR("Use unique node IDs 1..20, separated by commas"));
    return;
  }
#ifdef USE_UFILESYS
  // Save to a temporary file before replacing the map used at the next boot.
  const char temporary[] = "/.aizo-map.tmp";
  if (!TfsSaveFile(temporary, reinterpret_cast<const uint8_t *>(XdrvMailbox.data), strlen(XdrvMailbox.data)) ||
      TfsLoadString(temporary) != XdrvMailbox.data ||
      !TfsRenameFile(temporary, kAizoMapFile)) {
    ResponseCmndChar(PSTR("Cannot save map: filesystem unavailable or write failed"));
    return;
  }
  AizoMapResponse(nodes, count, true);
  TasmotaGlobal.restart_flag = 2;
#else
  ResponseCmndChar(PSTR("Enable USE_UFILESYS or set AIZO_MCU_RELAY_MAP at build time"));
#endif
}

void CmndAizoDiscover(void) {
  if (!AizoSerial) { ResponseCmndChar(PSTR("UART unavailable")); return; }
  Aizo.discover = true;
  ResponseCmndDone();
}

const char kAizoCommands[] PROGMEM = "Aizo|Map|Discover";
void (* const AizoCommands[])(void) PROGMEM = { &CmndAizoMap, &CmndAizoDiscover };

bool Xdrv123(uint32_t function) {
  if (function == FUNC_MODULE_INIT) { return AizoModuleInit(); }
  if (!Aizo.active) { return false; }
  switch (function) {
    case FUNC_PRE_INIT:
      AizoInit();
      break;
    case FUNC_SET_DEVICE_POWER:
      return AizoSetPower();
    case FUNC_LOOP:
    case FUNC_SLEEP_LOOP:
      if (AizoSerial) { AizoSerialInput(); }
      break;
    case FUNC_EVERY_100_MSECOND:
      if (AizoSerial) { AizoEvery100ms(); }
      break;
    case FUNC_COMMAND:
      return DecodeCommand(kAizoCommands, AizoCommands);
    case FUNC_RESET_SETTINGS:
#ifdef USE_UFILESYS
      TfsDeleteFile(kAizoMapFile);
#endif
      break;
    case FUNC_ACTIVE:
      return AizoSerial != nullptr;
  }
  return false;
}
#endif  // USE_AIZO_MCU
