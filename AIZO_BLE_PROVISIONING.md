# Aizo app-assisted BLE provisioning

This optional driver implements the charger firmware's **commissioning protocol**
in Tasmota. Relay control, timers, rules and normal MQTT remain native Tasmota;
the charger/switch application's other BLE/cloud commands are not ported.

## Build

Provisioning is enabled from `my_user_config.h` for every supported ESP32/NimBLE
build. Select the normal environment matching the physical chip:

| Chip | PlatformIO environment |
| --- | --- |
| Classic ESP32 | `tasmota32` |
| ESP32-C3 | `tasmota32c3` |
| ESP32-S3 | `tasmota32s3` |

For example, run `pio run -e tasmota32`. The dedicated `*-aizo-ble` environments
remain available as explicit aliases. **ESP8266 and ESP32-S2 do not have built-in
BLE.** Use the matching image and the board's normal LittleFS partition layout.
Do not use the BLE bridge or MI scanner drivers alongside this commissioning
server.

The supported environments enable `USE_AIZO_BLE_PROVISIONING`; the associated
options are in [my_user_config.h](tasmota/my_user_config.h). In these builds, filesystem
credentials replace the embedded certificate; no claim/private key needs to be
compiled into [mqtt_client_cert.h](tasmota/include/mqtt_client_cert.h).
Recovery and non-BLE builds retain their existing behavior.

## AWS configuration

- `MqttHost` must be the AWS IoT ATS endpoint in the app's AWS account/region.
  The default is the endpoint already configured in this repository.
- `AIZO_PROVISION_TEMPLATE` defaults to `User_Fleet_Provisioning`, matching the
  reference firmware. Override it in [user_config_override.h](tasmota/user_config_override.h)
  if the deployment uses a different template.
- The app obtains a short-lived AWS `CreateProvisioningClaim` response and sends
  it to the ESP over BLE. Its IAM authorization and the AWS template must already
  exist; firmware does not create them.
- The temporary claim must authorize the certificate-creation and RegisterThing
  MQTT topics. The template receives `ThingName` and `SerialNumber`, both equal to
  the **uppercase twelve-digit station MAC with no separators**. Its returned
  `thingName` must match that ID. The issued device policy must allow that MQTT
  client ID and the normal Tasmota topics configured for the device.
- This build forces MQTT TLS on port 8883, CA verification and no retained
  messages, including when upgrading saved non-TLS settings. It uses certificate
  authentication, not a stored MQTT username/password. Normal MQTT uses the same
  MAC-derived client ID as provisioning. The existing MQTT enable/disable setting
  remains effective for normal MQTT.

AWS server validation uses Tasmota's built-in Amazon CA trust anchors. Wi-Fi,
DNS and valid SNTP time are required before provisioning TLS can start.

## BLE connection

| Item | Value |
| --- | --- |
| Advertised name | `Aizo-<MAC_ID>` |
| Service UUID | `0000180f-0000-1000-8000-00805f9b34fb` |
| Characteristic UUID | `00002a19-0000-1000-8000-00805f9b34fb` |
| Operations | Read, write-with-response, notifications |
| Requested ATT MTU | 247 |

Pair/bond and enable notifications before sending JSON. Writes require an
encrypted, authenticated connection, **including after provisioning**, so Wi-Fi
password changes continue to require pairing. BLE stays available after Wi-Fi
and AWS connect, and advertises again after disconnection.

`AIZO_BLE_PASSKEY = 0` selects the reference firmware's PIN calculation: take the
last six MAC hex digits as an integer, reduce modulo 1,000,000, then add 100,000
if the result is below 100,000. This compatibility PIN is MAC-derived, not a
secret. For a device-specific commissioning secret, override `AIZO_BLE_PASSKEY`
with a factory-assigned six-digit value (100000–999999) and supply it to the app.
The firmware does not print the PIN or credential payloads.

Each GATT write must contain **one complete JSON command**. Keep its encoded
UTF-8 size within the negotiated ATT payload (`MTU - 3`; 244 bytes at MTU 247).
Large provisioning bundles are split using the commands below, not by splitting
an individual JSON command between writes. The server bounds writes at 512 bytes
and queues them for parsing on the main loop, outside the BLE host task.

## App commands

### Wi-Fi setup and later password changes

```json
{"command":"wifiscan"}
{"command":"wifipass","ssid":"Your network","pass":"Your password"}
```

