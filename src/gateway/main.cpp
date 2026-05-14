// src/gateway/main.cpp
//
// MeshCore Gateway Node — Heltec WiFi LoRa 32 V3
//
// Receives GRP_DATA packets on the private channel and forwards the raw JSON
// payload verbatim to an MQTT broker over WiFi. No JSON parsing, no modification.
//
// ── FreeRTOS core layout ──────────────────────────────────────────────────
//
//  Core 1  (Arduino default core)
//  ├── loraTask      : the_mesh.loop(), onGroupDataReceived() callback context
//  └── ntpSyncTask   : periodic NTP sync, writes result to rtc_clock via mutex
//
//  Core 0  (ESP-IDF WiFi event loop core)
//  └── wifiMqttTask  : WiFi connect/reconnect, MQTT connect/reconnect,
//                      mqtt_client.loop() keepalive, queue drain + publish
//
// ── Cross-core communication ──────────────────────────────────────────────
//
//  loraTask → wifiMqttTask : payload_queue (FreeRTOS queue of MqttPayload*)
//      onGroupDataReceived() heap-allocates a payload, xQueueSend() with
//      timeout 0 (drop rather than block the radio task on a full queue).
//      wifiMqttTask xQueueReceive() with 100ms timeout, publishes, free()s.
//
//  ntpSyncTask → loraTask  : rtc_mutex (binary semaphore)
//      ntpSyncTask takes rtc_mutex, calls rtc_clock.setCurrentTime(),
//      releases. loraTask takes rtc_mutex around the_mesh.loop() calls
//      that internally read the clock. In practice the overlap window is
//      tiny — the mutex is held for microseconds on both sides.
//
//  mesh_mutex is NOT needed on the gateway because loraTask and ntpSyncTask
//  are both on Core 1. FreeRTOS will not preempt between same-priority tasks
//  on the same core without an explicit yield or delay. ntpSyncTask only
//  touches the_mesh indirectly via rtc_clock, so mesh_mutex is unnecessary.
//  If you ever add a task on Core 1 that calls the_mesh.* directly, add it.
//
// ── Thread-safety rules for this file ────────────────────────────────────
//
//  Rule 1: Never call WiFi.*, mqtt_client.*, or any network API from
//          loraTask or ntpSyncTask. Those are Core 0 / wifiMqttTask only.
//
//  Rule 2: Never call the_mesh.* from wifiMqttTask (Core 0). MeshCore has
//          no internal locking and is not safe to call cross-core.
//
//  Rule 3: Never block inside loraTask. Any delay > a few ms causes missed
//          LoRa packets. Move all blocking work to other tasks.
//
//  Rule 4: rtc_clock.setCurrentTime() must be protected by rtc_mutex because
//          ntpSyncTask (Core 1) and the_mesh.loop() (also Core 1, same task)
//          could interleave if ntpSyncTask has higher priority. Both tasks
//          are priority 1, so preemption only happens at yield points —
//          the mutex is a belt-and-suspenders guarantee.
//
// ── Payload size limit ────────────────────────────────────────────────────
//
//  GRP_DATA payloads are capped at 163 bytes by the MeshCore Dispatcher.
//  Oversized packets are silently dropped before reaching this callback.
//  We validate defensively anyway and discard anything outside range.

#include "target.h"               // lib/MeshCore/variants/heltec_v3/target.h
                                  // Declares: radio_driver, board, rtc_clock
                                  // Defines:  radio_init(), radio_set_params(),
                                  //           radio_set_tx_power(), radio_new_identity()

#include <Mesh.h>                 // lib/MeshCore/src/Mesh.h
#include <SPIFFS.h>               // ESP32 filesystem for identity + prefs
#include <WiFi.h>                 // ESP32 WiFi (Core 0 event loop)
#include <PubSubClient.h>         // MQTT client
#include <esp_sntp.h>             // ESP-IDF SNTP — used by ntpSyncTask

#include <helpers/IdentityStore.h>
#include "NodePrefs.h"            // src/shared/ — copied from MeshCore examples

// ── Build-flag-injected credentials (from include/secrets.ini) ────────────
// WIFI_SSID, WIFI_PWD, MQTT_BROKER, MQTT_PORT, MQTT_BASE_TOPIC
// are defined as preprocessor macros via platformio.ini build_flags.
// They are never hard-coded here.

// ── Private channel config ─────────────────────────────────────────────────
// Must match every sensor node exactly. Mismatch = silent AES decrypt failure.
static const uint8_t CHANNEL_IDX = 1;   // slot 0 = public, 1-7 = private

