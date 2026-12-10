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

## After the install

What a Plasma 6 Wayland desktop still needs once the files are in place. The
script does none of this.

### 1. Reload and restart, in this order

```sh
systemctl --user daemon-reload
systemctl --user restart anispaper.service
systemctl --user restart plasma-plasmashell.service
```

The daemon goes first so the new view finds the new layout file
(`$XDG_RUNTIME_DIR/anispaper-layout.json`). plasmashell must restart: it still
has the old `libanispaperframeprovider.so` loaded. KWin is not restarted.
`anispaper.service` needs no `enable`: it is enabled through
`~/.config/systemd/user/graphical-session.target.wants/`, which the install does
not change. Close a running `anis-paper-ui` and open it again.

### 2. Enable the KWin script

`cmake --install` copies `anispaper-fullscreen` to
`~/.local/share/kwin/scripts/` but does not enable it, and neither does the
daemon. Check with:

```sh
kreadconfig6 --file kwinrc --group Plugins --key anispaper-fullscreenEnabled
busctl --user call org.kde.KWin /Scripting org.kde.kwin.Scripting isScriptLoaded s anispaper-fullscreen
```

On this desktop, with the old version installed, the key is unset and the script
is not loaded (`b false`). Without it nothing pauses under fullscreen or
maximised windows. To enable it, after the daemon is up:

```sh
kwriteconfig6 --file kwinrc --group Plugins --key anispaper-fullscreenEnabled true
qdbus6 org.kde.KWin /KWin reconfigure
```

KWin rereads `kwinrc` on reconfigure and loads newly enabled scripts. A script
that is already loaded keeps its old code, so on a later upgrade unload it first:

```sh
busctl --user call org.kde.KWin /Scripting org.kde.kwin.Scripting unloadScript s anispaper-fullscreen
qdbus6 org.kde.KWin /KWin reconfigure
```

`rollback` does not touch `kwinrc`. If you enabled the script, disable it again:

```sh
kwriteconfig6 --file kwinrc --group Plugins --key anispaper-fullscreenEnabled --delete
qdbus6 org.kde.KWin /KWin reconfigure
```

### 3. The desktop keeps pointing at the plugin

The plugin id is still `org.anispaper.frame` and its config keys are the same
(`Output`, `ScaleMode`). The desktop uses it now (containment 57, `Output=DP-1`,
no `ScaleMode` stored), so nothing has to be reselected. The new QML reads only
`Output`; picture placement now comes from the daemon.

### 4. QML cache

No clearing needed. Qt recompiles a QML file whose modification time differs from
the one in the cache, the install keeps the source file's time (different for
every changed file here), and
plasmashell is restarted.

### 5. Check that the wallpaper plays

Give it up to a minute (the daemon retries the restore while Plasma comes up):

```sh
python3 - <<'PY'
import json, os, socket
s = socket.socket(socket.AF_UNIX)
s.settimeout(10)
s.connect(os.environ["XDG_RUNTIME_DIR"] + "/anispaper.sock")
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
`journalctl --user -u anispaper.service -b`. Then look at the desktop: the
status says the daemon produces frames, not that plasmashell draws them.

## What changes on first start

- `~/.config/anispaper/wallpapers.json` goes from version 2 to 3 (adds `mode`
  and `placement`) as soon as the saved wallpaper is restored. The assignment
  and screen identity are kept.
- There is no `settings.json` on this desktop, so every setting takes its
  default, including `pauseOnFullscreen: true` and `pauseOnMaximized: false`.
  Both pause rules need the KWin script above. The file is written only when a
  setting is changed.
