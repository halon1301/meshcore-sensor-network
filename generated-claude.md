# CLAUDE.md — MeshCore ESP32 Sensor Network

This file gives Claude Code the context it needs to work on this project effectively.
Read it fully before writing, editing, or refactoring any code.

---

## Project overview

A network of environmental sensor nodes and one gateway node, all running on the
**Heltec WiFi LoRa 32 V3** (ESP32-S3 + SX1262 LoRa radio).

**Sensor nodes** collect GPIO and I2C sensor data, serialize it as JSON, and
publish it to a private MeshCore channel using `PAYLOAD_TYPE_GRP_DATA`.

**The gateway node** listens on the same private channel, receives the raw JSON
datagrams, and forwards them verbatim to an MQTT broker over WiFi. It does not
deserialize, transform, or inspect the JSON payload.

Both firmware types are built from this single repository.

---

## Repository layout

```
.
├── CLAUDE.md                        ← this file
├── platformio.ini                   ← single build file for both firmware types
├── include/
│   ├── secrets.ini                  ← git-ignored, WiFi + MQTT credentials
│   └── secrets.ini.example          ← committed template, copy and fill in
├── lib/
│   └── MeshCore/                    ← git submodule: github.com/meshcore-dev/MeshCore
│       ├── src/                     ← core library (Mesh.h, helpers/, etc.)
│       ├── examples/
│       │   ├── simple_sensor/       ← reference for sensor node patterns
│       │   └── companion_radio/     ← source of NodePrefs.h, IdentityStore.h
│       └── variants/
│           └── heltec_v3/           ← target.h, target.cpp for this hardware
└── src/
    ├── shared/
    │   ├── NodePrefs.h              ← copied from MeshCore examples, owned by us
    │   └── IdentityStore.h          ← copied from MeshCore examples, owned by us
    ├── sensor_node/
    │   └── main.cpp                 ← sensor node application
    └── gateway/
        └── main.cpp                 ← gateway application
```

### Submodule setup

```bash
# First time / after clone
git submodule add https://github.com/meshcore-dev/MeshCore.git lib/MeshCore
git submodule update --init --recursive

# After cloning the repo
git clone --recurse-submodules <repo-url>
# or
git submodule update --init --recursive
```

---

## Build system

**Tool:** PlatformIO (not Arduino IDE, not CMake).

**Two build environments** defined in `platformio.ini`:

| Environment | Target | Flash command |
|---|---|---|
| `Heltec_v3_sensor_node` | Sensor node firmware | `pio run -e Heltec_v3_sensor_node -t upload` |
| `Heltec_v3_gateway` | Gateway firmware | `pio run -e Heltec_v3_gateway -t upload` |

```bash
pio run                          # build both
pio run -e Heltec_v3_sensor_node # build sensor node only
pio run -t clean                 # clean all build artefacts
pio device monitor               # serial monitor (115200 baud)
```

### Critical `platformio.ini` rules

**Do not use `extra_configs` to pull in `lib/MeshCore/platformio.ini`.**
PlatformIO's `extra_configs` does not make non-`[env:]` abstract sections
(like `[esp32_base]`, `[Heltec_lora32_v3]`) available for `extends` from
your project's file. All base values are defined explicitly in our `[base]`
section instead.

**`extends` does not merge `build_flags` or `lib_deps` — it replaces.**
Always use `${base.build_flags}` interpolation to accumulate flags across
sections, not `extends` alone.

**`-I` paths in `build_flags` must use `$PROJECT_DIR/`.**
Bare relative paths like `-I lib/MeshCore/src` resolve from `.pio/build/<env>/`
and silently fail. Always prefix with `$PROJECT_DIR`:

```ini
-I $PROJECT_DIR/lib/MeshCore/src
-I $PROJECT_DIR/lib/MeshCore/variants/heltec_v3
-I $PROJECT_DIR/src/shared
```

**`build_src_filter` paths are relative to `src_dir` (project root).**
They do not need `$PROJECT_DIR`. The `+<>` prefix includes, `-<>` excludes.

### Credentials

WiFi SSID, password, MQTT broker, port, and topic are stored in
`include/secrets.ini` (git-ignored). Copy `include/secrets.ini.example`,
fill in values. The gateway environment references them via
`${secrets.build_flags}`.

