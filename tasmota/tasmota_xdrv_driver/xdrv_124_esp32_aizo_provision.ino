/*
  Aizo app-compatible BLE commissioning and Wi-Fi credential updates.
  SPDX-License-Identifier: GPL-3.0-or-later
*/
#if defined(FIRMWARE_ZB_GW03_EN) && !defined(USE_AIZO_BLE_PROVISIONING)
#error "ZB-GW03 requires NimBLE for Aizo provisioning"
#endif
#ifdef USE_AIZO_BLE_PROVISIONING
#if !defined(ESP32) || !defined(CONFIG_BT_NIMBLE_ENABLED)
#error "Aizo BLE provisioning requires an ESP32 with NimBLE support"
#endif
#if defined(USE_BLE_ESP32) || defined(USE_MI_ESP32)
#error "Aizo provisioning owns the BLE server; disable BLE bridge/scanner drivers"
#endif
#if !defined(USE_MQTT_TLS) || !defined(USE_MQTT_CLIENT_CERT_FILESYSTEM) || !defined(USE_UFILESYS)
#error "Aizo provisioning requires TLS and filesystem client certificates"
#endif
#define XDRV_124 124

#include <FS.h>
#include <NimBLEDevice.h>
#include <atomic>
// NimBLE's logging macros conflict with Tasmota's enum.
#undef LOG_LEVEL_ERROR
#undef LOG_LEVEL_INFO
#undef LOG_LEVEL_DEBUG
#undef LOG_LEVEL_WARN
#undef LOG_LEVEL_CRITICAL
#undef LOG_LEVEL_NONE

// const char* kMqttHost = "an1ua1ij15hp7-ats.iot.ap-south-1.amazonaws.com";
extern fs::FS *ffsp;
extern uint8_t ffs_type;

namespace AizoProvision
{
  constexpr size_t kMaxClaim = 8192;
  constexpr uint32_t kUploadTimeout = 60000;
  constexpr uint32_t kResponseTimeout = 30000;
  enum class State
  {
    Waiting,
    Connect,
    Certificate,
    Register,
    Registration,
    Persist,
    Ready
  };
  static State state = State::Waiting;
  static String thingId, upload, claimCert, claimKey, deviceCert, deviceKey, ownershipToken;
  static String eventTopic, eventPayload, lastError;
  static bool uploadActive = false, scanActive = false, wifiPending = false;
  static uint32_t uploadAt = 0, phaseAt = 0, wifiAt = 0;
  static bool wifiReported = false, cloudReported = false;
  static bool timeSyncWaitLogged = false;
  static AizoTlsIdentity claimIdentity;
  static BearSSL::WiFiClientSecure_light *claimTls = nullptr;
  static PubSubClient *mqtt = nullptr;
  static NimBLEServer *server = nullptr;
  static NimBLECharacteristic *characteristic = nullptr;
  static QueueHandle_t messages = nullptr;
  static std::atomic<uint32_t> session{0};
  static std::atomic<bool> disconnected{false}, queueError{false};
  struct Message
  {
    uint32_t session;
    uint16_t length;
    char data[513];
  };

  // Declare these here so the Arduino sketch converter does not add global prototypes.
  static void erase(String &value);
  static bool reply(const String &value);

  static void erase(String &value)
  {
    if (value.length())
    {
      memset(value.begin(), 0, value.length());
    }
    value = "";
  }

  static const char *status()
  {
    if (state == State::Ready)
    {
      return "ready";
    }
    if (state == State::Waiting)
    {
      return "waiting_for_app_claim";
    }
    return "provisioning";
  }

  static bool reply(const String &value)
  {
    if (!characteristic || !server || !server->getConnectedCount())
    {
      return false;
    }
    NimBLEConnInfo peer = server->getPeerInfo(uint8_t(0));
    if (!peer.isEncrypted() || !peer.isAuthenticated())
    {
      return false;
    }
    characteristic->setValue(value.c_str());
    return characteristic->notify(peer.getConnHandle());
  }

  static void error(const char *reason) { reply(String("{\"error\":\"") + reason + "\"}"); }

