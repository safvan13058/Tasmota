/* Zigbee MQTT admission: a new IEEE address needs an explicit approval. */
#ifdef USE_ZIGBEE

const uint8_t ZB_PAIR_SLOTS = 8;
const uint32_t ZB_PAIR_TIMEOUT_MS = 30000;

struct ZbPairCandidate {
  uint64_t ieee = 0;
  uint16_t shortaddr = 0;
  uint32_t deadline = 0;
  bool rejected = false;
};

ZbPairCandidate zb_pair_candidates[ZB_PAIR_SLOTS];

void ZbPairLeave(uint16_t shortaddr) {
#ifdef USE_ZIGBEE_ZNP
  SBuffer buf(14);
  buf.add8(Z_SREQ | Z_ZDO);
  buf.add8(ZDO_MGMT_LEAVE_REQ);
  buf.add16(shortaddr);
  buf.add64(0);
  buf.add8(0);  // no rejoin, keep children
  ZigbeeZNPSend(buf.getBuffer(), buf.len());
#endif
#ifdef USE_ZIGBEE_EZSP
  SBuffer buf(10);
  buf.add64(0);
  buf.add8(0);
  EZ_SendZDO(shortaddr, ZDO_MGMT_LEAVE_REQ, buf.getBuffer(), buf.len());
#endif
}

// Forget only the matching IEEE device; short addresses can be reused by another device.
void ZbPairForget(uint64_t ieee) {
  const Z_Device &device = zigbee_devices.findLongAddr(ieee);
  if (device.valid() && device.shortaddr != BAD_SHORTADDR && device.shortaddr != 0) {
    uint16_t shortaddr = device.shortaddr;
    if (zigbee_devices.removeDevice(shortaddr)) {
      saveZigbeeDevices();
    }
  }
}

void ZbPairPublish(const char *state, uint64_t ieee, uint16_t shortaddr) {
  Response_P(PSTR("{\"ZbPair\":{\"IEEEAddr\":\"0x%_X\",\"ShortAddr\":\"0x%04X\",\"State\":\"%s\"}}"),
             &ieee, shortaddr, state);
  MqttPublishPrefixTopicRulesProcess_P(RESULT_OR_TELE, PSTR("ZbPair"));
}

// Returns true while a new device is pending or rejected. Previously saved devices remain trusted.
bool ZbPairGate(uint16_t shortaddr, uint64_t ieee) {
  if (!ieee || shortaddr == BAD_SHORTADDR) { return true; }
  for (auto &candidate : zb_pair_candidates) {
    if (candidate.ieee == ieee) {
      candidate.shortaddr = shortaddr;
      if (candidate.rejected) { ZbPairLeave(shortaddr); }
      return true;
    }
  }
  if (!zigbee.permit_end_time || zigbee_devices.findLongAddr(ieee).valid()) { return false; }
  for (auto &candidate : zb_pair_candidates) {
    if (!candidate.ieee) {
      candidate.ieee = ieee;
      candidate.shortaddr = shortaddr;
      candidate.deadline = millis() + ZB_PAIR_TIMEOUT_MS;
      candidate.rejected = false;
      ZbPairPublish("Pending", ieee, shortaddr);
      return true;
    }
  }
  // A full queue must never admit a new device.
  ZbPairLeave(shortaddr);
  ZbPairForget(ieee);
  ZbPairPublish("RejectedFull", ieee, shortaddr);
  return true;
}

bool ZbPairBlockedShortAddr(uint16_t shortaddr) {
  for (const auto &candidate : zb_pair_candidates) {
    if (candidate.ieee && candidate.shortaddr == shortaddr) { return true; }
  }
  return false;
}

void ZbPairUpdate(void) {
  for (auto &candidate : zb_pair_candidates) {
    if (candidate.ieee && !candidate.rejected &&
        (int32_t)(millis() - candidate.deadline) >= 0) {
      candidate.rejected = true;
      ZbPairLeave(candidate.shortaddr);
      ZbPairForget(candidate.ieee);
      ZbPairPublish("TimedOut", candidate.ieee, candidate.shortaddr);
    }
  }
}

void ZbPairReset(void) {
  for (auto &candidate : zb_pair_candidates) { candidate = ZbPairCandidate(); }
}

void ZbPairDecision(bool approve) {
  if (zigbee.init_phase) { ResponseCmndChar_P(PSTR(D_ZIGBEE_NOT_STARTED)); return; }
  const char *value = XdrvMailbox.data;
  if (!value || !*value) { ResponseCmndChar_P(PSTR("IEEE address required")); return; }
  char *end = nullptr;
  uint64_t ieee = strtoull(value, &end, 0);
  if (!ieee || end == value || *end) { ResponseCmndChar_P(PSTR("Invalid IEEE address")); return; }
  for (auto &candidate : zb_pair_candidates) {
    if (candidate.ieee == ieee && !candidate.rejected) {
      if (approve && (int32_t)(millis() - candidate.deadline) >= 0) { break; }
      uint16_t shortaddr = candidate.shortaddr;
      if (approve) {
        zigbee_devices.updateDevice(shortaddr, ieee);
        saveZigbeeDevices();
        Z_SendActiveEpReq(shortaddr);
        ZbPairPublish("Accepted", ieee, shortaddr);
        candidate = ZbPairCandidate();
      } else {
        candidate.rejected = true;
        ZbPairLeave(shortaddr);
        ZbPairForget(ieee);
        ZbPairForget(shortaddr);
        ZbPairPublish("Rejected", ieee, shortaddr);
      }
      ResponseCmndDone();
      return;
    }
  }
  ResponseCmndChar_P(PSTR("No pending pairing request"));
}

void CmndZbPairApprove(void) { ZbPairDecision(true); }
void CmndZbPairReject(void) { ZbPairDecision(false); }

#endif // USE_ZIGBEE
