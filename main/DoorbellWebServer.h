#pragma once

#include "esp_err.h"
#include "esp_http_server.h"

#include "JsonWrapper.h"
#include "WifiWebServer.h"

class Settings;
class AudioPlayer;
class BellStore;

// doorbell3 HTTP control surface, layered on the shared WebServer base
// (/reset, /set_hostname, /healthz). Adds:
//   POST /firmware       raw .bin body -> inactive OTA slot -> reboot
//   GET  /firmware       running image version / partition
//   GET  /config         current settings as JSON
//   POST /config         apply + persist a subset of settings
//   POST /config/reset   restore settings to defaults (optional wifi wipe)
//   POST /say            speak text via the configured FastKoko TTS server
//   GET  /bells          list the stored chimes
//   POST /bell?name=...  store a raw MP3 body (up to 68 KiB) in flash
//   GET  /bell?name=...  download a stored chime
//   DELETE /bell?name=... delete a stored chime
// Handlers recover this instance from req->user_ctx.
class DoorbellWebServer : public WifiWebServer {
public:
    DoorbellWebServer(WifiWebContext* ctx, Settings& settings, AudioPlayer& player, BellStore& bells);

    esp_err_t start() override;

protected:
    void populate_healthz_fields(WebContext* ctx, JsonWrapper& json) override;

private:
    static esp_err_t firmware_post_handler(httpd_req_t* req);
    static esp_err_t firmware_get_handler(httpd_req_t* req);
    static esp_err_t config_get_handler(httpd_req_t* req);
    static esp_err_t config_post_handler(httpd_req_t* req);
    static esp_err_t config_reset_post_handler(httpd_req_t* req);
    static esp_err_t say_post_handler(httpd_req_t* req);
    static esp_err_t bells_get_handler(httpd_req_t* req);
    static esp_err_t bell_post_handler(httpd_req_t* req);
    static esp_err_t bell_get_handler(httpd_req_t* req);
    static esp_err_t bell_delete_handler(httpd_req_t* req);

    Settings&    settings_;
    AudioPlayer& player_;
    BellStore&   bells_;
};