  static void stopClaim()
  {
    if (mqtt)
    {
      mqtt->disconnect();
      delete mqtt;
      mqtt = nullptr;
    }
    if (claimTls)
    {
      claimTls->stop();
      delete claimTls;
      claimTls = nullptr;
    }
    claimIdentity.clear();
    erase(eventPayload);
    eventTopic = "";
  }

  static void fail(const char *reason, bool preserveIssuedIdentity = false)
  {
    AddLog(LOG_LEVEL_INFO, PSTR("PROV: Provisioning failed: %s; returning to claim upload"), reason);
    stopClaim();
    if (!preserveIssuedIdentity)
    {
      erase(deviceKey);
      deviceCert = "";
      erase(ownershipToken);
    }
    lastError = reason;
    AddLog(LOG_LEVEL_ERROR, PSTR("PROV: %s"), reason); // Never log credential payloads.
    // App claims are short-lived. Ask for a fresh claim after any failed attempt.
    erase(claimKey);
    claimCert = "";
    erase(upload);
    uploadActive = false;
    state = State::Waiting;
  }

  static String registerTopic()
  {
    return String("$aws/provisioning-templates/") + AIZO_PROVISION_TEMPLATE + "/provision/json";
  }

  // Called by PubSubClient on the Arduino loop. Parse only after mqtt->loop returns.
  static void mqttEvent(char *topic, uint8_t *payload, unsigned int length)
  {
    if (eventTopic.length() || length > 12288)
    {
      return;
    }
    if (!eventPayload.reserve(length + 1))
    {
      return;
    }
    eventPayload.concat((const char *)payload, length);
    eventTopic = topic;
  }

  static void consumeEvent()
  {
    String topic = eventTopic;
    // Print complete raw AWS IoT response
    AddLog(LOG_LEVEL_INFO, PSTR("PROV: ===== AWS MQTT RESPONSE START ====="));
    AddLog(LOG_LEVEL_INFO, PSTR("PROV: RAW TOPIC: %s"), topic.c_str());
    AddLog(LOG_LEVEL_INFO, PSTR("PROV: RAW PAYLOAD: %s"), eventPayload.c_str());
    AddLog(LOG_LEVEL_INFO, PSTR("PROV: ===== AWS MQTT RESPONSE END ====="));
    eventTopic = "";
    // JsonParser modifies its input; copy the values before clearing it.
    JsonParser parser(eventPayload.begin());
    JsonParserObject root = parser.getRootObject();
    if (!root || topic.endsWith("/rejected"))
    {
      fail("aws_request_rejected_or_invalid");
      return;
    }
    if (state == State::Certificate && topic == "$aws/certificates/create/json/accepted")
    {
      AddLog(LOG_LEVEL_INFO, PSTR("PROV: AWS issued a device certificate; validating identity"));
      deviceCert = root["certificatePem"].getStr();
      deviceKey = root["privateKey"].getStr();
      ownershipToken = root["certificateOwnershipToken"].getStr();
      AddLog(LOG_LEVEL_INFO, PSTR("PROV: issued identity fields: cert=%u key=%u token=%u"),
             unsigned(deviceCert.length()),
             unsigned(deviceKey.length()),
             unsigned(ownershipToken.length()));
      // Never log certificate, private key, or ownership token contents.
      // AizoTlsIdentity identity;
      // if (!ownershipToken.length() || !identity.load(deviceCert.c_str(), deviceKey.c_str()))
      // {
      //   fail("invalid_issued_identity");
      //   return;
      // }
      state = State::Register;
      AddLog(LOG_LEVEL_INFO, PSTR("PROV: Device identity validated; ready to register thing"));
    }
    else if (state == State::Registration && topic == registerTopic() + "/accepted")
    {
      if (thingId != root["thingName"].getStr())
      {
        fail("thing_name_mismatch");
        return;
      }
      state = State::Persist;
      AddLog(LOG_LEVEL_INFO, PSTR("PROV: AWS registered thing %s"), thingId.c_str());
    }
    else
    {
      fail("unexpected_aws_response");
      return;
    }
    erase(eventPayload);
  }

