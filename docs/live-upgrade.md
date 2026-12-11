# Upgrading a live install, with a way back

The build must be configured for the prefix it goes into, because the systemd
unit has the path baked in:

```sh
cmake -S . -B build-live -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$HOME/.local" -DBUILD_TESTING=OFF
cmake --build build-live -j"$(nproc)"

ARCHIVE="$(tools/live-upgrade.sh backup build-live)" && echo "$ARCHIVE" &&
tools/live-upgrade.sh install "$ARCHIVE" build-live &&
systemctl --user daemon-reload &&
systemctl --user restart altpaper.service &&
systemctl --user restart plasma-plasmashell.service
```

## Switching from AnisPaper (once)

The rename gave every installed file, the unit, the Plasma plugin id and the
KWin script a new name, so the first Altpaper Engine install lands next to
AnisPaper instead of over it. After the install block above (skip its two
restarts), run:

```sh
tools/migrate-from-anispaper.sh migrate
```

It stops and disables `anispaper.service`, copies `~/.config/anispaper` and
`~/.local/share/anispaper` (not `backups/`) to the new names, swaps the KWin
script, starts `altpaper.service`, points the desktop at `org.altpaper.frame`
(keeping `Output`), moves the lock screen to the new plugin if it used the old
one, and restarts plasmashell. If the old login setup was on, it prints one
more step for Konsole (it needs sudo): `anispaper-login-setup disable &&
altpaper-login-setup enable --autologin`. That moves the login screen still to
`/var/lib/altpaper` and the autologin file to its new name; `cleanup` refuses
until it is done. `rollback` undoes those steps; the
old files were never touched. Once it plays, `cleanup <old build>/install_manifest.txt`
deletes the old program files and keeps the old settings.

`backup` prints the archive path, `~/.local/share/altpaper/backups/<time>.XXXX/backup.tar`.
`install` refuses, and changes nothing, when anything in the backup changed
or appeared since (the running daemon may rewrite `wallpapers.json`): run
`backup` again. If the install itself fails part way (a full disk, a killed
cmake), it restores the backup before it exits with an error, so the chain
stops with the old version in place.

## After the install

What a Plasma 6 Wayland desktop still needs once the files are in place. The
script does none of this.

### 1. The restarts in the block above

plasmashell must restart: it still has the old `libaltpaperframeprovider.so`
loaded. The daemon is restarted first, as the script prints it; a view that
starts earlier still picks up the layout file
(`$XDG_RUNTIME_DIR/altpaper-layout.json`) when it appears. KWin is not
restarted. `altpaper.service` needs no `enable`: the unit stays at
`~/.local/share/systemd/user/altpaper.service`, where the enabled link in
`~/.config/systemd/user/graphical-session.target.wants/` points. Close a running
`altpaper-ui` and open it again.

### 2. The KWin script

`altpaper-fullscreen` reports fullscreen and maximized windows so wallpapers can
pause, and the cursor so wallpapers can follow the mouse. `cmake --install` copies it to `~/.local/share/kwin/scripts/` but does not
enable it, and neither does the daemon. Check, after the daemon is up:

```sh
qdbus6 org.kde.KWin /Scripting org.kde.kwin.Scripting.isScriptLoaded altpaper-fullscreen
```

On this desktop, with the old version installed, it prints `false` and nothing in
`kwinrc` enables it. If it prints `false`, enable it:

```sh
kwriteconfig6 --file kwinrc --group Plugins --key altpaper-fullscreenEnabled true && qdbus6 org.kde.KWin /KWin reconfigure
```

If it prints `true`, KWin still runs the old `main.js` until it is reloaded:

```sh
qdbus6 org.kde.KWin /Scripting org.kde.kwin.Scripting.unloadScript altpaper-fullscreen && qdbus6 org.kde.KWin /KWin reconfigure
```

Neither `rollback` nor a failed install touches `kwinrc`. After a rollback, if the
script was enabled before the upgrade, reload it with the last command. If you
enabled it for this upgrade, disable it again:

```sh
kwriteconfig6 --file kwinrc --group Plugins --key altpaper-fullscreenEnabled --delete && qdbus6 org.kde.KWin /KWin reconfigure
```

### 3. The desktop keeps pointing at the plugin

The plugin id is still `org.altpaper.frame` and its config keys are the same
(`Output`, `ScaleMode`). The desktop uses it now (containment 57, `Output=DP-1`,
no `ScaleMode` stored), so nothing has to be reselected. The new QML reads only
`Output`; picture placement now comes from the daemon.

### 4. QML cache

No clearing needed. Qt recompiles a QML file whose modification time differs from
the one in the cache (`~/.cache/plasmashell/qmlcache`). The install gives each
file its source's modification time (whole seconds), which differs for every changed file, and
plasmashell is restarted.

### 5. Check that the wallpaper plays

Give it up to a minute (the daemon retries the restore while Plasma comes up):

```sh
python3 - <<'PY'
import json, os, socket
s = socket.socket(socket.AF_UNIX)
s.settimeout(10)
s.connect(os.environ["XDG_RUNTIME_DIR"] + "/altpaper.sock")
s.sendall(b'{"jsonrpc":"2.0","id":1,"method":"status.get"}\n')
for r in json.loads(s.makefile().readline())["result"]["renderers"]:
    print({k: r.get(k) for k in ("output", "wallpaperId", "state", "hasFrame", "paused", "pauseReason", "safeMode", "crashes")})
PY
```

Expected, one line:

```
{'output': 'DP-1', 'wallpaperId': 'steam:1275921440', 'state': 'running', 'hasFrame': True, 'paused': False, 'pauseReason': None, 'safeMode': False, 'crashes': 0}
```

`paused: True` is correct if something pauses it at that moment (a covering
window, a game, a locked session); `pauseReason` says which. No line at all
means the restore has not happened: read
`journalctl --user -u altpaper.service -b`. Then look at the desktop: the
status says the daemon produces frames, not that plasmashell draws them.

## What changes on first start

- `~/.config/altpaper/wallpapers.json` goes from version 2 to 3 (adds `mode`
  and `placement`) as soon as the saved wallpaper is restored. The assignment
  and screen identity are kept.
- There is no `settings.json` on this desktop, so every setting takes its
  default, including `pauseOnFullscreen: true` and `pauseOnMaximized: false`.
  Both pause rules need the KWin script above. The file is written only when a
  setting is changed.

## Rollback

`backup` leaves a copy of the script next to the archive, so this works without
the checkout. Set `a` to the path `backup` printed (the newest is
`ls -d ~/.local/share/altpaper/backups/*/ | tail -1`). Stop the daemon first:
on exit it writes any pending state, as version 3, over the restored file.

```sh
a=~/.local/share/altpaper/backups/<time>.XXXX/backup.tar
systemctl --user stop altpaper.service; "${a%/*}/live-upgrade.sh" rollback "$a" && systemctl --user daemon-reload && systemctl --user start altpaper.service && systemctl --user restart plasma-plasmashell.service
```

The config goes back too: the upgraded daemon rewrites `wallpapers.json` as
version 3, which the older daemon ignores. The version 3 copy is kept in
`<time>.XXXX/config-replaced.*/`. A backup whose files do not match the
checksums taken at backup time is refused before anything is touched. For the
KWin script see above.

`tools/live-upgrade-test.sh build-live` runs backup, install and rollback in a
temporary HOME copied from the real install, then tries to break them.
