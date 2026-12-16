// doorbell3 — ESP-IDF port of the doorbell2 Arduino app.
//
// Plays MP3 chimes (queued, never dropped) on MQTT command, speaks text via a
// FastKoko (Kokoro-FastAPI) TTS server (MQTT "say" or POST /say), reports
// LD2450 radar presence/tracking over MQTT, persists settings in NVS, exposes
// a health endpoint, and keeps NTP time. Audio runs in its own task so a
// chime can never block the doorbell.

#include <string>
#include <regex>
#include <ctime>
#include <cstdlib>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"

#include "NvsStorageManager.h"
#include "WifiManager.h"
#include "Settings.h"
#include "AudioPlayer.h"
#include "BellStore.h"
#include "MqttClient.h"
#include "WifiWebServer.h"
#include "DoorbellWebServer.h"
#include "JsonWrapper.h"
#include "Ld2450.h"
#include "LocalEP.h"
#include "RadarPublisher.h"
#include "TtsRequest.h"

static const char* TAG = "doorbell3";

namespace {

struct App {
    Settings*    settings;
    AudioPlayer* player;
    MqttClient*  mqtt;
    WiFiManager* wifi;
    Ld2450*      radar = nullptr;   // set in app_main, for the link counters
};

// Set once in app_main. The setup portal listens on port 80, the same port as
// the control server, so one has to be out of the way before the other can bind.
DoorbellWebServer* g_web = nullptr;

// Called by WiFiManager from the task that opens or closes the portal, never
// from the Wi-Fi event handler, so stopping and starting the server here cannot
// deadlock (httpd_stop waits for the server task).
void onPortalState(bool open, void*) {
    if (g_web == nullptr) return;
    if (open) {
        ESP_LOGW(TAG, "setup portal open: releasing port 80");
        g_web->stop();
        return;
    }
    const esp_err_t err = g_web->start();
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "setup portal closed: control server on port 80");
    } else {
        ESP_LOGE(TAG, "control server did not come back: %s", esp_err_to_name(err));
    }
}

std::string uptimeString() {
    uint32_t seconds = (uint32_t)(esp_timer_get_time() / 1000000ULL);
    uint32_t days = seconds / 86400; seconds %= 86400;
    uint32_t hours = seconds / 3600; seconds %= 3600;
    uint32_t minutes = seconds / 60;
    return std::to_string(days) + "d " + std::to_string(hours) + "h " +
           std::to_string(minutes) + "m";
}

std::string localIp() {
    char buf[16] = "0.0.0.0";
    esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip;
    if (netif && esp_netif_get_ip_info(netif, &ip) == ESP_OK) {
        esp_ip4addr_ntoa(&ip.ip, buf, sizeof(buf));
    }
    return std::string(buf);
}

// Radar event sink: presence/tracking over MQTT (publish queues while offline).
class MqttRadarPublisher : public RadarPublisher {
public:
    MqttRadarPublisher(MqttClient& mqtt, Settings& settings)
        : mqtt_(mqtt), settings_(settings) {}

    void publishPresence(bool entry, const Value* v) override {
        JsonWrapper d;
        d.AddItem("entry", entry);
        d.AddTime();
        if (entry && v) v->toJson(d);
        mqtt_.publish("tele/" + settings_.sensorName + "/presence", d.ToString());
    }

    void publishTracking(const Value* v) override {
        JsonWrapper d;
        d.AddTime();
        if (v) v->toJson(d);
        mqtt_.publish("tele/" + settings_.sensorName + "/tracking", d.ToString());
    }

private:
    MqttClient& mqtt_;
    Settings&   settings_;
};

// Queue a TTS request for `text` against the configured FastKoko server.
// Fail-fast: refuses (and logs) when tts_url is blanked.
bool say(App* app, const std::string& text, const std::string& voice, int volume) {
    if (app->settings->ttsUrl.empty()) {
        ESP_LOGE(TAG, "say: tts_url not configured (set it via cmnd settings or POST /config)");
        return false;
    }
    const std::string& v = voice.empty() ? app->settings->ttsVoice : voice;
    return app->player->enqueue(app->settings->ttsUrl, tts::requestBody(text, v), volume);
}

// ---- MQTT command handlers (cmnd/<name>/<cmd>) ----

