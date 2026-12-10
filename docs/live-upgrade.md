# Upgrading a live install, with a way back

The build must be configured for the prefix it goes into, because the systemd
unit has the path baked in:

```sh
cmake -S . -B build-live -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$HOME/.local" -DBUILD_TESTING=OFF
cmake --build build-live -j"$(nproc)"

ARCHIVE="$(tools/live-upgrade.sh backup build-live)" && echo "$ARCHIVE" &&
tools/live-upgrade.sh install "$ARCHIVE" build-live &&
systemctl --user daemon-reload &&
systemctl --user restart anispaper.service plasma-plasmashell.service
```

## Rollback

`backup` leaves a copy of the script next to the archive, so this works without
the checkout. Replace `<timestamp>` with the directory `backup` printed:

```sh
systemctl --user stop anispaper.service; d=~/.local/share/anispaper/backups/<timestamp>; "$d/live-upgrade.sh" rollback "$d/backup.tar" && systemctl --user daemon-reload && systemctl --user start anispaper.service && systemctl --user restart plasma-plasmashell.service
```

The config goes back too: the upgraded daemon rewrites `wallpapers.json` as
version 3, which the older daemon ignores. The version 3 copy is kept in
`<timestamp>/config-replaced.*/`.

`tools/live-upgrade-test.sh build-live` runs backup, install and rollback in a
temporary HOME copied from the real install.
