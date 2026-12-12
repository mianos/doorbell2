# Notes for whoever works on this next

## Builds: no ESP-IDF on this Mac

Rob deleted the ESP-IDF trees from the Mac on 2026-12-12 and does not want them
back. Every build runs on the `esp-builder` container, through the shared helper:

```sh
cd ~/walocal && ./esp.sh doorbell3          # copy + build
cd ~/walocal && ./esp.sh doorbell3 fullclean
```

`esp.sh` copies the tree (tar over ssh — there is no rsync on the Mac), deletes
the container's `dependencies.lock`, and builds with `/home/esp/esp-idf-6.0`
(release/6.0, `v6.0.3`). `IDF_TREE=/home/esp/esp-idf` is 6.1 master if a test
ever needs it.

`dependencies.lock` is the trap. It is gitignored but sits in the working tree,
so a hand-made copy carries it to the container, where it pins every mianesp
component to whatever commit it recorded — November, the time it bit us. The
build then fails on a component that only ever compiled on APFS (`wifimanager`
including `wifimanager.h`, fixed in eeef593), which looks like a container
problem and is not one. `esp.sh` removes it on every run; a hand copy should
exclude it.

## The device in the hall

`doorbell2` at 131.84.1.43 is this firmware (it keeps the old name in NVS:
topics `tele/doorbell2/*`, hostname `doorbell2`). It hosts the lounge radar and
the chime. OTA is the normal path:

```sh
cd /home/esp/walocal/doorbell3              # on esp-builder
curl --data-binary @build/doorbell3.bin http://131.84.1.43/firmware
curl -s http://131.84.1.43/firmware         # version + partition afterwards
curl -s http://131.84.1.43/healthz          # heap, audio counters
```

`/healthz` carries `audio_underruns`, `audio_starved_ms`, `audio_dropped` and
`audio_write_errors`; a clean device sits at zero on all four.

Only one serial device is passed into the container (`/dev/ttyACM0`), and a
device plugged in after it started has no node.