esp_err_t handleSay(MqttClient*, const std::string&, const JsonWrapper& d, void* ctx) {
    auto* app = static_cast<App*>(ctx);
    std::string text;
    if (!d.GetField("text", text) || text.empty()) {
        ESP_LOGW(TAG, "say command without text");
        return ESP_OK;
    }
    std::string voice;
    d.GetField("voice", voice);
    int volume = -1;
    d.GetField("volume", volume);
    say(app, text, voice, volume);
    return ESP_OK;
}

// One item of a play queue: a flash bell, a network URL or a TTS sentence.
bool queuePlayItem(App* app, const cJSON* item, int parentVolume) {
    int volume = parentVolume;
    const cJSON* v = cJSON_GetObjectItem(item, "volume");
    if (cJSON_IsNumber(v)) volume = static_cast<int>(v->valuedouble);

    const cJSON* bell = cJSON_GetObjectItem(item, "bell");
    if (cJSON_IsString(bell) && bell->valuestring[0]) {
        return app->player->enqueue(std::string("bell:") + bell->valuestring, volume);
    }
    const cJSON* url = cJSON_GetObjectItem(item, "url");
    if (cJSON_IsString(url) && url->valuestring[0]) {
        return app->player->enqueue(url->valuestring, volume);
    }
    const cJSON* text = cJSON_GetObjectItem(item, "text");
    if (cJSON_IsString(text) && text->valuestring[0]) {
        std::string voice;
        const cJSON* jv = cJSON_GetObjectItem(item, "voice");
        if (cJSON_IsString(jv)) voice = jv->valuestring;
        return say(app, text->valuestring, voice, volume);
    }
    return false;
}

esp_err_t handlePlay(MqttClient*, const std::string&, const JsonWrapper& d, void* ctx) {
    auto* app = static_cast<App*>(ctx);
    int volume = -1;
    d.GetField("volume", volume);

    const cJSON* queue = d.Raw() ? cJSON_GetObjectItem(d.Raw(), "queue") : nullptr;
    if (cJSON_IsArray(queue)) {
        int queued = 0;
        const cJSON* item = nullptr;
        cJSON_ArrayForEach(item, queue) {
            if (!queuePlayItem(app, item, volume)) {
                ESP_LOGW(TAG, "play queue: item %d not queued", queued);
                break;
            }
            ++queued;
        }
        if (queued == 0) ESP_LOGW(TAG, "play queue was empty or invalid");
        return ESP_OK;
    }

    bool any = false;
    std::string bell;
    if (d.GetField("bell", bell) && !bell.empty()) {
        app->player->enqueue("bell:" + bell, volume);
        any = true;
    }
    std::string url;
    if (d.GetField("url", url) && !url.empty()) {
        app->player->enqueue(url, volume);
        any = true;
    }
    std::string text;
    if (d.GetField("text", text) && !text.empty()) {
        std::string voice;
        d.GetField("voice", voice);
        say(app, text, voice, volume);
        any = true;
    }
    if (!any) ESP_LOGW(TAG, "play command without bell, url or text");
    return ESP_OK;
}

esp_err_t handleSettings(MqttClient*, const std::string&, const JsonWrapper& d, void* ctx) {
    auto* app = static_cast<App*>(ctx);
    auto changes = app->settings->loadFromJson(d);
    app->settings->save();
    for (auto c : changes) {
        if (c == Settings::Change::VolumeChanged) {
            app->player->setDefaultVolume(app->settings->volume);
        }
    }
    app->settings->log();
    return ESP_OK;
}

esp_err_t handleRestart(MqttClient*, const std::string&, const JsonWrapper&, void*) {
    ESP_LOGW(TAG, "restart requested");
    esp_restart();
    return ESP_OK;
}

esp_err_t handleReprovision(MqttClient*, const std::string&, const JsonWrapper&, void* ctx) {
    ESP_LOGW(TAG, "reprovision requested");
    static_cast<App*>(ctx)->wifi->clear();  // clears Wi-Fi creds and restarts
    return ESP_OK;
}

