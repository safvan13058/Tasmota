# Zigbee Pair Approval

Open the Zigbee join window with `ZbPermitJoin 1` before pairing a new device. This opens the window for 60 seconds. Use `ZbPermitJoin 0` to close it early. The MQTT topic suffixes are `ZbPermitJoin` and the payloads are `1` or `0`.

When Zigbee pairing mode is enabled, a newly discovered device is held for approval. Previously saved devices remain trusted. A pending device must be approved or rejected within 30 seconds. `ZbPermitJoin` controls whether devices can join the network; it does not approve a pending device. Use `ZbPairApprove` or `ZbPairReject` below to decide each pending request.

Example MQTT command to open the join window:

```text
Topic:   cmnd/A4F00F6CB25C/ZbPermitJoin
Payload: 1
```

The device publishes a `ZbPair` event when a new device is waiting. The event contains its IEEE address and current short address. Use the IEEE address from this event when issuing an approval or rejection command.

## Commands

Run either command in the Tasmota console, or publish it to the device's MQTT command topic.

| Action | Tasmota console | MQTT topic suffix | Payload |
| --- | --- | --- | --- |
| Approve a pending device | `ZbPairApprove 0x00124B0012345678` | `ZbPairApprove` | `0x00124B0012345678` |
| Reject a pending device | `ZbPairReject 0x00124B0012345678` | `ZbPairReject` | `0x00124B0012345678` |

For MQTT, replace `<device-topic>` with the configured Tasmota device topic and publish to `cmnd/<device-topic>/<command>`. For example:

```text
Topic:   cmnd/A4F00F6CB25C/ZbPairApprove
Payload: 0x00124B0012345678
```

The payload is the IEEE address as plain text. Hexadecimal with a `0x` prefix and decimal notation are accepted. Do not send the `ZbPair` JSON event as the command payload.

## Pairing event

A newly discovered device generates an event like this:

```json
{"ZbPair":{"IEEEAddr":"0x00124B0012345678","ShortAddr":"0x1234","State":"Pending"}}
```

The event is published through Tasmota's `RESULT_OR_TELE` topic routing. Depending on the message type and topic settings, it appears under the device's `stat/<device-topic>/RESULT` or `tele/<device-topic>/RESULT` topic.

Approval and rejection publish a corresponding event with the same addresses and a final state:

```json
{"ZbPair":{"IEEEAddr":"0x00124B0012345678","ShortAddr":"0x1234","State":"Accepted"}}
```

The `State` value is `Accepted` after approval or `Rejected` after rejection. Other states include `TimedOut` when the 30-second approval window expires and `RejectedFull` when the pending queue is full. A rejected or timed out device is asked to leave the Zigbee network.

Approval saves the device in the Zigbee device list. Rejection does not add it. If the command is sent without a matching pending IEEE address, Tasmota returns `No pending pairing request`.