Never hard-code credentials in `platformio.ini` or source files.

---

## Hardware: Heltec WiFi LoRa 32 V3

- **MCU:** ESP32-S3 @ 240MHz, dual-core
- **Radio:** SX1262 on non-default SPI bus (see pins below)
- **Display:** 128×64 SSD1306 OLED (I2C)
- **Flash:** 8MB, partition table `default_8MB.csv`
- **Filesystem:** SPIFFS

### SX1262 pin assignments (do not change)

| Signal | GPIO |
|---|---|
| SCLK | 9 |
| MISO | 11 |
| MOSI | 10 |
| NSS (CS) | 8 |
| RESET | 12 |
| DIO1 | 14 |
| BUSY | 13 |

DIO2 is used as the RF switch (`SX126X_DIO2_AS_RF_SWITCH=true`).
DIO3 drives the TCXO at 1.8V (`SX126X_DIO3_TCXO_VOLTAGE=1.8`).

### Other board GPIO

| Signal | GPIO |
|---|---|
| TX LED | 35 |
| I2C SDA | 17 |
| I2C SCL | 18 |
| OLED reset | 21 |
| User button | 0 |
| VBAT read | 1 |
| VEXT enable | 36 |

---

## MeshCore architecture (what Claude Code needs to know)

### Header locations — the most common source of errors

| Header | Actual location in submodule | How to include |
|---|---|---|
| `target.h` | `lib/MeshCore/variants/heltec_v3/` | `#include "target.h"` |
| `Mesh.h` | `lib/MeshCore/src/` | `#include <Mesh.h>` |
| `helpers/CommonCLI.h` | `lib/MeshCore/src/helpers/` | `#include <helpers/CommonCLI.h>` |
| `helpers/BaseChatMesh.h` | `lib/MeshCore/src/helpers/` | `#include <helpers/BaseChatMesh.h>` |
| `helpers/SensorManager.h` | `lib/MeshCore/src/helpers/` | `#include <helpers/SensorManager.h>` |
| `NodePrefs.h` | **`src/shared/`** (copied from examples) | `#include "NodePrefs.h"` |
| `IdentityStore.h` | **`src/shared/`** (copied from examples) | `#include "IdentityStore.h"` |

`NodePrefs.h` and `IdentityStore.h` are **not** in `lib/MeshCore/src/helpers/`.
They live in `lib/MeshCore/examples/companion_radio/` and are intended to be
copied into your project and owned there. They are in `src/shared/`.

### Core API

```cpp
// Initialisation sequence (must be in this order)
SPIFFS.begin(true);
identity.begin("/identity");
if (!identity.loaded) { radio_new_identity(identity); identity.save(); }
prefs.begin("/prefs");
radio_init();                                           // returns false on failure
radio_set_params(freq, bw, sf, cr);
radio_set_tx_power(dbm);
the_mesh.begin(identity, prefs);

// Main loop driver — must be called every iteration, no blocking allowed
the_mesh.loop();

// Send a group datagram on a private channel
the_mesh.sendGroupDataDatagram(channel_idx, data_type, data_ptr, data_len);

// Override to receive group datagrams
void onGroupDataReceived(uint8_t channel_idx, uint16_t data_type,
                         const uint8_t* data, size_t data_len,
                         uint8_t path_len, int8_t snr) override;

// Must return false on both node types — neither repeats packets
bool allowPacketForward(Packet* p) override { return false; }

// Required by Mesh
float getAirtimeBudgetFactor() override { return 1.0f; }
```

### Private channel

Both sensor nodes and the gateway must call `setChannel()` with the same
index (1–7), name, and 16-byte secret. Mismatches cause silent packet drops
(AES-128-CBC decryption failure, no error returned to sender).

```cpp
// Runtime (recommended): set via CLI
//   set channel 1 env-sensors <32-char-hex-secret>

// Dev only (do not commit secrets):
// the_mesh.setChannel(CHANNEL_IDX, "env-sensors", secret_bytes);
```

Channel slot 0 is the public channel. Use slots 1–7 for private channels.

### GRP_DATA payload limits

