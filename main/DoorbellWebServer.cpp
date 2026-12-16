#include "DoorbellWebServer.h"

#include <algorithm>
#include <array>
#include <cinttypes>
#include <string>
#include <vector>

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "AudioPlayer.h"
#include "BellStore.h"
#include "Settings.h"
#include "TtsRequest.h"
#include "WifiManager.h"

namespace {

constexpr const char* TAG = "doorbellweb";

// /config bodies are tiny — bound the input so a hostile Content-Length can't
// trigger a multi-GB std::string allocation. /firmware has its own bound (the
// OTA partition size).
constexpr size_t kMaxJsonBodyBytes = 4 * 1024;

std::string read_request_body(httpd_req_t* req) {
    std::string body;
    body.reserve(req->content_len);
    char buf[256];
    int remaining = req->content_len;
    while (remaining > 0) {
        int got = httpd_req_recv(req, buf, std::min<int>(remaining, static_cast<int>(sizeof(buf))));
        if (got <= 0) break;
        body.append(buf, got);
        remaining -= got;
    }
    return body;
}

esp_err_t send_json(httpd_req_t* req, const JsonWrapper& json) {
    httpd_resp_set_type(req, "application/json");
    std::string out = json.ToString();
    return httpd_resp_sendstr(req, out.c_str());
}

bool queryValue(httpd_req_t* req, const char* key, std::string& out) {
    char query[128];
    char value[64];
    if (httpd_req_get_url_query_str(req, query, sizeof query) != ESP_OK) return false;
    if (httpd_query_key_value(query, key, value, sizeof value) != ESP_OK) return false;
    out = value;
    return true;
}

const char* methodName(httpd_method_t method) {
    switch (method) {
        case HTTP_POST:   return "POST";
        case HTTP_DELETE: return "DELETE";
        default:          return "GET";
    }
}

}  // namespace

DoorbellWebServer::DoorbellWebServer(WifiWebContext* ctx, Settings& settings,
                                     AudioPlayer& player, BellStore& bells)
    : WifiWebServer(ctx), settings_(settings), player_(player), bells_(bells) {}

esp_err_t DoorbellWebServer::start() {
    esp_err_t r = WebServer::start();
    if (r != ESP_OK) return r;

    struct Route {
        const char*    uri;
        httpd_method_t method;
        esp_err_t (*handler)(httpd_req_t*);
    };
    const std::array<Route, 10> routes = {{
        {"/firmware",     HTTP_POST, firmware_post_handler},
        {"/firmware",     HTTP_GET,  firmware_get_handler},
        {"/config",       HTTP_GET,  config_get_handler},
        {"/config",       HTTP_POST, config_post_handler},
        {"/config/reset", HTTP_POST, config_reset_post_handler},
        {"/say",          HTTP_POST, say_post_handler},
        {"/bells",        HTTP_GET,  bells_get_handler},
        {"/bell",         HTTP_POST, bell_post_handler},
        {"/bell",         HTTP_GET,  bell_get_handler},
        {"/bell",         HTTP_DELETE, bell_delete_handler},
    }};

    for (const Route& route : routes) {
        httpd_uri_t uri = {
            .uri      = route.uri,
            .method   = route.method,
            .handler  = route.handler,
            .user_ctx = this,
        };
        esp_err_t err = httpd_register_uri_handler(server, &uri);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register %s %s: %s",
                methodName(route.method), route.uri, esp_err_to_name(err));
            return err;
        }
    }
    return ESP_OK;
}

esp_err_t DoorbellWebServer::bells_get_handler(httpd_req_t* req) {
    DoorbellWebServer* self = static_cast<DoorbellWebServer*>(req->user_ctx);
    const auto items = self->bells_.list();
    std::string out = "{\"slots\":" + std::to_string(BellStore::kSlots) +
                      ",\"slot_bytes\":" + std::to_string(BellStore::kMaxAudio) +
                      ",\"bells\":[";
    for (size_t i = 0; i < items.size(); ++i) {
        if (i) out += ",";
        out += "{\"name\":\"" + std::string(items[i].name) +
               "\",\"size\":" + std::to_string(items[i].size) +
               ",\"crc\":" + std::to_string(items[i].crc) + "}";
    }
    out += "]}";
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out.c_str());
}

