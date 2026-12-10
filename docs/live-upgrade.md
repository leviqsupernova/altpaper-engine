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

`backup` prints the archive path, `~/.local/share/anispaper/backups/<time>.XXXX/backup.tar`.
`install` refuses, and changes nothing, when anything in the backup changed
or appeared since (the running daemon may rewrite `wallpapers.json`): run
`backup` again. If the install itself fails part way (a full disk, a killed
cmake), it restores the backup before it exits with an error, so the chain
stops with the old version in place.

Nothing else needs a step: the unit stays at
`~/.local/share/systemd/user/anispaper.service`, where the enabled link in
`~/.config/systemd/user/graphical-session.target.wants/` points, and every
installed file gets a new mtime, so plasmashell's QML cache
(`~/.cache/plasmashell/qmlcache`) recompiles after the restart.

### The KWin script

It reports fullscreen and maximized windows so wallpapers can pause, and runs
only when enabled. Check with:

```sh
qdbus6 org.kde.KWin /Scripting org.kde.kwin.Scripting.isScriptLoaded anispaper-fullscreen
```

If it prints `false`, enable it (no KWin restart):

```sh
kwriteconfig6 --file kwinrc --group Plugins --key anispaper-fullscreenEnabled true && qdbus6 org.kde.KWin /KWin reconfigure
```

If it prints `true`, KWin still runs the old `main.js` until it is reloaded:

```sh
qdbus6 org.kde.KWin /Scripting org.kde.kwin.Scripting.unloadScript anispaper-fullscreen && qdbus6 org.kde.KWin /KWin reconfigure
```

## Rollback

`backup` leaves a copy of the script next to the archive, so this works without
the checkout. Set `a` to the path `backup` printed (the newest is
`ls -d ~/.local/share/anispaper/backups/*/ | tail -1`). Stop the daemon first:
on exit it writes any pending state, as version 3, over the restored file.

```sh
a=~/.local/share/anispaper/backups/<time>.XXXX/backup.tar
systemctl --user stop anispaper.service; "${a%/*}/live-upgrade.sh" rollback "$a" && systemctl --user daemon-reload && systemctl --user start anispaper.service && systemctl --user restart plasma-plasmashell.service
```

The config goes back too: the upgraded daemon rewrites `wallpapers.json` as
version 3, which the older daemon ignores. The version 3 copy is kept in
`<time>.XXXX/config-replaced.*/`. A backup whose files do not match the
checksums taken at backup time is refused before anything is touched. If the
KWin script was loaded, reload it as above.

`tools/live-upgrade-test.sh build-live` runs backup, install and rollback in a
temporary HOME copied from the real install, then tries to break them.