- Maximum payload: **163 bytes**
- Payloads larger than 163 bytes are silently dropped by the Dispatcher
- Always call `measureJson()` or check `payload.length()` before sending
- Use short JSON keys (`"t"` not `"temperature"`) if you need more readings

### Node identity and naming

`prefs.node_name` contains the string set via `set name <name>` CLI command,
or the `ADVERT_NAME` build flag as the compile-time default. This is the
`"node"` field in every JSON payload — the time-series source identifier.
It persists in SPIFFS. The `ADVERT_NAME` build flag acts as the factory
default if SPIFFS is erased.

### Timestamp

`rtc_clock.getTime()` returns a Unix timestamp. The ESP32-S3 has no
battery-backed RTC — the clock resets on every power cycle. Sync it on
first boot via CLI: `time <epoch>`. For always-accurate timestamps, add a
hardware RTC (e.g. DS3231) on the I2C bus.

---

## JSON payload format

```json
{
  "node": "sensor-node-a",
  "ts": 1715000000,
  "sensors": {
    "temp":  { "v": 21.4, "u": "C"    },
    "hum":   { "v": 58.2, "u": "%"    },
    "pres":  { "v": 1013.2, "u": "hPa" },
    "soil":  { "v": 34.0, "u": "%"    }
  }
}
```

Rules:
- `"node"` is always `prefs.node_name` — never hard-coded
- `"ts"` is always `rtc_clock.getTime()` — never `millis()`
- Sensor keys are short (`"temp"` not `"temperature"`) to stay under 163 bytes
- Units are always included so MQTT consumers are self-documenting
- The gateway forwards this string verbatim — it never parses or modifies it

The MQTT topic is `{MQTT_BASE_TOPIC}/raw` (e.g. `meshcore/sensors/raw`).
The `"node"` field inside the payload is how MQTT consumers identify the source.

---

## FreeRTOS task layout

### Sensor node

| Task | Core | Priority | Stack | Owns |
|---|---|---|---|---|
| `loraTask` | **0** | 2 (higher) | 8192 bytes | `the_mesh.loop()`, all MeshCore calls |
| `sensorTask` | **1** | 1 (lower) | 6144 bytes | I2C/GPIO reads, JSON build, `sendGroupDataDatagram()` |

Core 0 is the ESP-IDF event loop core. With no WiFi on sensor nodes it is
otherwise idle, making it the natural home for interrupt-driven LoRa work.
Core 1 hosts sensor I2C work which can block for tens of milliseconds
(BME280 forced mode ~10ms, AHT20 ~80ms) without impacting radio responsiveness.

**`loraTask` and `sensorTask` run on different cores — `mesh_mutex` is required.**

```cpp
static SemaphoreHandle_t mesh_mutex = nullptr;

// In setup(), before xTaskCreatePinnedToCore():
mesh_mutex = xSemaphoreCreateMutex();
configASSERT(mesh_mutex != nullptr);

// In loraTask:
if (xSemaphoreTake(mesh_mutex, portMAX_DELAY) == pdTRUE) {
    the_mesh.loop();
    xSemaphoreGive(mesh_mutex);
}
vTaskDelay(pdMS_TO_TICKS(1));   // feeds watchdog, yields to scheduler

// In sensorTask — build payload OUTSIDE mutex, send INSIDE:
String payload = buildPayload();                        // no mutex needed
if (xSemaphoreTake(mesh_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
    the_mesh.sendGroupDataDatagram(...);
    xSemaphoreGive(mesh_mutex);
}
```

Never hold `mesh_mutex` while blocking on I2C. Build the JSON payload
completely before acquiring the mutex.

The 200ms timeout on `sensorTask`'s mutex acquire is a safety net.
If it fires in normal operation something is seriously wrong — log and drop.

### Gateway node

| Task | Core | Priority | Stack | Owns |
|---|---|---|---|---|
| `loraTask` | **1** | 2 (higher) | 8192 bytes | `the_mesh.loop()`, `onGroupDataReceived()` callback |
| `mqttTask` | **0** | 1 (lower) | 6144 bytes | WiFi, MQTT connect/reconnect, queue drain |