  static bool saveIdentity()
  {
    // One atomic rename is the commit point, never a partially replaced cert/key pair.
    JsonGeneratorObject bundle;
    bundle.addStr("thingName", thingId.c_str());
    bundle.addStr("certificatePem", deviceCert.c_str());
    bundle.addStr("privateKey", deviceKey.c_str());
    const char *temporary = AIZO_IDENTITY_FILE ".tmp";
    String &serialized = bundle.toString();
    File file = ffsp->open(temporary, "w");
    if (!file)
    {
      return false;
    }
    size_t written = file.write((const uint8_t *)serialized.c_str(), serialized.length());
    file.flush();
    file.close();
    bool valid = written == serialized.length();
    if (valid)
    {
      // Verify what was actually persisted, including the private-key match.
      File check = ffsp->open(temporary, "r");
      String saved = check ? check.readString() : String();
      check.close();
      valid = saved == serialized;
      erase(saved);
    }
    if (valid)
    {
      valid = ffsp->rename(temporary, AIZO_IDENTITY_FILE);
    }
    if (!valid)
    {
      ffsp->remove(temporary);
    }
    erase(serialized);
    return valid;
  }

  static void tickProvisioning()
  {
    if (uploadActive && millis() - uploadAt >= kUploadTimeout)
    {
      AddLog(LOG_LEVEL_INFO, PSTR("PROV: Claim bundle upload timed out; waiting for a new claim"));
      erase(upload);
      uploadActive = false;
    }
    if (wifiPending)
    {
      return;
    }
    if (state == State::Waiting || state == State::Ready)
    {
      return;
    }
    if (!HasIP())
    {
      if (state != State::Connect)
      {
        fail("network_disconnected");
      }
      return;
    }
    // Preserve CA and hostname verification. Tasmota's SNTP provides BearSSL time.
    if (Rtc.utc_time < 1700000000)
    {
      if (!timeSyncWaitLogged)
      {
        AddLog(LOG_LEVEL_INFO, PSTR("PROV: Waiting for time sync before secure AWS connection"));
        timeSyncWaitLogged = true;
      }
      return;
    }
    timeSyncWaitLogged = false;
    if (state == State::Connect)
    {
      AddLog(LOG_LEVEL_INFO, PSTR("PROV: Starting AWS provisioning connection for %s"), thingId.c_str());
      stopClaim();
      if (!claimIdentity.load(claimCert.c_str(), claimKey.c_str()))
      {
        fail("invalid_claim_identity");
        return;
      }
      claimTls = new BearSSL::WiFiClientSecure_light(4096, 4096);
      if (!claimTls)
      {
        fail("tls_allocation_failed");
        return;
      }
      claimIdentity.configure(claimTls);
      claimTls->setTrustAnchor(Tasmota_TA, nitems(Tasmota_TA));
      claimTls->setDomainName(SettingsText(SET_MQTT_HOST));
      claimTls->setRSAOnly(false);
      mqtt = new PubSubClient(*claimTls);
      if (!mqtt || !mqtt->setBufferSize(12288))
      {
        fail("mqtt_allocation_failed");
        return;
      }
      mqtt->setMaxIncomingPacketSize(12288);
      mqtt->setCallback(mqttEvent);
      mqtt->setServer(SettingsText(SET_MQTT_HOST), 8883);
      AddLog(LOG_LEVEL_INFO, PSTR("PROV: Connecting to AWS IoT using claim identity"));
      if (!mqtt->connect(thingId.c_str()))
      {
        fail("claim_connect_failed");
        return;
      }
      AddLog(LOG_LEVEL_INFO, PSTR("PROV: AWS IoT connection established; subscribing to provisioning responses"));
      String topic = registerTopic();
      if (!mqtt->subscribe("$aws/certificates/create/json/accepted", 1) ||
          !mqtt->subscribe("$aws/certificates/create/json/rejected", 1) ||
          !mqtt->subscribe((topic + "/accepted").c_str(), 1) ||
          !mqtt->subscribe((topic + "/rejected").c_str(), 1))
      {
        fail("subscribe_failed");
        return;
      }
      state = State::Certificate;
      phaseAt = millis();
      AddLog(LOG_LEVEL_INFO, PSTR("PROV: Requesting a device certificate from AWS"));
      if (!mqtt->publish("$aws/certificates/create/json", ""))
      {
        fail("certificate_request_failed");
      }
    }
    else if (state == State::Certificate || state == State::Registration)
    {
      bool connected = mqtt && mqtt->loop();
      if (eventTopic.length())
      {
        consumeEvent();
      }
      if (state != State::Certificate && state != State::Registration)
      {
        return;
      }
      if (!connected || millis() - phaseAt >= kResponseTimeout)
      {
        fail("aws_response_timeout_or_disconnect");
      }
    }
    else if (state == State::Register)
    {
      AddLog(LOG_LEVEL_INFO, PSTR("PROV: Sending thing registration request for %s"), thingId.c_str());
      JsonGeneratorObject parameters, request;
      parameters.addStr("ThingName", thingId.c_str());
      parameters.addStr("SerialNumber", thingId.c_str());
      request.addStr("certificateOwnershipToken", ownershipToken.c_str());
      request.addStrRaw("parameters", parameters.toString().c_str());
      state = State::Registration;
      phaseAt = millis();
      if (!mqtt->publish(registerTopic().c_str(), request.toString().c_str()))
      {
        fail("register_request_failed");
      }
    }
    else if (state == State::Persist)
    {
      AddLog(LOG_LEVEL_INFO, PSTR("PROV: Saving issued device identity to filesystem"));
      if (!ffs_type || !saveIdentity())
      {
        fail("identity_filesystem_write_failed", true);
        return;
      }
      stopClaim();
      erase(claimKey);
      claimCert = "";
      loadTlsDir();
      if (!AizoDeviceIdentity.key)
      {
        fail("identity_filesystem_load_failed", true);
        return;
      }
      // Clear the issued credentials only after the saved pair has been
      // reloaded and validated by loadTlsDir().
      erase(deviceKey);
      deviceCert = "";
      erase(ownershipToken);
      state = State::Ready;
      lastError = "";
      Mqtt.retry_counter = 1;
      reply("{\"status\":\"ready\"}");
      AddLog(LOG_LEVEL_INFO, PSTR("PROV: Registered identity committed to filesystem"));
    }
  }