// --- OTA rollback verification ---
//
// A freshly-OTA'd image boots in PENDING_VERIFY: the bootloader will roll it
// back to the previous slot on the next reset unless the running app declares
// itself good. We declare it good only after the device actually gets back on
// the network, so an image that boots but can't reach Wi-Fi is rolled back
// instead of stranding an unreachable (un-OTA-able) device.
//
// Only PENDING_VERIFY images are touched: a wired first-flash is UNDEFINED, so
// this never interferes with normal/bench boots, and a real OTA always has a
// valid previous slot to roll back to.
constexpr int OTA_VERIFY_TIMEOUT_MS = 120000;  // creds survive an OTA, so reconnect is seconds; this is slack
SemaphoreHandle_t s_got_ip = nullptr;

void onGotIp(void*, esp_event_base_t base, int32_t id, void*) {
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP && s_got_ip) {
        xSemaphoreGive(s_got_ip);
    }
}

void otaVerifyTask(void*) {
    const esp_partition_t* running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(running, &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGW(TAG, "OTA: image pending verify; waiting up to %ds for connectivity",
                 OTA_VERIFY_TIMEOUT_MS / 1000);
        if (xSemaphoreTake(s_got_ip, pdMS_TO_TICKS(OTA_VERIFY_TIMEOUT_MS)) == pdTRUE) {
            esp_ota_mark_app_valid_cancel_rollback();
            ESP_LOGI(TAG, "OTA: connectivity confirmed, image marked valid (rollback cancelled)");
        } else {
            ESP_LOGE(TAG, "OTA: no IP within timeout; rolling back to previous image");
            esp_ota_mark_app_invalid_rollback_and_reboot();  // reboots on success
            // Only reached if rollback was impossible (no valid previous slot).
            // Keep running this image rather than reboot-looping in PENDING_VERIFY.
            ESP_LOGE(TAG, "OTA: rollback not possible; keeping current image");
            esp_ota_mark_app_valid_cancel_rollback();
        }
    }
    vTaskDelete(nullptr);
}

void radarTask(void* arg) {
    auto* radar = static_cast<RadarSensor*>(arg);
    for (;;) {
        radar->process();
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

void telemetryTask(void* arg) {
    auto* app = static_cast<App*>(arg);
    const std::string base = "tele/" + app->settings->sensorName + "/";

    // Wait (bounded) for SNTP so the init timestamp is real.
    for (int i = 0; i < 20 && time(nullptr) < 1700000000; ++i) {
        vTaskDelay(pdMS_TO_TICKS(500));
    }

    // Build identity from the app descriptor embedded in the image (version is
    // git describe, e.g. "9bbad4c-dirty"), so a deploy is verifiable from MQTT.
    const esp_app_desc_t* desc = esp_app_get_description();
    JsonWrapper init;
    init.AddItem("version", 3);
    init.AddItem("build", std::string(desc->version));
    init.AddItem("built", std::string(desc->date) + " " + std::string(desc->time));
    init.AddTime();
    init.AddItem("hostname", app->settings->sensorName);
    init.AddItem("ip", localIp());
    app->mqtt->publish(base + "init", init.ToString());

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(60000));
        JsonWrapper d;
        d.AddTime();
        d.AddItem("uptime", uptimeString());
        d.AddItem("heap_free", (int)esp_get_free_heap_size());
        d.AddItem("heap_min_free", (int)esp_get_minimum_free_heap_size());
        if (app->radar != nullptr) {
            d.AddItem("radar_frames",     (int)app->radar->frames());
            d.AddItem("radar_bad_frames", (int)app->radar->badFrames());
            d.AddItem("radar_age_ms",     (int)app->radar->msSinceFrame());
        }
        // What the last clip actually delivered, so a report of "the start is
        // missing" can be checked against the number instead of a memory.
        d.AddItem("audio_last_ms",      (int)app->player->lastClipMs());
        d.AddItem("audio_first_ms",     (int)app->player->firstFrameMs());
        app->mqtt->publish(base + "status", d.ToString());
    }
}

}  // namespace