Wi-Fi scanning is asynchronous. `wifiscan` first responds with `scan_started`,
then notifies a result in the legacy flat-array format:

```json
{"ssids":["Network A","-45","Network B","-68"],"c":"wifiscan","id":"AABBCCDDEEFF","m":"Aizo-L10"}
```

Results are bounded to a single MTU-247 notification; not every nearby network
will fit. Hidden SSIDs can be supplied directly with `wifipass`.

`wifipass` supports 1–32-byte SSIDs and an empty password for an open network,
8–63-byte passphrases, or a 64-digit hexadecimal PSK. Credentials are saved in
Tasmota's primary Wi-Fi settings. `wifi_credentials_saved` acknowledges storage,
not successful authentication. Tasmota then reconnects without restarting BLE.
`{"wifi":"connected"}` reports Wi-Fi success; `{"aws":"connected"}` reports
normal MQTT success. The issued certificate is not changed by a Wi-Fi update.
If the password is wrong, reconnect over BLE and submit the correct credentials.

### App-assisted certificate provisioning

1. Send `{"command":"provision_status"}`. An unprovisioned device reports
   `{"status":"waiting_for_app_claim","thingId":"AABBCCDDEEFF"}`.
2. Send `{"command":"provision_begin"}`. Expect `upload_ready` and offset 0.
3. Serialize the app's temporary claim response as JSON containing
   `certificatePem` and `keyPair.PrivateKey`. Send consecutive chunks:

   ```json
   {"command":"provision_chunk","offset":0,"data":"first part of the serialized claim JSON"}
   ```

   Escape each chunk as a JSON string. Offsets count bytes in the **decoded
   chunk data**, not bytes in the enclosing command. Wait for `chunk_saved` and
   its next `offset` before sending the next command. The bundle limit is 8192
   bytes and an inactive upload expires after 60 seconds.
4. Send `{"command":"provision_commit"}`. The device validates that the claim
   certificate and key match, then replies `claim_queued`.
5. Poll `provision_status`. After Wi-Fi and SNTP are ready, firmware connects
   with the temporary claim, requests an issued certificate/key, calls
   RegisterThing, validates the result, and commits the issued identity to flash.
   The final state is `ready`; normal Tasmota MQTT then uses the issued identity.

`{"command":"provision_abort"}` cancels an unfinished attempt and clears its
temporary credentials. A failed AWS attempt also clears the claim and returns
to `waiting_for_app_claim`, with an `error` in `provision_status`; send a fresh
temporary claim. Provisioning cannot overwrite an already-ready identity.
Incomplete uploads are cleared on BLE disconnect. A committed AWS attempt can
finish even if the phone disconnects.

RSA keys up to 2048 bits and ECC P-256 keys are supported, in unencrypted PEM
RSA/EC/PKCS#8 form. Encrypted private-key PEM is not supported.

## Filesystem identity

The canonical on-device file is `/.aizo-identity.json`, containing `thingName`,
`certificatePem` and `privateKey`. Keeping the pair in one file avoids mixing an
old certificate with a new key. Firmware writes a temporary file, verifies its
contents, closes it and renames it to the canonical name **only after successful
AWS registration**. Temporary claim credentials and ownership tokens are never
saved. The public root CA remains built into Tasmota.

On reboot, the normal MQTT loader validates and loads the saved identity from
the flash filesystem. Corrupt/mismatched credentials do not fall back to the
embedded certificate; BLE commissioning becomes available instead. Ordinary
Wi-Fi settings changes do not remove the file. A main-settings backup is not a
certificate backup; use the authenticated filesystem interface separately.
Filesystem access exposes the private key, so protect administrative access.

## Validation status and device checks

The full PlatformIO build was **not completed** in this editing session:
sandbox access to PlatformIO's external package-cache lock was denied, and the
request to run that build with cache access was declined. No firmware was
flashed. Editor diagnostics and whitespace checks are not a firmware build.

Before deployment, build the matching environment and verify on hardware:

1. Pairing is required; scan and Wi-Fi credential updates work with the actual app.
2. A fresh temporary claim reaches `ready`, followed by normal MQTT connection.
3. Power cycling reconnects using the saved identity without another claim.
4. Updating the router password over BLE persists across a reboot and retains
   the same certificate; a wrong password can be corrected over BLE.
5. Interrupted/out-of-order/oversized uploads and AWS rejection can be retried
   with a fresh claim. A partially written identity never enables normal MQTT.
