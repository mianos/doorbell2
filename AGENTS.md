# Notes for whoever works on this next

## Builds: no ESP-IDF on this Mac

Rob does not want an ESP-IDF tree on the Mac. Every build runs on the
`esp-builder` container over ssh as `esp` (`~/.ssh/config` has the host entry).

```sh
cd ~/walocal/doorbell3 \
  && tar czf - --no-xattrs --exclude=./build --exclude=./managed_components \
       --exclude=./sdkconfig --exclude='._*' . \
  | ssh esp@esp-builder 'mkdir -p /home/esp/walocal/doorbell3 \
      && tar xzf - -C /home/esp/walocal/doorbell3'

ssh esp@esp-builder
  export IDF_PATH=/home/esp/esp-idf-6.0        # release/6.0, v6.0.3
  . $IDF_PATH/export.sh >/dev/null 2>&1
  cd /home/esp/walocal/doorbell3 && idf.py build
```

There is no rsync on the Mac; tar over ssh is the copy. `/home/esp/esp-idf-6.0.1`
holds the `v6.0.1` tag the running firmware was built with; `/home/esp/esp-idf`
is 6.1 master and only for a deliberate test.

Building with the **old lock is the trap**: `dependencies.lock` is ignored by
git, so the Mac's copy decides which mianesp commit is compiled, and it was
months stale. Delete it (and `managed_components/`) whenever the shared
components matter — a component that includes a header by the wrong case builds
on APFS and fails on the container, which is the point of building there.

The second trap is the container's own component cache. If
`~/.cache/Espressif/ComponentManager/b_git_*` was populated when `main` pointed
somewhere else, the manager writes the **new** SHA into `dependencies.lock` and
unpacks the **old** component, so the build compiles a tree that does not exist
in the repo (that is how `wifimanager/src/WifiManager.cpp` came back four
months old, with the `wifimanager.h` include that has not been there since
eeef593). Delete the cache when a resolved component looks wrong:

```sh
rm -rf ~/.cache/Espressif/ComponentManager/b_git_*   # on esp-builder
```

## The device in the hall

`doorbell2` at 131.84.1.43 is this firmware (it keeps the old name in NVS:
topics `tele/doorbell2/*`, hostname `doorbell2`). It hosts the lounge radar and
the chime. OTA is the normal path:

```sh
curl --data-binary @build/doorbell3.bin http://131.84.1.43/firmware
curl -s http://131.84.1.43/firmware        # version + partition afterwards
```

Only one serial device is passed into the container (`/dev/ttyACM0`), and a
device plugged in after it started has no node.