Both gateway tasks are on **different** cores. `onGroupDataReceived()` runs
inside `loraTask` context (Core 1) — never call any WiFi or PubSubClient
method from inside it.

### Inter-task queue (gateway only)

```cpp
// Payload struct — heap allocated, consumer must free()
struct MqttPayload {
    char*  data;    // null-terminated JSON string
    size_t len;
};

static QueueHandle_t payload_queue;   // depth: MQTT_QUEUE_DEPTH (default 8)

// Producer (inside onGroupDataReceived, Core 1):
// xQueueSend with timeout 0 — drop rather than block the radio task
MqttPayload* item = (MqttPayload*)malloc(sizeof(MqttPayload));
item->data = (char*)malloc(data_len + 1);
memcpy(item->data, data, data_len);
item->data[data_len] = '\0';
item->len = data_len;
if (xQueueSend(payload_queue, &item, 0) != pdTRUE) {
    free(item->data); free(item);   // drop on full queue
}

// Consumer (inside mqttTask, Core 0):
// 100ms timeout keeps mqtt_client.loop() (keepalive) running
MqttPayload* item = nullptr;
if (xQueueReceive(payload_queue, &item, pdMS_TO_TICKS(100)) == pdTRUE) {
    mqtt_client.publish(topic, (const uint8_t*)item->data, item->len, false);
    free(item->data); free(item);   // always free regardless of publish result
}
```

### FreeRTOS pitfalls

- `vTaskDelay(pdMS_TO_TICKS(1))` in `loraTask` is required — without any yield
  the ESP32 watchdog timer fires and resets the device
- Stack sizes: 8KB for `loraTask` (crypto headroom), 6KB for others.
  Use `uxTaskGetStackHighWaterMark(NULL)` during development to measure peak usage
- `Serial` is not thread-safe across tasks. Output may interleave — acceptable
  in development, use a log queue or `ESP_LOGI` in production
- WiFi init must happen on Core 0. The gateway's `mqttTask` is pinned to Core 0
  and calls `WiFi.begin()` from there — do not move this to `setup()` or Core 1
- `WiFi.setSleep(false)` on the gateway prevents modem sleep latency spikes
  that can cause missed LoRa packets

---

## LoRa radio parameters

All nodes on the network must use **identical** values. Changing any parameter
requires reflashing all nodes.

| Parameter | Value | Notes |
|---|---|---|
| Frequency | 915.0 MHz | US/CA/AU. EU: 868.0. Asia: 433.0 |
| Bandwidth | 125 kHz | |
| Spreading factor | 10 | SF10 = ~980 bytes/s, ~5km range |
| Coding rate | 5 (4/5) | |
| TX power | 14 dBm | Stay within regional legal limit |

These are set in `platformio.ini` as `LORA_FREQ`, `LORA_BW`, `LORA_SF`,
`LORA_CR`, `LORA_TX_POWER` and applied via `radio_set_params()` in `setup()`.

---

## MQTT

- Library: `knolleary/PubSubClient @ ^2.8.0` (gateway only)
- `mqtt_client.setBufferSize(512)` must be called before `connect()` —
  the default 256-byte buffer is too small for some JSON payloads
- Topic: `{MQTT_BASE_TOPIC}/raw` — e.g. `meshcore/sensors/raw`
- Payload: raw JSON bytes from `GRP_DATA` datagram, no modification
- `mqtt_client.loop()` must run every gateway loop iteration for keepalive
- Reconnect logic: non-blocking, 5-second retry interval

---

## Sensor driver conventions

Sensor reads happen exclusively in `sensorTask` on Core 1.
Each sensor type is a separate object with a `begin()` and `read*()` method.
All sensor reads go through `buildPayload()` which returns a `String`.

When adding a new sensor:
1. Add the library to `lib_deps` in `[env:Heltec_v3_sensor_node]`
2. Instantiate the driver as a file-scope static in `sensor_node/main.cpp`
3. Call `driver.begin()` in `setup()` after I2C is initialised
4. Add a `JsonObject` for the new reading inside `buildPayload()`
5. Check `measureJson(doc)` fits within 163 bytes before the first flash

The I2C bus (SDA=17, SCL=18) is shared between the OLED and all sensors.
Wire sensors in parallel — do not reinitialise `Wire` between reads.