// POST /bell?name=ding — raw MP3 body. Stores it in the `bells` partition and
// returns the slot metadata; replacing an existing name reuses its slot.
esp_err_t DoorbellWebServer::bell_post_handler(httpd_req_t* req) {
    DoorbellWebServer* self = static_cast<DoorbellWebServer*>(req->user_ctx);
    std::string name;
    if (!queryValue(req, "name", name)) return sendJsonError(req, 400, "name required");
    if (req->content_len <= 0) return sendJsonError(req, 400, "empty body");
    if (static_cast<uint32_t>(req->content_len) > BellStore::kMaxAudio) {
        return sendJsonError(req, 413, "bell larger than 68 KiB");
    }

    auto readBody = [req](uint8_t* buf, uint32_t max) -> int {
        for (;;) {
            const int n = httpd_req_recv(req, reinterpret_cast<char*>(buf), max);
            if (n == HTTPD_SOCK_ERR_TIMEOUT) continue;
            return n;
        }
    };
    BellStore::Header info;
    std::string err;
    if (!self->bells_.store(name, static_cast<uint32_t>(req->content_len), readBody, info, err)) {
        const int code = (err == "bell storage full") ? 507 : 400;
        return sendJsonError(req, code, err);
    }
    JsonWrapper resp;
    resp.AddItem("status", std::string("stored"));
    resp.AddItem("name",   std::string(info.name));
    resp.AddItem("size",   static_cast<int>(info.size));
    resp.AddItem("crc",    static_cast<int>(info.crc));
    return send_json(req, resp);
}

// GET /bell?name=ding — streams the stored MP3 back for checking.
esp_err_t DoorbellWebServer::bell_get_handler(httpd_req_t* req) {
    DoorbellWebServer* self = static_cast<DoorbellWebServer*>(req->user_ctx);
    std::string name;
    if (!queryValue(req, "name", name)) return sendJsonError(req, 400, "name required");
    BellStore::Header info;
    if (!self->bells_.find(name, info)) return sendJsonError(req, 404, "no such bell");
    httpd_resp_set_type(req, "audio/mpeg");
    char buf[1024];
    uint32_t off = 0;
    while (off < info.size) {
        const int n = self->bells_.read(name.c_str(), off, reinterpret_cast<uint8_t*>(buf),
                                        sizeof buf);
        if (n <= 0) return ESP_FAIL;
        if (httpd_resp_send_chunk(req, buf, n) != ESP_OK) return ESP_FAIL;
        off += static_cast<uint32_t>(n);
    }
    return httpd_resp_send_chunk(req, nullptr, 0);
}

esp_err_t DoorbellWebServer::bell_delete_handler(httpd_req_t* req) {
    DoorbellWebServer* self = static_cast<DoorbellWebServer*>(req->user_ctx);
    std::string name;
    if (!queryValue(req, "name", name)) return sendJsonError(req, 400, "name required");
    std::string err;
    if (!self->bells_.remove(name, err)) {
        const int code = (err == "no such bell") ? 404 : 500;
        return sendJsonError(req, code, err);
    }
    JsonWrapper resp;
    resp.AddItem("status", std::string("removed"));
    resp.AddItem("name",   name);
    return send_json(req, resp);
}

void DoorbellWebServer::populate_healthz_fields(WebContext*, JsonWrapper& json) {
    const esp_app_desc_t*  desc    = esp_app_get_description();
    const esp_partition_t* running = esp_ota_get_running_partition();
    json.AddItem("version",   std::string(desc->version));
    json.AddItem("partition", std::string(running->label));
    json.AddItem("heap_free", static_cast<int>(esp_get_free_heap_size()));
    // Audio has no other way to say it stuttered: an underrun is one episode of
    // the decoder running out mid-clip, the milliseconds are how long it lasted.
    // The I2S ring covers ~160 ms, so episodes shorter than that were silent.
    json.AddItem("audio_underruns",  static_cast<int>(player_.underruns()));
    json.AddItem("audio_starved_ms", static_cast<int>(player_.starvedMs()));
    // Clips abandoned because the previous fetch had not finished, and I2S
    // writes that failed or timed out: both are audible faults on their own.
    json.AddItem("audio_dropped",      static_cast<int>(player_.droppedClips()));
    json.AddItem("audio_write_errors", static_cast<int>(player_.writeErrors()));
    json.AddItem("bells", static_cast<int>(bells_.list().size()));
}