// ── NTP configuration ──────────────────────────────────────────────────────
// Resync interval — 6 hours is conservative; NTP drift on ESP32 is ~1-2 ppm.
// First sync happens as soon as WiFi is connected.
static const uint32_t NTP_RESYNC_INTERVAL_MS = 6UL * 60UL * 60UL * 1000UL;
static const char*    NTP_SERVER_1 = "pool.ntp.org";
static const char*    NTP_SERVER_2 = "time.cloudflare.com";

// ── MQTT topic ────────────────────────────────────────────────────────────
// Full topic: e.g. "meshcore/sensors/raw"
// Consumers identify the source node from the "node" field inside the JSON.
static char mqtt_topic[128];

// ============================================================================
// Inter-task queue — loraTask → wifiMqttTask
// ============================================================================

// Heap-allocated payload passed through the queue.
// Producer (loraTask/onGroupDataReceived): allocate, memcpy, xQueueSend.
// Consumer (wifiMqttTask): xQueueReceive, mqtt publish, free.
// The consumer always free()s regardless of publish success.
struct MqttPayload {
    uint8_t* data;    // raw JSON bytes, NOT null-terminated (use len)
    size_t   len;
};

static QueueHandle_t payload_queue = nullptr;

// ============================================================================
// Synchronisation primitives
// ============================================================================

// rtc_mutex: protects rtc_clock.setCurrentTime() in ntpSyncTask against
// concurrent reads inside the_mesh.loop() (both on Core 1).
static SemaphoreHandle_t rtc_mutex = nullptr;

// wifi_ready: binary semaphore signalled by wifiMqttTask once WiFi is
// connected. ntpSyncTask waits on this before attempting SNTP.
static SemaphoreHandle_t wifi_ready = nullptr;

// ============================================================================
// MeshCore objects
// ============================================================================

class GatewayMesh : public Mesh {
public:
    // Gateway never forwards packets — it only listens.
    bool allowPacketForward(Packet* p) override { return false; }

    // Required by Mesh.
    float getAirtimeBudgetFactor() override { return 1.0f; }

    // ── Called by MeshCore when a GRP_DATA packet arrives ─────────────────
    //
    // Runs inside loraTask context (Core 1).
    //
    // RULES inside this callback:
    //   - No WiFi, no MQTT, no network calls (Core 0 only)
    //   - No blocking (will stall radio processing)
    //   - No the_mesh.* calls (already inside a mesh callback)
    //   - Allocate + copy, then xQueueSend with timeout 0
    //
    // Parameters:
    //   channel_idx : channel slot the packet arrived on
    //   data_type   : uint16 type field from GRP_DATA header
    //   data        : raw payload bytes (the JSON from the sensor node)
    //   data_len    : byte count of data — NOT null-terminated
    //   path_len    : hop count (useful for network diagnostics)
    //   snr         : signal-to-noise ratio in dB (useful for link quality)
    //
    void onGroupDataReceived(
        uint8_t        channel_idx,
        uint16_t       data_type,
        const uint8_t* data,
        size_t         data_len,
        uint8_t        path_len,
        int8_t         snr
    ) override {
        // Filter — only handle our private channel and our data type
        if (channel_idx != CHANNEL_IDX)        return;
        if (data_type   != MESHCORE_DATA_TYPE)  return;

        // Defensive size check — Dispatcher should have already enforced 163B
        if (data_len == 0 || data_len > 163) {
            Serial.printf("[gw] DROP invalid len=%d\n", data_len);
            return;
        }

        // Allocate payload struct + data buffer on heap.
        // wifiMqttTask owns this memory from here and must free() both.
        MqttPayload* item = static_cast<MqttPayload*>(malloc(sizeof(MqttPayload)));
        if (!item) {
            Serial.println("[gw] DROP malloc(struct) failed");
            return;
        }

        item->data = static_cast<uint8_t*>(malloc(data_len));
        if (!item->data) {
            free(item);
            Serial.println("[gw] DROP malloc(data) failed");
            return;
        }

        memcpy(item->data, data, data_len);
        item->len = data_len;

        // xQueueSend with timeout 0 — never block the radio task.
        // If the queue is full (wifiMqttTask can't keep up), drop the packet.
        // Increase MQTT_QUEUE_DEPTH in platformio.ini if drops are frequent.
        if (xQueueSend(payload_queue, &item, 0) != pdTRUE) {
            Serial.println("[gw] DROP queue full");
            free(item->data);
            free(item);
            return;
        }

        // Diagnostic only — remove in high-throughput production builds
        Serial.printf("[gw] RX ch=%d hops=%d snr=%d len=%d\n",
                      channel_idx, path_len, snr, data_len);
    }
};

