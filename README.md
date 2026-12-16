# doorbell3

ESP-IDF (v6, C++) firmware for an ESP32-C3 doorbell box. It:

- Plays MP3 chimes streamed from an HTTP URL on MQTT command — **queued**, so a
  doorbell press is never dropped while an hourly/camera chime is still playing
  (the core fix over the old Arduino `doorbell2`, which played one tone at a time).
- Reports room presence/tracking from a HiLink **LD2450** 24GHz mmWave radar over MQTT.
- Persists settings in NVS, keeps NTP time, and exposes an HTTP control surface
  (health, settings, and **OTA firmware update** with rollback).

This replaces the PlatformIO/Arduino `doorbell2` app. Audio runs in its own FreeRTOS
task fed by a bounded queue, fully decoupled from MQTT and radar.

## Hardware (Seeed XIAO ESP32-C3)

| Function | Signal | XIAO pin | GPIO |
|---|---|---|---|
| I2S amp (MAX98357A) | DOUT (data) | D2 | 4 |
| | BCLK | D1 | 3 |
| | LRCLK/WS | D0 | 2 |
| LD2450 radar | ESP RX (radar TX) | D7 | 20 |
| | ESP TX (radar RX) | D6 | 21 |

Radar UART is `UART_NUM_1` @ 256000 8N1. Pins are defaults in
`AudioPlayerConfig` (mianesp `audioplayer`) and the `Ld2450` constructor
([components/radar/include/Ld2450.h](components/radar/include/Ld2450.h)).

## Build / flash

There is no ESP-IDF on the Mac. Every build runs on the `esp-builder` container
(`ssh esp@esp-builder`; see [AGENTS.md](AGENTS.md)): copy the tree over and build
there.

```sh
export IDF_PATH=/home/esp/esp-idf      # release/6.1, v6.1.1
. $IDF_PATH/export.sh >/dev/null 2>&1
cd /home/esp/walocal/doorbell3
idf.py set-target esp32c3
idf.py build
```

First build fetches managed components: the shared
[mianesp](https://github.com/mianos/mianesp) components (see
`main/idf_component.yml`) plus `chmorgan/esp-libhelix-mp3` (Helix fixed-point
MP3 decoder), `espressif/mqtt`, `espressif/cjson`,
`espressif/network_provisioning`.

Those dependencies float on mianesp's `main`, so `dependencies.lock` decides
which commit actually gets compiled. It is ignored by git: a stale copy silently
builds an old component set (and one of those, `wifimanager` before eeef593,
does not even compile on Linux), so delete it and let the next build resolve.

`build.sh` is a convenience wrapper that sources IDF and builds.

The flash layout is **dual-OTA plus chime storage**
([partitions.csv](partitions.csv)): `nvs` keeps its standard offset/size so
Wi-Fi creds and settings survive, `otadata` sits at `0xf000`, two 1.75 MB app
slots (`ota_0`/`ota_1`) hold the running and next image, and the remaining
384 KiB is the `bells` data partition. That partition holds five 72 KiB slots,
each with a 4 KiB header and up to 68 KiB of MP3 (about 8.5 s at 64 kbps or
4.3 s at 128 kbps). Upgrading a device from the old 1.875 MB-slot layout needs
one wired flash of the partition table and app; after that firmware updates go
over the air and leave the `bells` partition untouched. If you change
`sdkconfig.defaults`, delete the generated `sdkconfig` (or `idf.py fullclean`)
so the new defaults are re-applied.

## OTA updates

Over-the-air update is HTTP-push: stream a raw `.bin` to the device and it writes
the inactive slot, flips the boot partition, and reboots.

```sh
idf.py build
curl --data-binary @build/doorbell3.bin http://<host-or-ip>/firmware
```

The new image boots in `PENDING_VERIFY`. A small `ota_verify` task waits (up to
120 s) for the device to get an IP, then calls
`esp_ota_mark_app_valid_cancel_rollback()`. If it never gets online it calls
`esp_ota_mark_app_invalid_rollback_and_reboot()` and the bootloader **rolls back**
to the previous slot (`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`). A panic or
watchdog reset before verification rolls back the same way. The check only runs
for a genuinely OTA'd image — a wired first-flash boots `UNDEFINED` and is left
alone, so a bench device with no Wi-Fi won't reboot-loop.

## HTTP interface (port 80)

| Method/Path | Body | Effect |
|---|---|---|
| `GET /healthz` | — | uptime, time, running `version`, `partition`, `heap_free`, `audio_underruns`, `audio_starved_ms`, `audio_dropped`, `audio_write_errors`, `bells` |
| `GET /bells` | — | list stored chimes: slot count, slot bytes, name, size and CRC |
| `POST /bell?name=<name>` | raw MP3, 1–68 KiB | store or replace a chime in flash |
| `GET /bell?name=<name>` | — | download a stored chime |
| `DELETE /bell?name=<name>` | — | delete a stored chime |
| `POST /firmware` | raw `.bin` | OTA: write inactive slot, set boot, reboot |
| `GET /firmware` | — | running `version`, `idf_ver`, build `date`/`time`, `partition` |
| `GET /config` | — | current settings as JSON |
| `POST /config` | any subset of settings keys | update + persist settings |
| `POST /config/reset` | `{"wifi":true}` (optional) | restore default settings; `wifi:true` also clears creds + reboots |
| `POST /reset` | — | clear Wi-Fi creds + reboot (provided by the base server) |
| `POST /set_hostname` | `{"host_name":"..."}` | set the Wi-Fi hostname |