// POST /firmware — raw .bin body. Streams into the inactive OTA slot, sets it as
// the next boot partition, then reboots.
// Deploy: curl --data-binary @build/doorbell3.bin http://<host>/firmware
esp_err_t DoorbellWebServer::firmware_post_handler(httpd_req_t* req) {
    if (req->content_len <= 0) return sendJsonError(req, 400, "Content-Length required");

    const esp_partition_t* target = esp_ota_get_next_update_partition(nullptr);
    if (target == nullptr) return sendJsonError(req, 500, "no OTA partition available");
    if (req->content_len > static_cast<int>(target->size)) {
        return sendJsonError(req, 413, "image larger than OTA partition");
    }
    ESP_LOGI(TAG, "OTA: writing %d bytes to %s @ 0x%" PRIx32,
        req->content_len, target->label, target->address);

    esp_ota_handle_t handle = 0;
    esp_err_t err = esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &handle);
    if (err != ESP_OK) return sendJsonError(req, 500, esp_err_to_name(err));

    char buf[1024];
    int remaining = req->content_len;
    int written = 0;
    while (remaining > 0) {
        int got = httpd_req_recv(req, buf, std::min<int>(remaining, static_cast<int>(sizeof(buf))));
        if (got == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (got <= 0) {
            esp_ota_abort(handle);
            return sendJsonError(req, 400, "request body truncated");
        }
        err = esp_ota_write(handle, buf, got);
        if (err != ESP_OK) {
            esp_ota_abort(handle);
            return sendJsonError(req, 500, esp_err_to_name(err));
        }
        written   += got;
        remaining -= got;
    }

    err = esp_ota_end(handle);
    if (err != ESP_OK) return sendJsonError(req, 400, esp_err_to_name(err));
    err = esp_ota_set_boot_partition(target);
    if (err != ESP_OK) return sendJsonError(req, 500, esp_err_to_name(err));

    ESP_LOGW(TAG, "OTA: %d bytes written to %s; rebooting", written, target->label);
    JsonWrapper resp;
    resp.AddItem("status",    std::string("ok"));
    resp.AddItem("written",   written);
    resp.AddItem("partition", std::string(target->label));
    send_json(req, resp);

    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;
}

esp_err_t DoorbellWebServer::firmware_get_handler(httpd_req_t* req) {
    const esp_app_desc_t*  desc    = esp_app_get_description();
    const esp_partition_t* running = esp_ota_get_running_partition();
    JsonWrapper resp;
    resp.AddItem("version",   std::string(desc->version));
    resp.AddItem("idf_ver",   std::string(desc->idf_ver));
    resp.AddItem("date",      std::string(desc->date));
    resp.AddItem("time",      std::string(desc->time));
    resp.AddItem("partition", std::string(running->label));
    return send_json(req, resp);
}

esp_err_t DoorbellWebServer::config_get_handler(httpd_req_t* req) {
    DoorbellWebServer* self = static_cast<DoorbellWebServer*>(req->user_ctx);
    JsonWrapper resp = self->settings_.toJson();
    return send_json(req, resp);
}

