// src/sensor_node/main.cpp
//
// FreeRTOS core layout:
//   Core 0 — loraTask   : the_mesh.loop(), onGroupDataReceived() context
//   Core 1 — sensorTask : I2C/GPIO polling, JSON build, sendGroupDataDatagram()
//
// RATIONALE FOR THIS ASSIGNMENT:
//   Core 0 is where the ESP-IDF WiFi/BT event loop runs by default. On a
//   sensor node with no WiFi, Core 0 is otherwise nearly idle — making it
//   the natural home for the LoRa radio work which is interrupt-driven and
//   needs low-latency response to the SX1262 DIO1 line.
//
//   Core 1 is where Arduino setup()/loop() normally run. Sensor polling
//   (especially I2C) can take tens of milliseconds per read (e.g. BME280
//   forced mode = ~10ms, AHT20 = ~80ms). Isolating that blocking work on
//   Core 1 keeps it completely clear of the radio ISR path on Core 0.
//
// THREAD SAFETY NOTE:
//   sendGroupDataDatagram() is called from sensorTask (Core 1) while
//   the_mesh.loop() runs on Core 0. These are on DIFFERENT cores, so a
//   mutex IS required to protect the shared Mesh state — unlike the gateway
//   where both tasks were on the same core.
//   mesh_mutex is a binary semaphore taken before any mesh call and
//   released immediately after. Keep the critical section as short as
//   possible — never hold mesh_mutex while blocking on I2C.

#include "target.h"
#include <Mesh.h>
#include "NodePrefs.h"
#include <helpers/IdentityStore.h>
#include <ArduinoJson.h>

// ── Private channel config ─────────────────────────────────────────────────
static const uint8_t CHANNEL_IDX = 1;   // slot 0 = public, 1-7 = private

// ── FreeRTOS synchronisation ───────────────────────────────────────────────
//
// mesh_mutex guards all calls into the_mesh.*  — required because loraTask
// (Core 0) and sensorTask (Core 1) both access Mesh state.
//
// Use a mutex (not a binary semaphore) so it is safe to take recursively
// from the same task if MeshCore ever calls back into application code
// during a send.
//
static SemaphoreHandle_t mesh_mutex = nullptr;

// ── Sensor node mesh class ─────────────────────────────────────────────────
class SensorMesh : public Mesh {
public:
    bool  allowPacketForward(Packet* p) override { return false; }
    float getAirtimeBudgetFactor()      override { return 1.0f;  }
};

static SensorMesh    the_mesh;
static IdentityStore identity;
static NodePrefs     prefs;

// ── Sensor reading stubs ───────────────────────────────────────────────────
//
// Replace each stub with your actual driver call.
// These run exclusively on Core 1 — safe to block here for slow I2C reads.
//
float readTemperatureC()  { return 0.0f; }  // e.g. bme.readTemperature()
float readHumidityPct()   { return 0.0f; }  // e.g. bme.readHumidity()
float readPressureHPa()   { return 0.0f; }  // e.g. bme.readPressure() / 100.0f
int   readSoilMoistPct()  { return 0;    }  // e.g. analogRead(PIN_SOIL) / 40.95f

// ── JSON payload builder ───────────────────────────────────────────────────
//
// Runs on Core 1 inside sensorTask — no mesh calls here, no mutex needed.
//
// Payload budget: GRP_DATA max = 163 bytes.
// Use short keys ("t","h","p") if you need to fit more readings.
// measureJson() lets you assert size at runtime before sending.
//
String buildPayload() {
    StaticJsonDocument<384> doc;

    // "node" — sourced from NodePrefs, set via: set name <name>
    // This is the time-series source identifier at the MQTT consumer.
    doc["node"] = prefs.node_name;

    // Unix timestamp — sync on first boot via CLI: time <epoch>
    // For always-accurate timestamps, add an I2C RTC module (e.g. DS3231).
    doc["ts"] = rtc_clock.getTime();

    JsonObject s = doc.createNestedObject("sensors");

    JsonObject temp = s.createNestedObject("temp");
    temp["v"] = readTemperatureC();
    temp["u"] = "C";

    JsonObject hum = s.createNestedObject("hum");
    hum["v"] = readHumidityPct();
    hum["u"] = "%";

    JsonObject pres = s.createNestedObject("pres");
    pres["v"] = readPressureHPa();
    pres["u"] = "hPa";

    JsonObject soil = s.createNestedObject("soil");
    soil["v"] = readSoilMoistPct();
    soil["u"] = "%";

    String out;
    serializeJson(doc, out);
    return out;
}

