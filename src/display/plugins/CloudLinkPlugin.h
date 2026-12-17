#ifndef CLOUDLINKPLUGIN_H
#define CLOUDLINKPLUGIN_H

// SPIKE (not for release): keeps an outbound WebSocket (wss://) open to a cloud relay
// and reports what it costs in RAM, so we can decide whether a remote MCP server can
// reach the machine this way. Only built with -DGAGGIMATE_CLOUDLINK (the
// display-cloudlink / display-headless-cloudlink envs). See docs/cloudlink-spike.md.

#if defined(GAGGIMATE_CLOUDLINK) && !defined(GAGGIMATE_SIM)

#include "../core/Plugin.h"
#include <Arduino.h>
#include <atomic>
#include <esp_transport.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <string>

class CloudLinkPlugin : public Plugin {
  public:
    void setup(Controller *controller, PluginManager *pluginManager) override;
    void loop() override;

  private:
    struct OutMsg {
        char *data; // PSRAM, freed by the link task after sending (or dropping)
        uint16_t len;
    };

    // Link task (owns the transport; never touches Controller or PluginManager).
    static void taskEntry(void *arg);
    void run();
    bool connectOnce();
    void closeTransport(const char *reason);
    bool sendText(const char *data, int len);
    void handleIncoming(char *data, int len);
    void drainQueue(bool canSend);

    // Any task.
    bool enqueue(const String &msg);
    String heapReport(); // main loop only

    Controller *controller = nullptr;

    // Parsed from CLOUDLINK_URL.
    bool secure = true;
    std::string host;
    std::string path;
    int port = 443;
    std::string headers; // "Authorization: Bearer ...\r\n"

    esp_transport_handle_t ssl = nullptr; // or tcp for ws:// test URLs
    esp_transport_handle_t ws = nullptr;
    TaskHandle_t task = nullptr;
    QueueHandle_t outQueue = nullptr;
    char *rxBuf = nullptr;

    std::atomic<bool> wifiUp{false};
    std::atomic<bool> connected{false};
    std::atomic<bool> helloPending{false};
    std::atomic<bool> heapRequested{false};

    // Stats, written by the link task and read by the main loop.
    std::atomic<uint32_t> connects{0};
    std::atomic<uint32_t> failedConnects{0};
    std::atomic<uint32_t> disconnects{0};
    std::atomic<uint32_t> drops{0};
    std::atomic<uint32_t> txBytes{0};
    std::atomic<uint32_t> rxBytes{0};
    std::atomic<uint32_t> maxSendMs{0};
    std::atomic<uint32_t> lastHandshakeMs{0};
    std::atomic<uint32_t> connectedSince{0};

    // Main loop.
    unsigned long lastLoop = 0;
    std::atomic<uint32_t> maxLoopGapMs{0};
    unsigned long lastTelemetry = 0;
    unsigned long lastHeap = 0;
};

#endif // GAGGIMATE_CLOUDLINK && !GAGGIMATE_SIM
#endif // CLOUDLINKPLUGIN_H