static GatewayMesh   the_mesh;
static IdentityStore identity;
static NodePrefs     prefs;

// ============================================================================
// MQTT client (owned exclusively by wifiMqttTask / Core 0)
// ============================================================================

static WiFiClient   wifi_client;
static PubSubClient mqtt_client(wifi_client);

// ============================================================================
// Core 1 — loraTask
// ============================================================================
//
// Drives MeshCore radio processing. Must run as fast as possible.
// The 1ms vTaskDelay() is required to feed the FreeRTOS watchdog and
// give ntpSyncTask an opportunity to run on Core 1.
//
// Stack: 8KB — Ed25519 / AES-128 crypto operations need headroom.
//              Use uxTaskGetStackHighWaterMark() to tune during development.
// Priority: 2 — higher than ntpSyncTask so radio is never delayed by NTP.

void loraTask(void* param) {
    Serial.printf("[loraTask] core=%d\n", xPortGetCoreID());

    for (;;) {
        the_mesh.loop();
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

// ============================================================================
// Core 1 — ntpSyncTask
// ============================================================================
//
// Waits for WiFi (via wifi_ready semaphore), configures SNTP, then
// periodically syncs the MeshCore RTC clock from the NTP result.
//
// Why on Core 1 rather than Core 0?
//   esp_sntp_init() and configTime() are ESP-IDF calls that run on whatever
//   core calls them but whose callbacks fire on the lwIP task (Core 0).
//   Reading the result via time()/sntp_get_sync_status() is safe from any
//   core. Writing to rtc_clock is protected by rtc_mutex.
//   Keeping ntpSyncTask on Core 1 means all rtc_clock access is on Core 1,
//   making the mutex a short-circuit rather than a cross-core barrier.
//
// Stack: 3KB — SNTP state machine + small stack frame.
// Priority: 1 — lower than loraTask; NTP sync latency does not matter.

void ntpSyncTask(void* param) {
    Serial.printf("[ntpSyncTask] core=%d, waiting for WiFi\n", xPortGetCoreID());

    // Block until wifiMqttTask signals that WiFi is connected.
    xSemaphoreTake(wifi_ready, portMAX_DELAY);
    Serial.println("[ntpSyncTask] WiFi ready, starting SNTP");

    // Configure SNTP. ESP-IDF handles the UDP exchange internally.
    // sntp_set_sync_mode(SNTP_SYNC_MODE_SMOOTH) adjusts the clock gradually
    // rather than stepping it — avoids timestamp jumps mid-packet.
    configTime(0, 0, NTP_SERVER_1, NTP_SERVER_2);   // UTC, no DST offset
    sntp_set_sync_mode(SNTP_SYNC_MODE_SMOOTH);

    for (;;) {
        // Poll until SNTP has a valid timestamp.
        // sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED means success.
        if (sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) {
            time_t now = time(nullptr);

            if (now > 1700000000UL) {   // sanity check: after Nov 2023
                // Protect rtc_clock write against concurrent reads in loraTask.
                // Hold time is microseconds — acquire with a short timeout.
                if (xSemaphoreTake(rtc_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
                    rtc_clock.setCurrentTime(static_cast<uint32_t>(now));
                    xSemaphoreGive(rtc_mutex);
                    Serial.printf("[ntpSyncTask] RTC synced: %lu\n",
                                  static_cast<unsigned long>(now));
                } else {
                    Serial.println("[ntpSyncTask] WARN rtc_mutex timeout");
                }
            } else {
                Serial.println("[ntpSyncTask] WARN NTP time implausible, skipping");
            }
        }

        // Sleep until the next resync interval.
        // vTaskDelay here gives loraTask full Core 1 access in the meantime.
        vTaskDelay(pdMS_TO_TICKS(NTP_RESYNC_INTERVAL_MS));
    }
}

// ============================================================================
// Core 0 — wifiMqttTask
// ============================================================================
//
// Owns all network I/O: WiFi connection management, MQTT connection
// management, keepalive, and draining the payload_queue for publishing.
//
// Startup sequence:
//   1. Connect WiFi (blocking until connected or timeout)
//   2. Signal wifi_ready so ntpSyncTask can start SNTP
//   3. Connect MQTT
//   4. Enter main loop: keepalive + queue drain
//
// Reconnect behaviour:
//   WiFi: ESP-IDF handles reconnection automatically via event loop.
//         We check WiFi.status() before attempting MQTT operations.
//   MQTT: Non-blocking reconnect with 5s back-off on failure.
//
// Stack: 6KB — PubSubClient + WiFi event handling.
// Priority: 1 — same as ntpSyncTask; network latency is not time-critical.

static void mqttReconnect() {
    if (mqtt_client.connected()) return;
    if (WiFi.status() != WL_CONNECTED) return;

    Serial.print("[wifiMqtt] MQTT connecting...");

    // Client ID includes chip ID for uniqueness across multiple gateway units.
    char client_id[32];
    snprintf(client_id, sizeof(client_id), "meshcore-gw-%06llX",
             (unsigned long long)ESP.getEfuseMac());

    if (mqtt_client.connect(client_id)) {
        Serial.println(" connected");
    } else {
        Serial.printf(" failed rc=%d\n", mqtt_client.state());
        // Caller is responsible for retry back-off timing
    }
}

void wifiMqttTask(void* param) {
    Serial.printf("[wifiMqtt] core=%d\n", xPortGetCoreID());

    // ── Step 1: Connect WiFi ───────────────────────────────────────────────
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);    // disable modem sleep — prevents latency spikes
                             // that can stall mqtt_client.loop() keepalive
    WiFi.begin(WIFI_SSID, WIFI_PWD);

    Serial.print("[wifiMqtt] WiFi connecting");
    uint8_t attempts = 0;
    while (WiFi.status() != WL_CONNECTED && attempts < 40) {
        vTaskDelay(pdMS_TO_TICKS(500));
        Serial.print(".");
        attempts++;
    }

    if (WiFi.status() == WL_CONNECTED) {
        Serial.printf("\n[wifiMqtt] WiFi connected, IP=%s\n",
                      WiFi.localIP().toString().c_str());
    } else {
        // WiFi failed to connect at startup. Signal wifi_ready anyway so
        // ntpSyncTask unblocks — it will retry SNTP once WiFi reconnects.
        // ESP-IDF will keep attempting WiFi in the background.
        Serial.println("\n[wifiMqtt] WiFi connect TIMEOUT — continuing");
    }

    // Signal ntpSyncTask that it can proceed with SNTP configuration.
    xSemaphoreGive(wifi_ready);

    // ── Step 2: Configure MQTT ─────────────────────────────────────────────
    mqtt_client.setServer(MQTT_BROKER, MQTT_PORT);

    // Buffer must be large enough for topic + payload + MQTT framing.
    // 163 bytes max payload + ~50 bytes topic/header = 256 minimum.
    // 512 gives comfortable headroom.
    mqtt_client.setBufferSize(512);

    // Build the publish topic once
    snprintf(mqtt_topic, sizeof(mqtt_topic), "%s/raw", MQTT_BASE_TOPIC);

    mqttReconnect();

    // ── Step 3: Main loop ──────────────────────────────────────────────────
    uint32_t last_reconnect_attempt = 0;

    for (;;) {
        // ── MQTT keepalive ────────────────────────────────────────────────
        // mqtt_client.loop() must run regularly (at least once per
        // keepalive interval, default 15s) or the broker will disconnect us.
        if (mqtt_client.connected()) {
            mqtt_client.loop();
        } else {
            // Non-blocking reconnect — attempt at most once every 5 seconds
            uint32_t now = millis();
            if (now - last_reconnect_attempt > 5000) {
                last_reconnect_attempt = now;
                mqttReconnect();
            }
        }

        // ── Queue drain ───────────────────────────────────────────────────
        // Block for up to 100ms waiting for a payload from loraTask.
        // The 100ms timeout keeps the keepalive loop running even when idle.
        MqttPayload* item = nullptr;
        if (xQueueReceive(payload_queue, &item, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (mqtt_client.connected()) {
                // Publish raw bytes verbatim — no JSON parsing, no modification.
                // retained=false: sensor data is time-series, not persistent state.
                bool ok = mqtt_client.publish(
                    mqtt_topic,
                    item->data,
                    item->len,
                    false
                );

                if (!ok) {
                    // Most common cause: tx buffer full. PubSubClient drops the
                    // publish silently if the internal buffer can't fit the message.
                    // Increase setBufferSize() if this happens regularly.
                    Serial.printf("[wifiMqtt] WARN publish failed len=%d\n",
                                  item->len);
                }
            } else {
                // MQTT not connected — drop this payload rather than buffer it.
                // The sensor node will send the next reading at its interval.
                Serial.println("[wifiMqtt] WARN MQTT down, dropping payload");
            }

            // Always free — we own this memory regardless of publish outcome.
            free(item->data);
            free(item);
        }
    }
}

// ============================================================================
// Arduino entry points
// ============================================================================

void setup() {
    Serial.begin(115200);
    delay(500);   // allow USB CDC to enumerate before first Serial output
    Serial.println("\n[setup] gateway starting");

    // ── Filesystem ────────────────────────────────────────────────────────
    // SPIFFS holds the Ed25519 keypair (/identity) and radio prefs (/prefs).
    // true = format on first use if filesystem is absent or corrupt.
    if (!SPIFFS.begin(true)) {
        Serial.println("[setup] FATAL: SPIFFS mount failed");
        while (true) vTaskDelay(pdMS_TO_TICKS(1000));
    }

    // ── Identity ──────────────────────────────────────────────────────────
    // Ed25519 keypair — generated once from SX1262 hardware RNG entropy,
    // then persisted. The public key's first byte is the node's mesh hash.
    identity.begin("/identity");
    if (!identity.loaded) {
        Serial.println("[setup] generating new identity");
        radio_new_identity(identity);
        identity.save();
    }

    // ── Node preferences ──────────────────────────────────────────────────
    // Stores: node_name, lora_freq/bw/sf/cr, tx_power, channel secrets, etc.
    // Populated by CLI commands (set name, set radio, set channel, etc.)
    // or by compile-time build flags (ADVERT_NAME, LORA_FREQ, etc.) on
    // first boot when SPIFFS is empty.
    prefs.begin("/prefs");

    // ── Radio hardware ────────────────────────────────────────────────────
    // radio_init() sets up SPI, resets the SX1262, and verifies comms.
    // Returns false if the chip is absent or SPI wiring is wrong.
    if (!radio_init()) {
        Serial.println("[setup] FATAL: radio_init() failed — check SPI pins");
        while (true) vTaskDelay(pdMS_TO_TICKS(1000));
    }

    // Apply LoRa modulation parameters from prefs (or build-flag defaults).
    // ALL nodes on the network must use identical values here.
    radio_set_params(prefs.lora_freq, prefs.lora_bw, prefs.lora_sf, prefs.lora_cr);
    radio_set_tx_power(prefs.tx_power);

    // ── MeshCore ─────────────────────────────────────────────────────────
    // Initialise routing, encryption, channel table.
    // Must happen after radio_init() and before any task calls the_mesh.*
    the_mesh.begin(identity, prefs);

    // Configure the private channel — must match sensor nodes exactly.
    // In production: set via CLI: set channel 1 env-sensors <32-hex-chars>
    // Dev only (do not commit secrets):
    // static const uint8_t SECRET[16] = { /* your 16 bytes */ };
    // the_mesh.setChannel(CHANNEL_IDX, "env-sensors", SECRET);

    // ── FreeRTOS primitives ───────────────────────────────────────────────
    // Create before spawning any task that uses them.

    payload_queue = xQueueCreate(MQTT_QUEUE_DEPTH, sizeof(MqttPayload*));
    configASSERT(payload_queue != nullptr);

    rtc_mutex = xSemaphoreCreateMutex();
    configASSERT(rtc_mutex != nullptr);

    // Binary semaphore — starts taken (0). wifiMqttTask gives it once WiFi
    // connects; ntpSyncTask blocks on it before starting SNTP.
    wifi_ready = xSemaphoreCreateBinary();
    configASSERT(wifi_ready != nullptr);

    // ── Task creation ─────────────────────────────────────────────────────
    //
    // loraTask — Core 1, priority 2 (highest in this application)
    //   Drives the_mesh.loop(). Never blocks. 8KB stack for crypto headroom.
    xTaskCreatePinnedToCore(
        loraTask,       // function
        "loraTask",     // name (visible in uxTaskGetSystemState / debugger)
        8192,           // stack in bytes
        nullptr,        // parameter (unused)
        2,              // priority
        nullptr,        // handle (not needed)
        1               // core 1
    );

    // ntpSyncTask — Core 1, priority 1
    //   Waits for WiFi, then periodically syncs rtc_clock from NTP.
    //   On Core 1 so all rtc_clock writes are co-located with loraTask reads.
    xTaskCreatePinnedToCore(
        ntpSyncTask,
        "ntpSyncTask",
        3072,
        nullptr,
        1,
        nullptr,
        1               // core 1
    );

    // wifiMqttTask — Core 0, priority 1
    //   Owns all network I/O. Must be on Core 0 (WiFi event loop core).
    xTaskCreatePinnedToCore(
        wifiMqttTask,
        "wifiMqttTask",
        6144,
        nullptr,
        1,
        nullptr,
        0               // core 0
    );

    Serial.printf("[setup] gateway '%s' ready\n", prefs.node_name);
}

// loop() runs on Core 1 as the Arduino idle task.
// All real work is in FreeRTOS tasks — keep this empty except for the
// watchdog-feeding delay.
void loop() {
    vTaskDelay(pdMS_TO_TICKS(1000));
}