extern "C" void app_main(void) {
    static NvsStorageManager nvs;
    static Settings settings(nvs);
    settings.log();

    // Created before Wi-Fi starts so the got-IP handler can signal it. Binary
    // semaphore retains the token if IP arrives before the verify task waits.
    s_got_ip = xSemaphoreCreateBinary();

    // Wi-Fi: an open setup access point on first boot, else reconnect. The
    // portal's name is the device's own, so a phone never has to guess which
    // "wifi-setup" it is looking at. The onGotIp handler feeds OTA rollback
    // verification.
    static std::string apSsid = settings.sensorName + "-setup";
    static WiFiManager wifi(nvs, onGotIp, nullptr, /*clear_settings=*/false,
                            /*ap_portal=*/true, apSsid.c_str());
    std::string host = settings.sensorName;
    wifi.configSetHostName(host);

    // Modem power save (the IDF default) sleeps the radio between DTIM beacons,
    // stalling HTTP for 100-300 ms at a time — audible as chopped audio. This
    // device is mains-powered, so keep the radio awake.
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    // NTP time in the configured timezone.
    setenv("TZ", settings.tz.c_str(), 1);
    tzset();
    esp_sntp_config_t sntp_cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_netif_sntp_init(&sntp_cfg);

    // Audio player (its own task + queue), with the flash chime store as its
    // local source for "bell:<name>" URLs.
    static BellStore bells;
    bells.init();
    AudioPlayerConfig acfg;
    acfg.flash_read = [](void* ctx, const char* name, uint32_t offset, uint8_t* out,
                         uint32_t maxLen) -> int {
        return static_cast<BellStore*>(ctx)->read(name, offset, out, maxLen);
    };
    acfg.flash_ctx = &bells;
    static AudioPlayer player(acfg);
    player.setDefaultVolume(settings.volume);
    player.start();

    // MQTT (anonymous, plain mqtt://, with a Last-Will on the status topic).
    static std::string uri = "mqtt://" + settings.mqttServer + ":" + std::to_string(settings.mqttPort);
    static std::string statusTopic = "tele/" + settings.sensorName + "/status";
    static std::string lwt = "{\"status\":\"offline\"}";
    static esp_mqtt_client_config_t mcfg = {};
    mcfg.broker.address.uri        = uri.c_str();
    mcfg.credentials.client_id     = settings.sensorName.c_str();
    mcfg.session.last_will.topic   = statusTopic.c_str();
    mcfg.session.last_will.msg     = lwt.c_str();
    mcfg.session.last_will.msg_len = (int)lwt.size();
    mcfg.session.last_will.qos     = 1;
    static MqttClient mqtt(mcfg, settings.sensorName);

    static App app{ &settings, &player, &mqtt, &wifi };

    const std::string b = "cmnd/" + settings.sensorName + "/";
    mqtt.registerHandler(b + "say",         std::regex(b + "say"),         handleSay,         &app);
    mqtt.registerHandler(b + "play",        std::regex(b + "play"),        handlePlay,        &app);
    mqtt.registerHandler(b + "settings",    std::regex(b + "settings"),    handleSettings,    &app);
    mqtt.registerHandler(b + "restart",     std::regex(b + "restart"),     handleRestart,     &app);
    mqtt.registerHandler(b + "reprovision", std::regex(b + "reprovision"), handleReprovision, &app);
    mqtt.start();

    // Web server: base /healthz, /reset, /set_hostname plus OTA (/firmware),
    // /config, /config/reset and /say. Unprovisioned, the portal holds port 80
    // and this waits for the hook above to hand it back.
    static WifiWebContext webctx(&wifi);
    static DoorbellWebServer web(&webctx, settings, player, bells);
    g_web = &web;
    WiFiManager::setPortalHook(onPortalState, nullptr);
    if (!WiFiManager::portalActive()) {
        const esp_err_t webErr = web.start();
        if (webErr != ESP_OK) ESP_LOGE(TAG, "web server: %s", esp_err_to_name(webErr));
    } else {
        ESP_LOGW(TAG, "setup portal \"%s\" is up: control server starts when it closes",
                 WiFiManager::portalSsid());
    }

    // OTA: verify a freshly-OTA'd image only once it's back online; roll back if
    // it can't connect (see otaVerifyTask). No-op on a normal/wired boot.
    xTaskCreate(otaVerifyTask, "ota_verify", 4096, nullptr, 4, nullptr);

    // Radar -> presence/tracking over MQTT.
    static MqttRadarPublisher publisher(mqtt, settings);
    static LocalEP lep(&publisher, &settings);
    static Ld2450 radar(&lep, &settings);
    app.radar = &radar;

    xTaskCreate(radarTask, "radar", 4096, &radar, 4, nullptr);
    xTaskCreate(telemetryTask, "telemetry", 4096, &app, 4, nullptr);

    ESP_LOGI(TAG, "doorbell3 started");
}