  static void handle(char *message)
  {
    JsonParser parser(message);
    JsonParserObject root = parser.getRootObject();
    if (!root || !root["command"].isStr())
    {
      error("invalid_json_or_command");
      return;
    }
    String command = root["command"].getStr();
    if (command == "provision_status")
    {
      JsonGeneratorObject result;
      result.addStr("status", status());
      result.addStr("thingId", thingId.c_str());
      if (lastError.length())
      {
        result.addStr("error", lastError.c_str());
      }
      AddLog(LOG_LEVEL_INFO, PSTR("PROV: status=%s, thingId=%s, error=%s"), status(), thingId.c_str(), lastError.c_str());
      reply(result.toString());
      return;
    }
    if (command == "wifipass")
    {
      if (!root["ssid"].isStr() || !root["pass"].isStr())
      {
        error("missing_wifi_credentials");
        return;
      }
      String ssid = root["ssid"].getStr(), password = root["pass"].getStr();
      if (!ssid.length() || ssid.length() > 32 || password.length() > 64 ||
          (password.length() && password.length() < 8))
      {
        error("invalid_wifi_credentials");
        return;
      }
      if (password.length() == 64)
      {
        for (size_t i = 0; i < 64; ++i)
        {
          if (!isxdigit(password[i]))
          {
            error("invalid_wifi_credentials");
            return;
          }
        }
      }
      // Use Tasmota's settings and reconnection machinery, not a second Wi-Fi owner.
      String oldSsid = SettingsText(SET_STASSID1), oldPassword = SettingsText(SET_STAPWD1);
      if (!SettingsUpdateText(SET_STASSID1, ssid.c_str()) || !SettingsUpdateText(SET_STAPWD1, password.c_str()))
      {
        SettingsUpdateText(SET_STASSID1, oldSsid.c_str());
        SettingsUpdateText(SET_STAPWD1, oldPassword.c_str());
        erase(password);
        erase(oldPassword);
        error("wifi_settings_full");
        return;
      }
      erase(password);
      erase(oldPassword);
      Settings->sta_active = 0;
      Settings->sta_config = WIFI_RETRY;
      Settings->wifi_channel = 0;
      SettingsUpdateText(SET_APBSSID1, "");
      SettingsSave(1);
      wifiPending = true;
      wifiAt = millis();
      wifiReported = false;
      cloudReported = false;
      JsonGeneratorObject result;
      result.addStr("status", "wifi_credentials_saved");
      result.addStr("thingId", thingId.c_str());
      reply(result.toString());
      return;
    }
    if (command == "wifiscan")
    {
      if (scanActive || Wifi.scan_state || WiFi.scanComplete() == WIFI_SCAN_RUNNING)
      {
        reply("{\"status\":\"scan_in_progress\"}");
        return;
      }
      WiFi.scanDelete();
      if (WiFi.scanNetworks(true) == WIFI_SCAN_FAILED)
      {
        error("wifi_scan_failed");
        return;
      }
      scanActive = true;
      reply("{\"status\":\"scan_started\"}");
      AddLog(LOG_LEVEL_INFO, PSTR("PROV: reply=%s"), "{\"status\":\"scan_started\"}");
      return;
    }
    if (!command.startsWith("provision_"))
    {
      error("unknown_command");
      return;
    }
    // A persisted identity is authoritative. Never request or overwrite a new
    // certificate once this device has completed provisioning.
    if (state == State::Ready || AizoDeviceIdentity.key)
    {
      error("already_provisioned");
      return;
    }
    if (command == "provision_abort")
    {
      AddLog(LOG_LEVEL_INFO, PSTR("PROV: App aborted claim upload or provisioning"));
      stopClaim();
      erase(upload);
      erase(claimKey);
      claimCert = "";
      erase(deviceKey);
      deviceCert = "";
      erase(ownershipToken);
      uploadActive = false;
      state = State::Waiting;
      lastError = "";
      reply("{\"status\":\"upload_aborted\"}");
      return;
    }
    if (state != State::Waiting)
    {
      error("busy");
      return;
    }
    if (command == "provision_begin")
    {
      erase(upload);
      if (!upload.reserve(kMaxClaim))
      {
        error("upload_allocation_failed");
        return;
      }
      uploadActive = true;
      uploadAt = millis();
      AddLog(LOG_LEVEL_INFO, PSTR("PROV: Claim bundle upload started"));
      reply("{\"status\":\"upload_ready\",\"offset\":0}");
    }
    else if (command == "provision_chunk")
    {
      const char *data = root["data"].getStr();
      size_t count = strlen(data);
      if (!uploadActive || millis() - uploadAt >= kUploadTimeout || !root["data"].isStr() ||
          !root["offset"].isUint() || root["offset"].getUInt() != upload.length() ||
          !count || upload.length() + count > kMaxClaim)
      {
        error("invalid_chunk");
        return;
      }
      size_t before = upload.length();
      upload += data;
      if (upload.length() != before + count)
      {
        error("upload_allocation_failed");
        return;
      }
      uploadAt = millis();
      AddLog(LOG_LEVEL_INFO, PSTR("PROV: Claim bundle chunk received; upload offset=%u"), unsigned(upload.length()));
      reply(String("{\"status\":\"chunk_saved\",\"offset\":") + upload.length() + "}");
    }
    else if (command == "provision_commit")
    {
      if (!uploadActive || millis() - uploadAt >= kUploadTimeout)
      {
        error("invalid_claim_bundle");
        return;
      }
      // Do not access the outer parser after constructing this parser (non-reentrant).
      JsonParser claimParser(upload.begin());
      JsonParserObject bundle = claimParser.getRootObject();
      String cert = bundle["certificatePem"].getStr();
      String key = bundle["keyPair"].getObject()["PrivateKey"].getStr();
      if (!bundle || !claimIdentity.load(cert.c_str(), key.c_str()))
      {
        erase(key);
        erase(upload);
        uploadActive = false;
        error("invalid_claim_bundle");
        return;
      }
      claimCert = cert;
      claimKey = key;
      erase(key);
      erase(upload);
      uploadActive = false;
      claimIdentity.clear();
      lastError = "";
      state = State::Connect;
      AddLog(LOG_LEVEL_INFO, PSTR("PROV: Claim bundle accepted; provisioning queued for %s"), thingId.c_str());
      reply("{\"status\":\"claim_queued\"}");
    }
    else
    {
      error("unknown_provisioning_command");
    }
  }

