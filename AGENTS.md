# Notes for whoever works on this next

## Builds: no ESP-IDF on this Mac

Rob does not want an ESP-IDF tree on the Mac. Every build runs on the
`esp-builder` container over ssh as `esp` (`~/.ssh/config` has the host entry).

```sh
cd ~/walocal/doorbell3 \
  && tar czf - --no-xattrs --exclude=./build --exclude=./managed_components \
       --exclude=./sdkconfig --exclude=./dependencies.lock --exclude='._*' . \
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

`dependencies.lock` is the trap, not the component cache. It is gitignored but
sits in the working tree, so the tar copy above carries it to the container,
where it pins every mianesp component to whatever commit it recorded — November,
in the version of this file that bit us. The build then fails on a component
that only ever compiled on APFS (`wifimanager` including `wifimanager.h`, fixed
in eeef593), which looks like a container problem and is not one. Exclude it
from the copy, or delete it, and let the next build resolve:

```sh
rm -f dependencies.lock managed_components -r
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
