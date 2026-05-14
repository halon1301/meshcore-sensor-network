# Project Context

When working with this codebase priortize readability over cleverness, but efficiency is key.  We're dealing with embeded hardware with small amounts of memory, low throughput radios and a slow processor.  Ask clarifying questions before making any architectural changes, do not make assumptions, and if there's any missing details, ask for clarification before proceeding.

## About This Project

This is a project leveraging Meshcore to create a mesh sensor network over low power LoRa radio.  Specific compute and communication hardware used will exclusively be the Heltec WiFi LoRa 32 V3 (ESP32-S3 + SX1262 LoRa radio).  Sensors will communicate with the compute cores over either GPIO or i2c.  Data will be formatted in JSON, and each node will identify itself in the message payload.  It will use the arduino framework, and platformio.


## Data Payload

```json
{
  "node": "sensor-a",
  "ts": 1715000000,
  "sensors": {
    "temperature": { "value": 21.4, "unit": "C" },
    "humidity":    { "value": 58.2, "unit": "%" },
    "soil":        { "value": 34.0, "unit": "%" }
  }
}
```

## Mesh nodes

There are 2 types of nodes in the mesh, there will be multiple "sensor" nodes, and a single "Gateway" node.

The Sensor node will run a variety of environmental sensors which will connect over digital/analog pins or i2c.  The data from these sensors will be in a timeseries format, and will use the structure defined in the Data Payload above.  Time sync will be done on boot and periodically at a random interval no less than every 120 minutes, and no more than every 30 minutes.  The sensor will retrieve it's time from the Gateway node over the LoRa radio.  To avoid contention between the sensor reads and the LoRa radio, the lora tasks will be pinned to core 0, and all other tasks will run on core 1.  The sensor node will have a defined node name, and will include it in every json payload sent over the mesh, this is critical to ensure the data is properly consumed at it's final destination.  The data will be sent to a private meshcore channel using `PAYLOAD_TYPE_GRP_DATA`.

The Gateway node will receive messages on the LoRa radio from the mesh network, and forward them over WiFi to an MQTT server.  The Gateway will not do any modification to the data it receives from the LoRa network, it will take the JSON payload the sensor node provides, and forward it unmodified to the MQTT server.  The Gateway will provide time to the LoRa network, and it will keep it's time in sync utilizing NTP.  It will ensure it doesn't drift by periodically updating it's time from NTP as part of the main application loop, it should do this no more than once every hour.

All sensors in the mesh will use the same encrypted communication channel with the gateway.

## Code structure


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
    ├── sensor/                      ← directory for application code for the sensor nodes, may be multiple files
    │   └── main.cpp                 ← main source for sensor node
    └── gateway/                     ← directory for application code for the gateway nodes, may be multiple files
        └── main.cpp                 ← main source for gateway node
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