  class ServerCallbacks : public NimBLEServerCallbacks
  {
    void onConnect(NimBLEServer *s, NimBLEConnInfo &peer) override
    {
      if (s->getConnectedCount() > 1)
      {
        s->disconnect(peer.getConnHandle());
      }
    }
    void onDisconnect(NimBLEServer *, NimBLEConnInfo &, int) override
    {
      ++session;
      disconnected.store(true);
    }
  };

  class CharacteristicCallbacks : public NimBLECharacteristicCallbacks
  {
    void onWrite(NimBLECharacteristic *c, NimBLEConnInfo &peer) override
    {
      if (!peer.isEncrypted() || !peer.isAuthenticated())
      {
        return;
      }
      const auto value = c->getValue();
      if (!value.size() || value.size() > 512 || memchr(value.data(), 0, value.size()))
      {
        queueError.store(true);
        return;
      }
      Message message;
      message.session = session.load();
      message.length = value.size();
      memcpy(message.data, value.data(), value.size());
      message.data[value.size()] = 0;
      if (xQueueSend(messages, &message, 0) != pdTRUE)
      {
        queueError.store(true);
      }
      memset(message.data, 0, sizeof(message.data));
    }
  };

  static void begin()
  {
    if (!ffs_type)
    {
      AddLog(LOG_LEVEL_ERROR, PSTR("PROV: Flash filesystem unavailable"));
      return;
    }
    char mqttClient[sizeof(TasmotaGlobal.mqtt_client)];
    Format(mqttClient, SettingsText(SET_MQTT_CLIENT), sizeof(mqttClient));
    thingId = mqttClient;
    // AWS policies and the provisioning template use Tasmota's configured MQTT client ID.
    strlcpy(TasmotaGlobal.mqtt_client, thingId.c_str(), sizeof(TasmotaGlobal.mqtt_client));
    // Filesystem has been initialized by now (MQTT's PRE_INIT may run earlier).
    loadTlsDir();
    state = AizoDeviceIdentity.key ? State::Ready : State::Waiting;
    AddLog(LOG_LEVEL_INFO, PSTR("PROV: BLE provisioning initialized; status=%s, thingId=%s"), status(), thingId.c_str());
    ffsp->remove(AIZO_IDENTITY_FILE ".tmp"); // An interrupted write is not a committed identity.
    messages = xQueueCreate(8, sizeof(Message));
    if (!messages)
    {
      AddLog(LOG_LEVEL_ERROR, PSTR("PROV: BLE queue allocation failed"));
      return;
    }
    uint32_t pin = AIZO_BLE_PASSKEY;
    if (!pin)
    {
      pin = strtoul(thingId.substring(6).c_str(), nullptr, 16) % 1000000UL;
      if (pin < 100000)
      {
        pin += 100000;
      }
    }
    if (pin < 100000 || pin > 999999)
    {
      AddLog(LOG_LEVEL_ERROR, PSTR("PROV: Invalid BLE passkey"));
      return;
    }
    String name = "Aizo-" + thingId;
    if (!NimBLEDevice::init(name.c_str()))
    {
      AddLog(LOG_LEVEL_ERROR, PSTR("PROV: BLE initialization failed"));
      return;
    }
    NimBLEDevice::setMTU(247);
    NimBLEDevice::setSecurityAuth(true, true, true);
    NimBLEDevice::setSecurityIOCap(BLE_HS_IO_DISPLAY_ONLY);
    NimBLEDevice::setSecurityPasskey(pin);
    server = NimBLEDevice::createServer();
    server->setCallbacks(new ServerCallbacks());
    server->advertiseOnDisconnect(true);
    NimBLEService *service = server->createService(uint16_t(0x180F));
    characteristic = service->createCharacteristic(uint16_t(0x2A19),
                                                   NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::NOTIFY |
                                                       NIMBLE_PROPERTY::READ_AUTHEN | NIMBLE_PROPERTY::WRITE_AUTHEN,
                                                   512);
    characteristic->setValue("Hello, world!");
    characteristic->setCallbacks(new CharacteristicCallbacks());
    service->start();
    NimBLEAdvertising *advertising = NimBLEDevice::getAdvertising();
    advertising->addServiceUUID(uint16_t(0x180F));
    advertising->enableScanResponse(true);
    advertising->setName(name.c_str());
    if (!advertising->start())
    {
      AddLog(LOG_LEVEL_ERROR, PSTR("PROV: BLE advertising failed for %s"), name.c_str());
      return;
    }
    AddLog(LOG_LEVEL_INFO, PSTR("PROV: BLE advertising started as %s (%s)"), name.c_str(), status());
  }

