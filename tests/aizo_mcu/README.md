# Aizo MCU driver

This driver adapts the Aizo switch MCU protocol to **native Tasmota power control**.
It does not run the old firmware's scheduler, NVS layouts, AWS client or BLE provisioning.

## Build and configure

`USE_AIZO_MCU` is enabled in [my_user_config.h](../../tasmota/my_user_config.h).
Set product defaults in [user_config_override.h](../../tasmota/user_config_override.h):

```cpp
#undef AIZO_MCU_BAUDRATE
#define AIZO_MCU_BAUDRATE 115200
#undef AIZO_MCU_RELAY_MAP
#define AIZO_MCU_RELAY_MAP "1,2,3,4"
```

Build the environment for the actual ESP chip, e.g. `pio run -e tasmota32c3`
for ESP32-C3 or `pio run -e tasmota` for ESP8266. Do not flash an image built
for a different chip. Minimal/recovery images do not enable this driver.

1. Select a Generic module/template with no Relay, PWM, Tuya or other MCU pins.
2. Assign **Aizo Rx** to the ESP pin connected to MCU TX and **Aizo Tx** to
   the ESP pin connected to MCU RX. Pins are deliberately not hardcoded.
3. Restart. The driver activates only when both Aizo pins are assigned and no
   other relays are present. Do not configure another serial driver on the same UART.
4. Set the node map. `AizoMap 1,3,5` maps `Power1` to MCU node 1, `Power2`
   to node 3 and `Power3` to node 5. Valid nodes are unique IDs from 1 through 20.
   This saves `/.aizo-map` and restarts; it never renumbers active relays live.
5. Run `AizoMap` to inspect the active map. Without a writable filesystem,
   configure `AIZO_MCU_RELAY_MAP` at build time instead. The default is node 1.

The saved map takes precedence over the build-time default. Relevant Tasmota
settings-reset actions delete it; normal restarts and power cycles retain it.
Back up the map file separately from Tasmota's main settings backup.
A damaged saved map disables the driver instead of silently choosing other nodes.
Use the Tasmota filesystem interface to remove/fix `/.aizo-map` if necessary.

## Native controls

Use ordinary Tasmota commands, the web interface and standard MQTT topics:

```text
Power1 ON
Power2 OFF
Power1 TOGGLE
PulseTime1 100
PowerOnState 3
```

`PulseTime1 100` selects 10 seconds (100 units of 0.1 seconds).
Scheduled `Timer` actions, Rules, interlocks, power locks and saved power state
continue to use Tasmota's existing implementation and platform limits. Repeated
MCU state reports do not restart a running native pulse timer.

After boot, the driver waits one second, then restores Tasmota's chosen power
state to the MCU one channel per 100 ms. During this initial synchronization,
MCU state reports do not override `PowerOnState`. Normal power changes are sent
immediately, including short pulse/blink transitions. OFFs precede ONs when
multiple channels change. Physical touch feedback enters Tasmota's normal power
API without echoing the reporting channel back to the MCU; native changes to
other interlocked channels are still transmitted. Delayed command echoes do
not undo a newer native timer action, and an MCU reboot report causes its
output to be resynchronized to Tasmota's current state.

## Discovery and supported devices

`AizoDiscover` sends `7B 03 7D`. A valid response publishes `AizoModel`, including
device counts and a `SuggestedMap` for binary AC/light/socket/bell nodes. Apply
that map explicitly with `AizoMap`; discovery never changes outputs or restarts
the device automatically. A silent MCU may not implement this query.

Only map **binary ON/OFF switch nodes**. Fan speed, curtain/gate movement,
thermostat control, MCU firmware upgrades and the old app/cloud protocols are
not implemented. Fan/motor value reports are not treated as switch feedback.
For a momentary bell, configure native `PulseTime` as appropriate for the board.

Frames are based on the supplied `SwitchControl.cpp` / `SwitchProtocol.cpp`:

```text
ON:  7B 00 02 <node> FF FF <source> 7D
OFF: 7B 00 02 <node> 00 FF <source> 7D
```

Source is 0 during boot restoration and 4 for ordinary Tasmota control.
RX accepts complete 8-byte state frames and 15–23-byte model frames. It uses
a 100 ms inter-byte timeout and bounded per-loop work. There is no checksum in
the supplied protocol; no checksum or acknowledgement mechanism is invented.
Verify UART pins, voltage levels, baud rate and actual response frames on hardware.

## Host tests

The C++ tests include the **actual driver** and substitute only its Tasmota/UART
dependencies. With a native C++ compiler, run from the repository root:

```sh
c++ -std=c++11 -Wall -Wextra -Werror -Itests/aizo_mcu -Itasmota/include tests/aizo_mcu/test_aizo_mcu.cpp -o /tmp/test_aizo
/tmp/test_aizo
c++ -std=c++11 -Wall -Wextra -Werror -DTEST_WITH_FILESYSTEM -Itests/aizo_mcu -Itasmota/include tests/aizo_mcu/test_aizo_mcu.cpp -o /tmp/test_aizo_fs
/tmp/test_aizo_fs
```

On Windows, use executable paths in a temporary directory and a suitable native
compiler (e.g. replace `c++` with `zig c++`). Tests cover exact wire bytes,
fragmentation, resynchronization, timeouts, malformed maps, high-numbered nodes,
short ON/OFF transitions, feedback echo suppression, interlock/lock behavior,
discovery, configuration persistence and filesystem failures. They do not
replace a complete firmware build or hardware validation of timers and relays.