---

## CLI administration

Both node types support serial CLI commands at 115200 baud.
Useful commands for first-time setup:

```
set name <name>               # sets node_name / "node" JSON field
time <unix_epoch>             # sync RTC clock for accurate timestamps
set channel 1 <name> <hex>    # configure private channel (16-byte secret as 32 hex chars)
set radio <freq,bw,sf,cr>     # change LoRa params (requires reboot)
set tx <dbm>                  # set TX power
reboot                        # soft reboot
```

---

## Known pitfalls and hard rules

**Never call any `the_mesh.*` method from `sensorTask` without holding `mesh_mutex`.**
MeshCore has no internal locking. The crash will be non-deterministic and
hard to diagnose.

**Never call WiFi or PubSubClient methods from inside `onGroupDataReceived()`.**
That callback runs in `loraTask` context (Core 1). WiFi stack is pinned to Core 0.

**Never block inside `loraTask`.** Any delay longer than a few milliseconds
will cause missed LoRa packets and potential CAD failures. Move all blocking
work (I2C, Serial, MQTT) to other tasks.

**Never drop the 163-byte payload limit check.** Oversized payloads are silently
discarded by the Dispatcher with no error. Always assert `payload.length() <= 163`
before calling `sendGroupDataDatagram()`.

**Never use `extra_configs` to pull in `lib/MeshCore/platformio.ini`.**
The `[esp32_base]` and `[Heltec_lora32_v3]` sections will not resolve from
a standalone project's `extends` directives.

**Never use `extends` expecting `build_flags` or `lib_deps` to merge.**
They replace. Always use `${section.build_flags}` interpolation.

**Never use bare `-I` paths in `build_flags`.** They resolve from
`.pio/build/<env>/`, not the project root. Always use `$PROJECT_DIR/`.

**Never commit `include/secrets.ini`.** It contains WiFi credentials and
the MQTT broker address. It is in `.gitignore`. Use `secrets.ini.example`
as the committed template.

**Never enable `MESH_PACKET_LOGGING=1` alongside a BLE companion protocol.**
It corrupts the binary serial stream. Safe to use on sensor nodes and the
gateway (serial-only), not on companion radio nodes.

**`NodePrefs.h` and `IdentityStore.h` are in `src/shared/`, not in
`lib/MeshCore/src/helpers/`.** Do not search for them in the submodule's
`src/` tree. They were copied from `lib/MeshCore/examples/companion_radio/`
and are owned by this project.

---

## Debug flags (development only, remove before deployment)

```ini
; In platformio.ini build_flags — uncomment as needed:
; -D MESH_DEBUG=1               ; verbose mesh routing output
; -D MESH_PACKET_LOGGING=1      ; every RX/TX packet (sensor node / gateway only)
; -D WIFI_DEBUG_LOGGING=1       ; WiFi connection events (gateway only)
; -D CORE_DEBUG_LEVEL=3         ; ESP-IDF log level (0=none, 5=verbose)
```

Stack high-water mark check (add to any task temporarily):
```cpp
Serial.printf("[task] stack HWM: %d bytes\n",
              uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t));
```

---

## Reference files in the submodule

When in doubt, read these before writing any MeshCore-touching code:

| File | What it teaches |
|---|---|
| `lib/MeshCore/examples/simple_sensor/main.cpp` | Canonical sensor node setup/loop pattern |
| `lib/MeshCore/examples/simple_sensor/SensorMesh.h` | SensorMesh class interface, alert system |
| `lib/MeshCore/examples/simple_sensor/TimeSeriesData.h` | Time-series storage pattern |
| `lib/MeshCore/examples/companion_radio/NodePrefs.h` | NodePrefs fields and SPIFFS persistence |
| `lib/MeshCore/examples/companion_radio/IdentityStore.h` | Identity load/save/generate pattern |
| `lib/MeshCore/src/Mesh.h` | Full Mesh API — all virtual methods |
| `lib/MeshCore/src/helpers/CommonCLI.h` | CLI command handling |
| `lib/MeshCore/variants/heltec_v3/target.h` | Board object declarations |
| `lib/MeshCore/variants/heltec_v3/target.cpp` | Radio + board init implementation |