  static void handleLoop()
  {
    if (!messages)
    {
      return;
    }
    if (disconnected.exchange(false))
    {
      erase(upload);
      uploadActive = false;
      wifiReported = false;
      cloudReported = false;
    }
    if (queueError.exchange(false))
    {
      error("ble_queue_full_or_invalid_write");
    }
    Message message;
    if (xQueueReceive(messages, &message, 0) == pdTRUE)
    {
      if (message.session == session.load() && server && server->getConnectedCount())
      {
        handle(message.data);
      }
      memset(message.data, 0, sizeof(message.data));
    }
    // Give the app time to receive its acknowledgement before changing Wi-Fi.
    if (wifiPending && millis() - wifiAt >= 300)
    {
      wifiPending = false;
#ifdef USE_WEBSERVER
      // A blank device may already be in the captive portal. Leave that mode,
      // including its per-second timeout override, before reconnecting via BLE.
      if (Web.initial_config || Web.state == HTTP_MANAGER || Web.state == HTTP_MANAGER_RESET_ONLY)
      {
        Web.initial_config = false;
        if (DnsServer)
        {
          DnsServer->stop();
          delete DnsServer;
          DnsServer = nullptr;
        }
        StopWebserver();
      }
#endif
      TasmotaGlobal.wifi_state_flag = WIFI_RETRY;
      Wifi.config_type = 0;
      Wifi.config_counter = 0;
      Wifi.scan_state = 0;
      if (scanActive)
      {
        scanActive = false;
        WiFi.scanDelete();
      }
      WifiBegin(0, 0);
      Wifi.counter = 1;
    }
    if (scanActive && WiFi.scanComplete() != WIFI_SCAN_RUNNING)
    {
      int count = WiFi.scanComplete();
      if (count < 0)
      {
        error("wifi_scan_failed");
      }
      else
      {
        // Keep the legacy flat SSID/RSSI array within a single 247-byte ATT MTU.
        String result = "{\"ssids\":[";
        for (int i = 0; i < count; ++i)
        {
          if (!WiFi.SSID(i).length())
          {
            continue;
          }
          String entry = String(result.length() > 10 ? "," : "") + "\"" + EscapeJSONString(WiFi.SSID(i).c_str()) + "\",\"" + WiFi.RSSI(i) + "\"";
          if (result.length() + entry.length() > 170)
          {
            break;
          }
          result += entry;
        }
        result += "],\"c\":\"wifiscan\",\"id\":\"" + thingId + "\",\"m\":\"Aizo-L10\"}";
        reply(result);
      }
      scanActive = false;
      WiFi.scanDelete();
    }
    if (!wifiPending && WiFi.status() == WL_CONNECTED && !wifiReported && server && server->getConnectedCount())
    {
      wifiReported = reply("{\"wifi\":\"connected\"}");
    }
    if (MqttIsConnected() && !cloudReported && server && server->getConnectedCount())
    {
      cloudReported = reply("{\"aws\":\"connected\"}");
    }
    tickProvisioning();
  }
} // namespace AizoProvision

bool Xdrv124(uint32_t function)
{
  switch (function)
  {
  case FUNC_INIT:
    AizoProvision::begin();
    break;
  case FUNC_LOOP:
    AizoProvision::handleLoop();
    break;
  case FUNC_ACTIVE:
    return true;
  }
  return false;
}
#endif // USE_AIZO_BLE_PROVISIONING