// POST /config — apply any subset of the settings keys, persist, return the new
// full settings. Volume changes take effect immediately; sensor_name/mqtt/tz
// changes take effect on the next reboot (they re-derive topics + hostname).
esp_err_t DoorbellWebServer::config_post_handler(httpd_req_t* req) {
    DoorbellWebServer* self = static_cast<DoorbellWebServer*>(req->user_ctx);
    if (req->content_len > kMaxJsonBodyBytes) return sendJsonError(req, 413, "request body too large");
    std::string body = read_request_body(req);
    if (body.empty()) return sendJsonError(req, 400, "empty body");
    JsonWrapper json = JsonWrapper::Parse(body);
    if (json.Empty()) return sendJsonError(req, 400, "invalid JSON");

    auto changes = self->settings_.loadFromJson(json);
    self->settings_.save();
    for (auto c : changes) {
        if (c == Settings::Change::VolumeChanged) {
            self->player_.setDefaultVolume(self->settings_.volume);
        }
    }
    self->settings_.log();

    JsonWrapper resp = self->settings_.toJson();
    return send_json(req, resp);
}

// POST /config/reset — restore every setting to its default and persist.
// Optional body {"wifi": true} also clears Wi-Fi credentials, which reboots the
// device into its setup access point.
esp_err_t DoorbellWebServer::config_reset_post_handler(httpd_req_t* req) {
    DoorbellWebServer* self = static_cast<DoorbellWebServer*>(req->user_ctx);

    bool wipe_wifi = false;
    if (req->content_len > 0) {
        if (req->content_len > kMaxJsonBodyBytes) return sendJsonError(req, 413, "request body too large");
        std::string body = read_request_body(req);
        if (!body.empty()) {
            JsonWrapper json = JsonWrapper::Parse(body);
            if (json.Empty()) return sendJsonError(req, 400, "invalid JSON");
            json.GetField("wifi", wipe_wifi);
        }
    }

    self->settings_.resetToDefaults();
    self->settings_.save();
    self->player_.setDefaultVolume(self->settings_.volume);
    self->settings_.log();
    ESP_LOGW(TAG, "config reset to defaults (wipe_wifi=%d)", wipe_wifi);

    JsonWrapper resp;
    resp.AddItem("status",       std::string(wipe_wifi ? "reset+wifi_clear+reboot" : "reset"));
    resp.AddItem("wifi_cleared", wipe_wifi);
    esp_err_t r = send_json(req, resp);

    if (wipe_wifi) {
        // WiFiManager::clear() blanks the saved STA credentials (and the
        // driver's own copy) and restarts; the device comes back up on the
        // "<name>-setup" access point.
        if (self->webContext && static_cast<WifiWebContext*>(self->webContext)->wifiManager) {
            ESP_LOGW(TAG, "clearing wifi credentials and rebooting");
            vTaskDelay(pdMS_TO_TICKS(500));
            static_cast<WifiWebContext*>(self->webContext)->wifiManager->clear();
        }
    }
    return r;
}

// POST /say — {"text": "...", "voice"?: "...", "volume"?: 0..100}. Queues TTS
// via the configured FastKoko server; bring-up/testing without MQTT:
//   curl -d '{"text":"hello"}' http://<host>/say
esp_err_t DoorbellWebServer::say_post_handler(httpd_req_t* req) {
    DoorbellWebServer* self = static_cast<DoorbellWebServer*>(req->user_ctx);
    if (req->content_len > kMaxJsonBodyBytes) return sendJsonError(req, 413, "request body too large");
    std::string body = read_request_body(req);
    if (body.empty()) return sendJsonError(req, 400, "empty body");
    JsonWrapper json = JsonWrapper::Parse(body);
    if (json.Empty()) return sendJsonError(req, 400, "invalid JSON");

    std::string text;
    if (!json.GetField("text", text) || text.empty()) {
        return sendJsonError(req, 400, "text required");
    }
    if (self->settings_.ttsUrl.empty()) {
        return sendJsonError(req, 409, "tts_url not configured");
    }
    std::string voice = self->settings_.ttsVoice;
    json.GetField("voice", voice);
    int volume = -1;
    json.GetField("volume", volume);

    if (!self->player_.enqueue(self->settings_.ttsUrl, tts::requestBody(text, voice), volume)) {
        return sendJsonError(req, 503, "audio queue full or request too long");
    }
    JsonWrapper resp;
    resp.AddItem("status", std::string("queued"));
    return send_json(req, resp);
}
