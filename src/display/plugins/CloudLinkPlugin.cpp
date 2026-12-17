#include "CloudLinkPlugin.h"

#if defined(GAGGIMATE_CLOUDLINK) && !defined(GAGGIMATE_SIM)

#include "../core/Controller.h"
#include "../core/Event.h"
#include <ArduinoJson.h>
#include <ca_bundle.h>
#include <cstring>
#include <display/util/PsramAllocator.h>
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_transport_ssl.h>
#include <esp_transport_tcp.h>
#include <esp_transport_ws.h>
#include <mbedtls/platform.h>
#include <soc/soc_memory_types.h>
#include <version.h>

// ---- Build-time configuration (set through environment variables, see platformio.ini) ----
#ifndef CLOUDLINK_URL
#define CLOUDLINK_URL ""
#endif
#ifndef CLOUDLINK_TOKEN
#define CLOUDLINK_TOKEN ""
#endif
#ifndef CLOUDLINK_TELEMETRY_MS
#define CLOUDLINK_TELEMETRY_MS 1000
#endif
#ifndef CLOUDLINK_HEAP_MS
#define CLOUDLINK_HEAP_MS 10000
#endif
#ifndef CLOUDLINK_TASK_STACK
#define CLOUDLINK_TASK_STACK 8192
#endif
#ifndef CLOUDLINK_TASK_CORE
#define CLOUDLINK_TASK_CORE 0
#endif
#ifndef CLOUDLINK_TASK_PRIO
#define CLOUDLINK_TASK_PRIO 1 // below Controller::loopLogic (3): a TLS handshake must not delay temperature control
#endif
#if defined(CLOUDLINK_TLS_PSRAM) && (CLOUDLINK_TLS_PSRAM + 0)
static constexpr bool TLS_PSRAM = true;
#else
static constexpr bool TLS_PSRAM = false;
#endif

static constexpr char LOG_TAG[] = "CloudLink";
static constexpr int RX_BUF_SIZE = 2048;
static constexpr int OUT_QUEUE_DEPTH = 16;
static constexpr int CONNECT_TIMEOUT_MS = 15000;
static constexpr int SEND_TIMEOUT_MS = 5000;
static constexpr uint32_t PING_PERIOD_MS = 20000;
static constexpr uint32_t BACKOFF_MIN_MS = 2000;
static constexpr uint32_t BACKOFF_MAX_MS = 60000;

// ---- mbedTLS allocation tracking ----
// mbedTLS allocates through a replaceable calloc/free (MBEDTLS_PLATFORM_MEMORY). Wrapping it
// tells us exactly how much RAM TLS holds, and lets us try moving its large buffers to PSRAM.
// The stock allocator (CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC) uses internal RAM only.
// This covers every mbedTLS user (WPA, OTA, HomeKit), not only the cloud link.
namespace {
constexpr size_t TLS_PSRAM_MIN_BYTES = 1024; // only the large blocks (record buffers) move to PSRAM

std::atomic<int32_t> tlsInternal{0};
std::atomic<int32_t> tlsPsram{0};
std::atomic<int32_t> tlsInternalPeak{0};

void raisePeak(std::atomic<int32_t> &peak, int32_t value) {
    int32_t prev = peak.load();
    while (value > prev && !peak.compare_exchange_weak(prev, value)) {
    }
}

void account(void *p, int32_t sign) {
    const int32_t size = static_cast<int32_t>(heap_caps_get_allocated_size(p)) * sign;
    if (esp_ptr_external_ram(p)) {
        tlsPsram += size;
    } else {
        raisePeak(tlsInternalPeak, tlsInternal.fetch_add(size) + size);
    }
}

void *trackedCalloc(size_t n, size_t size) {
    if (size != 0 && n > SIZE_MAX / size)
        return nullptr;
    void *p = nullptr;
    if (TLS_PSRAM && n * size >= TLS_PSRAM_MIN_BYTES)
        p = heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == nullptr)
        p = heap_caps_calloc(n, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT); // same as the stock allocator
    if (p != nullptr)
        account(p, 1);
    return p;
}