// ── Core 0: LoRa task ──────────────────────────────────────────────────────
//
// Owns all MeshCore radio work. Runs the_mesh.loop() as fast as possible
// with a 1ms yield to keep the FreeRTOS watchdog fed.
//
// Takes mesh_mutex around the_mesh.loop() so sensorTask cannot call
// sendGroupDataDatagram() mid-loop.
//
// Stack: 8KB — Ed25519 / AES crypto operations need headroom.
// Priority: 2 — above sensorTask so radio responses are never delayed by
//               a slow I2C read happening on Core 1.
//
void loraTask(void* param) {
    Serial.printf("[loraTask] running on core %d\n", xPortGetCoreID());

    for (;;) {
        if (xSemaphoreTake(mesh_mutex, portMAX_DELAY) == pdTRUE) {
            the_mesh.loop();
            xSemaphoreGive(mesh_mutex);
        }
        // 1ms yield — feeds watchdog, yields to any same-core tasks,
        // and gives sensorTask a window to acquire mesh_mutex for sends.
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

// ── Core 1: Sensor task ────────────────────────────────────────────────────
//
// Owns all I2C / GPIO sensor work. Blocks for SENSOR_PUBLISH_INTERVAL_MS
// between reads — no busy-waiting.
//
// Takes mesh_mutex only for the sendGroupDataDatagram() call itself.
// JSON building and sensor reads happen outside the mutex so loraTask
// is never blocked for longer than a single Mesh API call.
//
// Stack: 6KB — ArduinoJson StaticJsonDocument<384> lives here plus
//              I2C driver buffers. Increase if you add more sensors.
// Priority: 1 — lower than loraTask; sensor latency is not time-critical.
//
void sensorTask(void* param) {
    Serial.printf("[sensorTask] running on core %d\n", xPortGetCoreID());

    for (;;) {
        // Block for the publish interval — frees both cores entirely.
        vTaskDelay(pdMS_TO_TICKS(SENSOR_PUBLISH_INTERVAL_MS));

        // ── Step 1: read sensors and build JSON (Core 1, no mutex) ──────────
        // I2C reads can block for tens of ms here — loraTask is unaffected.
        String payload = buildPayload();

        // ── Step 2: size check before acquiring mutex ────────────────────────
        if (payload.length() > 163) {
            Serial.printf("[sensorTask] WARN payload %d bytes > 163 limit, dropping\n",
                          payload.length());
            continue;
        }

        // ── Step 3: send — take mutex, call mesh, release immediately ────────
        // Critical section is as short as possible: one API call only.
        if (xSemaphoreTake(mesh_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
            the_mesh.sendGroupDataDatagram(
                CHANNEL_IDX,
                MESHCORE_DATA_TYPE,
                (const uint8_t*)payload.c_str(),
                payload.length()
            );
            xSemaphoreGive(mesh_mutex);
            Serial.printf("[sensorTask] sent %d bytes\n", payload.length());
        } else {
            // loraTask held the mutex for >200ms — should never happen in normal
            // operation. Log and drop rather than blocking indefinitely.
            Serial.println("[sensorTask] WARN mutex timeout, dropping payload");
        }
    }
}

// ── Arduino entry points ───────────────────────────────────────────────────

void setup() {
    Serial.begin(115200);
    SPIFFS.begin(true);

    // Identity — Ed25519 keypair, generated once and persisted to SPIFFS
    identity.begin("/identity");
    if (!identity.loaded) {
        radio_new_identity(identity);   // seeds from SX1262 hardware RNG
        identity.save();
    }

    // Node preferences — name, freq, channel secrets, etc.
    prefs.begin("/prefs");

    // Radio hardware init — must succeed before creating tasks
    if (!radio_init()) {
        Serial.println("[setup] ERROR: radio_init() failed — halting");
        while (true) vTaskDelay(pdMS_TO_TICKS(1000));
    }
    radio_set_params(prefs.lora_freq, prefs.lora_bw, prefs.lora_sf, prefs.lora_cr);
    radio_set_tx_power(prefs.tx_power);

    // Mesh init — must happen before tasks start accessing the_mesh
    the_mesh.begin(identity, prefs);

    // Set private channel — both sensor nodes and gateway must share
    // the same index, name, and 16-byte secret.
    // Production: set via CLI: set channel 1 env-sensors <hex_secret>
    // Dev only:   the_mesh.setChannel(CHANNEL_IDX, "env-sensors", SECRET);

    // Create mutex before spawning tasks that use it
    mesh_mutex = xSemaphoreCreateMutex();
    configASSERT(mesh_mutex != nullptr);

    // loraTask → Core 0 (ESP-IDF event loop core — WiFi idle on sensor node)
    xTaskCreatePinnedToCore(
        loraTask,       // function
        "loraTask",     // name
        8192,           // stack bytes
        nullptr,        // parameter
        2,              // priority — higher than sensorTask
        nullptr,        // handle
        0               // core 0
    );

    // sensorTask → Core 1 (Arduino default core — sensor I2C work)
    xTaskCreatePinnedToCore(
        sensorTask,
        "sensorTask",
        6144,
        nullptr,
        1,              // priority — lower than loraTask
        nullptr,
        1               // core 1
    );

    Serial.printf("[setup] node '%s' ready\n", prefs.node_name);
}

// loop() is intentionally empty — all work is in FreeRTOS tasks.
// The 1s delay keeps the Arduino idle task from starving the watchdog.
void loop() {
    vTaskDelay(pdMS_TO_TICKS(1000));
}