`audio_underruns` counts episodes where the MP3 decoder ran out of buffered
audio mid-clip and `audio_starved_ms` is how long they lasted in total. The I2S
ring holds ~160 ms, so a small count with almost no milliseconds is inaudible;
both climbing is a real stutter. `audio_dropped` counts chimes dropped because
the previous clip's fetch was still stuck (a dead resolver, a server that never
answered) and `audio_write_errors` counts I2S writes that failed or timed out —
either one moving means a chime was lost, not merely late.

Chimes are managed over HTTP, so they can be changed without flashing the
firmware:

```sh
curl -X POST --data-binary @ding.mp3 'http://doorbell2/bell?name=ding'
curl http://doorbell2/bells
curl -X DELETE 'http://doorbell2/bell?name=ding'
```

Play a stored one with `{"bell":"ding"}` to `cmnd/doorbell2/play`, or a URL as
before. Names are 1–23 characters of letters, digits, `.`, `_` or `-`.

`volume` changes via `POST /config` apply immediately; `sensor_name`, `mqtt_*`
and `tz` take effect on the next reboot (they re-derive topics + hostname).

## Wi-Fi provisioning

The `wifimanager` component brings up an **open setup access point** named after
the device — `<sensor_name>-setup`, so `doorbell2-setup` on the one in the hall —
with a small page on it. A DNS responder answers every name with the access
point's own address, so a phone decides the network needs a sign-in and opens the
page by itself; pick the network from the scan or type its name, enter the
password, and the device drops the access point, joins, and starts its control
server.

The portal owns port 80 while it is up, so the control server (and OTA) is
unavailable until the station has an address — the portal *is* the interface
then. It is also what comes back when the stored network refuses about twenty
joins in a row (roughly a minute of a router that is off or has a new password),
so recovering a device does not need a cable.

Clearing the credentials puts it back on the access point:
`POST /reset`, `POST /config/reset` with `{"wifi":true}`, or
`cmnd/<name>/reprovision`.

ESP-Touch is off in this build: one radio, so the portal is the only mechanism.

## MQTT interface

Anonymous, plain `mqtt://<server>:<port>` (default `mqtt2.mianos.com:1883`), with
a Last-Will published to the status topic. Topic base uses `sensor_name`
(default `doorbell3`).

Commands in — `cmnd/<name>/<cmd>` (payload must be non-empty JSON):

| Command | Payload | Effect |
|---|---|---|
| `play` | `{"url":"http://.../x.mp3","volume":80}` or `{"bell":"ding","volume":80}` | Queue a chime from HTTP or from the `bells` partition (volume 0–100 optional) |

`play` also accepts a mixed queue: `{"queue":[{"bell":"clock"},{"url":"http://.../x.mp3"},{"text":"It's three o'clock"}]}`.
Each item can override `volume`; `text` items use the configured TTS server. Top-level `bell` and `url`
fields may also be combined, in that order, for a two-item local+network queue.
| `say` | `{"text":"hello","voice":"af_heart","volume":80}` | Speak via the FastKoko TTS server (`tts_url`); voice/volume optional. Also `POST /say` |
| `settings` | any subset of the settings keys below | Update + persist settings |
| `restart` | `{"x":1}` | `esp_restart()` |
| `reprovision` | `{"x":1}` | Clear Wi-Fi creds + reboot |

Telemetry out — `tele/<name>/...`:

- `init` — `{version, time, hostname, ip}` on connect
- `presence` — `{entry, time, ...target}` on detect/clear + every `presence` ms
- `tracking` — `{time, ...target}` every `tracking` ms (0 = off)
- `status` — `{time, uptime, heap_free, heap_min_free}` every 60 s (also the LWT topic)

## Settings (stored as JSON in NVS, defaults in [Settings.h](components/appsettings/include/Settings.h))

`mqtt_server`, `mqtt_port`, `sensor_name`, `tracking`, `presence`,
`detection_timeout`, `tz`, `volume`, `tts_url`, `tts_voice`. Missing/garbage
config falls back to defaults.

## Tests

Host-side unit tests for the LD2450 frame decoder (no hardware/IDF needed):

```sh
bash test/host/run.sh
```

## Components

Shared components (`wifimanager`, `webserver`, `jsonwrapper`,
`nvsstoragemanager`, `mqttwrapper`, `audioplayer`) are pulled from
[mianesp](https://github.com/mianos/mianesp) by the component manager.
App-local: `appsettings`, `radar`.