void trackedFree(void *p) {
    if (p == nullptr)
        return;
    account(p, -1); // blocks allocated before install can push this below zero; reports clamp it
    heap_caps_free(p);
}

int32_t clampZero(int32_t v) { return v < 0 ? 0 : v; }

bool parseUrl(const std::string &url, bool &secure, std::string &host, int &port, std::string &path) {
    std::string rest;
    if (url.rfind("wss://", 0) == 0) {
        secure = true;
        port = 443;
        rest = url.substr(6);
    } else if (url.rfind("ws://", 0) == 0) {
        secure = false;
        port = 80;
        rest = url.substr(5);
    } else {
        return false;
    }
    const size_t slash = rest.find('/');
    std::string hostPort = rest.substr(0, slash);
    path = slash == std::string::npos ? "/" : rest.substr(slash);
    const size_t colon = hostPort.find(':');
    if (colon != std::string::npos) {
        port = atoi(hostPort.substr(colon + 1).c_str());
        hostPort = hostPort.substr(0, colon);
    }
    host = hostPort;
    return !host.empty() && port > 0;
}

void updateMax(std::atomic<uint32_t> &max, uint32_t value) {
    uint32_t prev = max.load();
    while (value > prev && !max.compare_exchange_weak(prev, value)) {
    }
}
} // namespace

// ---- Main-loop side ----

void CloudLinkPlugin::setup(Controller *c, PluginManager *pluginManager) {
    controller = c;
    if (!parseUrl(CLOUDLINK_URL, secure, host, port, path)) {
        ESP_LOGE(LOG_TAG, "CLOUDLINK_URL is empty or not ws(s)://host[:port]/path; cloud link disabled");
        return;
    }
    if (strlen(CLOUDLINK_TOKEN) == 0) {
        ESP_LOGE(LOG_TAG, "CLOUDLINK_TOKEN is empty; cloud link disabled");
        return;
    }
    if (!secure) {
        ESP_LOGW(LOG_TAG, "Plain ws:// URL: no TLS, so heap numbers will not reflect a real deployment");
    }
    headers = std::string("Authorization: Bearer ") + CLOUDLINK_TOKEN + "\r\n";

    // Before WiFi starts, so every mbedTLS allocation from here on is counted.
    mbedtls_platform_set_calloc_free(trackedCalloc, trackedFree);

    outQueue = xQueueCreate(OUT_QUEUE_DEPTH, sizeof(OutMsg));
    rxBuf = static_cast<char *>(heap_caps_malloc(RX_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (rxBuf == nullptr)
        rxBuf = static_cast<char *>(heap_caps_malloc(RX_BUF_SIZE, MALLOC_CAP_DEFAULT));
    if (outQueue == nullptr || rxBuf == nullptr) {
        ESP_LOGE(LOG_TAG, "Out of memory; cloud link disabled");
        return;
    }

    pluginManager->on("controller:wifi:connect", [this](Event const &event) {
        if (event.getInt("AP") == 0)
            wifiUp = true;
    });
    pluginManager->on("controller:wifi:disconnect", [this](Event const &) { wifiUp = false; });

    if (xTaskCreatePinnedToCore(taskEntry, "cloudlink", CLOUDLINK_TASK_STACK, this, CLOUDLINK_TASK_PRIO, &task,
                                CLOUDLINK_TASK_CORE) != pdPASS) {
        ESP_LOGE(LOG_TAG, "Could not start the link task; cloud link disabled");
        task = nullptr;
        return;
    }
    ESP_LOGI(LOG_TAG, "Cloud link to %s://%s:%d%s (TLS buffers in %s, task stack %d on core %d)", secure ? "wss" : "ws",
             host.c_str(), port, path.c_str(), TLS_PSRAM ? "PSRAM" : "internal RAM", CLOUDLINK_TASK_STACK, CLOUDLINK_TASK_CORE);
}

void CloudLinkPlugin::loop() {
    const unsigned long now = millis();
    if (lastLoop != 0)
        updateMax(maxLoopGapMs, now - lastLoop);
    lastLoop = now;
    if (task == nullptr)
        return;

    if (helloPending.exchange(false)) {
        JsonDocument doc(&psramAllocator);
        doc["tp"] = "evt:cloudlink:hello";
        doc["fw"] = BUILD_GIT_VERSION;
        doc["built"] = BUILD_TIMESTAMP;
#ifdef GAGGIMATE_HEADLESS
        doc["hw"] = "headless";
#else
        doc["hw"] = "display";
#endif
        doc["tlsPsram"] = TLS_PSRAM;
        doc["stack"] = CLOUDLINK_TASK_STACK;
        doc["telemetryMs"] = CLOUDLINK_TELEMETRY_MS;
        doc["heapMs"] = CLOUDLINK_HEAP_MS;
        String out;
        serializeJson(doc, out);
        enqueue(out);
    }

    if (connected && now - lastTelemetry >= CLOUDLINK_TELEMETRY_MS) {
        lastTelemetry = now;
        // Roughly the size and shape of the fast evt:status frame the web UI receives.
        JsonDocument doc(&psramAllocator);
        doc["tp"] = "evt:status";
        doc["ct"] = controller->getCurrentTemp();
        doc["tt"] = controller->getTargetTemp();
        doc["pr"] = controller->getCurrentPressure();
        doc["m"] = controller->getMode();
        doc["act"] = controller->isActive();
        doc["up"] = now / 1000;
        String out;
        serializeJson(doc, out);
        enqueue(out);
    }

    if (now - lastHeap >= CLOUDLINK_HEAP_MS || heapRequested.exchange(false)) {
        lastHeap = now;
        const String report = heapReport();
        ESP_LOGI(LOG_TAG, "%s", report.c_str());
        enqueue(report);
    }
}

String CloudLinkPlugin::heapReport() {
    JsonDocument doc(&psramAllocator);
    doc["tp"] = "evt:cloudlink:heap";
    doc["up"] = millis() / 1000;
    doc["phase"] = connected ? "connected" : (wifiUp ? "wifi" : "nowifi");
    // Internal RAM: the scarce resource (LVGL, WiFi, BLE, task stacks compete for it).
    doc["if"] = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    doc["il"] = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    doc["im"] = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL); // lowest since boot
    doc["pf"] = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    doc["pl"] = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    // mbedTLS (all users): bytes held now, and the peak in internal RAM since the last connect attempt.
    doc["tlsI"] = clampZero(tlsInternal.load());
    doc["tlsIPeak"] = clampZero(tlsInternalPeak.load());
    doc["tlsP"] = clampZero(tlsPsram.load());
    doc["tlsPsram"] = TLS_PSRAM;
    doc["stackFree"] = task ? uxTaskGetStackHighWaterMark(task) : 0; // bytes never used by the link task
    doc["loopGapMax"] = maxLoopGapMs.exchange(0);                    // main loop stall since the last report
    doc["sendMax"] = maxSendMs.exchange(0);
    doc["ctlHealthy"] = controller->isTaskHealthy();
    doc["hsMs"] = lastHandshakeMs.load();
    doc["conn"] = connects.load();
    doc["connFail"] = failedConnects.load();
    doc["disc"] = disconnects.load();
    doc["drops"] = drops.load();
    doc["tx"] = txBytes.load();
    doc["rx"] = rxBytes.load();
    doc["connSec"] = connected ? (millis() - connectedSince.load()) / 1000 : 0;
    String out;
    serializeJson(doc, out);
    return out;
}

bool CloudLinkPlugin::enqueue(const String &msg) {
    if (outQueue == nullptr || !connected)
        return false; // nothing is buffered while offline
    char *data = static_cast<char *>(heap_caps_malloc(msg.length(), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (data == nullptr) {
        drops++;
        return false;
    }
    memcpy(data, msg.c_str(), msg.length());
    OutMsg out{data, static_cast<uint16_t>(msg.length())};
    if (xQueueSend(outQueue, &out, 0) != pdTRUE) {
        heap_caps_free(data);
        drops++;
        return false;
    }
    return true;
}

// ---- Link task side ----

void CloudLinkPlugin::taskEntry(void *arg) { static_cast<CloudLinkPlugin *>(arg)->run(); }

void CloudLinkPlugin::run() {
    uint32_t backoff = BACKOFF_MIN_MS;
    uint32_t nextAttempt = 0;
    uint32_t lastPing = 0;
    for (;;) {
        if (!connected) {
            drainQueue(false);
            if (!wifiUp || static_cast<int32_t>(millis() - nextAttempt) < 0) {
                vTaskDelay(pdMS_TO_TICKS(200));
                continue;
            }
            if (connectOnce()) {
                backoff = BACKOFF_MIN_MS;
                lastPing = millis();
            } else {
                nextAttempt = millis() + backoff;
                backoff = std::min(backoff * 2, BACKOFF_MAX_MS);
            }
            continue;
        }

        if (!wifiUp) {
            closeTransport("wifi down");
            continue;
        }

        drainQueue(true);
        if (!connected)
            continue;

        const int ready = esp_transport_poll_read(ws, 50);
        if (ready < 0) {
            closeTransport("poll error");
            continue;
        }
        if (ready > 0) {
            int n = esp_transport_read(ws, rxBuf, RX_BUF_SIZE - 1, 1000);
            if (n < 0) {
                closeTransport("read error");
                continue;
            }
            const int opcode = esp_transport_ws_get_read_opcode(ws) & 0x0f;
            if (opcode == WS_TRANSPORT_OPCODES_CLOSE) {
                closeTransport("closed by server");
                continue;
            }
            const int payloadLen = esp_transport_ws_get_read_payload_len(ws);
            // A frame can arrive in pieces; read the rest of this frame (only this frame).
            while (n > 0 && n < payloadLen && n < RX_BUF_SIZE - 1) {
                const int m = esp_transport_read(ws, rxBuf + n, RX_BUF_SIZE - 1 - n, 1000);
                if (m <= 0)
                    break;
                n += m;
            }
            rxBytes += n;
            if (n < payloadLen) {
                ESP_LOGW(LOG_TAG, "Dropping a %d byte frame (buffer %d)", payloadLen, RX_BUF_SIZE);
                closeTransport("oversized frame"); // simplest way to resync for a spike
                continue;
            }
            if (opcode == WS_TRANSPORT_OPCODES_TEXT && n > 0) {
                rxBuf[n] = '\0';
                handleIncoming(rxBuf, n);
            }
        }

        if (millis() - lastPing >= PING_PERIOD_MS) {
            lastPing = millis();
            if (esp_transport_ws_send_raw(
                    ws, static_cast<ws_transport_opcodes_t>(WS_TRANSPORT_OPCODES_PING | WS_TRANSPORT_OPCODES_FIN), nullptr, 0,
                    SEND_TIMEOUT_MS) < 0) {
                closeTransport("ping failed");
            }
        }
    }
}

bool CloudLinkPlugin::connectOnce() {
    if (ws == nullptr) {
        // Created once and reused across reconnects, like esp_websocket_client does.
        if (secure) {
            ssl = esp_transport_ssl_init();
            if (ssl != nullptr) {
                arduino_esp_crt_bundle_set(gm_ca_bundle); // the same trusted roots as OTA (GM-296)
                esp_transport_ssl_crt_bundle_attach(ssl, arduino_esp_crt_bundle_attach);
            }
        } else {
            ssl = esp_transport_tcp_init();
        }
        if (ssl != nullptr)
            ws = esp_transport_ws_init(ssl);
        if (ws == nullptr) {
            ESP_LOGE(LOG_TAG, "Could not create the transport");
            failedConnects++;
            return false;
        }
        esp_transport_ws_config_t config = {};
        config.ws_path = path.c_str();
        config.user_agent = "GaggiMate-CloudLink";
        config.headers = headers.c_str();
        config.propagate_control_frames = false; // the transport answers pings and close frames itself
        esp_transport_ws_set_config(ws, &config);
    }

    tlsInternalPeak = tlsInternal.load();
    const uint32_t freeBefore = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const uint32_t start = millis();
    const int result = esp_transport_connect(ws, host.c_str(), port, CONNECT_TIMEOUT_MS);
    lastHandshakeMs = millis() - start;
    if (result < 0) {
        failedConnects++;
        ESP_LOGW(LOG_TAG, "Connect failed after %u ms (errno %d)", lastHandshakeMs.load(), esp_transport_get_errno(ws));
        esp_transport_close(ws);
        return false;
    }
    connectedSince = millis();
    connected = true;
    connects++;
    helloPending = true;
    ESP_LOGI(LOG_TAG, "Connected in %u ms; internal free %u -> %u, mbedTLS internal %d (peak %d), PSRAM %d",
             lastHandshakeMs.load(), freeBefore, heap_caps_get_free_size(MALLOC_CAP_INTERNAL), clampZero(tlsInternal.load()),
             clampZero(tlsInternalPeak.load()), clampZero(tlsPsram.load()));
    return true;
}

void CloudLinkPlugin::closeTransport(const char *reason) {
    if (ws != nullptr)
        esp_transport_close(ws);
    if (connected) {
        disconnects++;
        ESP_LOGW(LOG_TAG, "Disconnected (%s) after %u s", reason, (millis() - connectedSince.load()) / 1000);
    }
    connected = false;
}

bool CloudLinkPlugin::sendText(const char *data, int len) {
    const uint32_t start = millis();
    const int sent =
        esp_transport_ws_send_raw(ws, static_cast<ws_transport_opcodes_t>(WS_TRANSPORT_OPCODES_TEXT | WS_TRANSPORT_OPCODES_FIN),
                                  data, len, SEND_TIMEOUT_MS);
    updateMax(maxSendMs, millis() - start);
    if (sent < 0)
        return false;
    txBytes += len;
    return true;
}

void CloudLinkPlugin::drainQueue(bool canSend) {
    OutMsg msg;
    while (xQueueReceive(outQueue, &msg, 0) == pdTRUE) {
        if (canSend && connected) {
            if (!sendText(msg.data, msg.len))
                closeTransport("send failed");
        } else {
            drops++;
        }
        heap_caps_free(msg.data);
    }
}

void CloudLinkPlugin::handleIncoming(char *data, int len) {
    JsonDocument doc(&psramAllocator);
    if (deserializeJson(doc, data, len))
        return;
    const char *type = doc["tp"] | "";
    if (strcmp(type, "req:ping") == 0) {
        // Round trip for the relay's latency check; answered here so it measures the link, not the main loop.
        JsonDocument reply(&psramAllocator);
        reply["tp"] = "res:ping";
        reply["rid"] = doc["rid"];
        reply["up"] = millis();
        char out[128];
        const size_t outLen = serializeJson(reply, out, sizeof(out));
        if (!sendText(out, static_cast<int>(outLen)))
            closeTransport("send failed");
    } else if (strcmp(type, "req:heap") == 0) {
        heapRequested = true; // the main loop sends a report on its next pass
    }
}

#endif // GAGGIMATE_CLOUDLINK && !GAGGIMATE_SIM
