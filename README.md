<div align="center">

<img src="assets/banner-altpaper.svg" alt="Altpaper Engine banner" width="100%" />

# Altpaper Engine

**Live wallpapers for KDE Plasma 6** — the heavy renderer runs outside `plasmashell`,
so a broken wallpaper doesn't take the desktop down with it.

[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-blue.svg)](LICENSE)
[![Plasma 6](https://img.shields.io/badge/Plasma-6-1D99F3.svg)](#)
[![Wayland](https://img.shields.io/badge/Wayland-supported-222222.svg)](#)

A fork of [Altpaper Engine](https://github.com/NixaXI/AnisPaper) by NixaXI · [Known issues](docs/known-issues.md)

</div>

---

## Demo

<div align="center">

<img src="assets/altpaper-demo.gif"
     alt="Altpaper Engine running a live wallpaper on KDE Plasma 6"
     width="900" />

</div>

> Experimental. Built for testers who care about Plasma staying alive when a wallpaper misbehaves.

---

## What it does

Altpaper Engine splits the stack so the shell does not do the expensive work:

| Piece | Role |
| --- | --- |
| **altpaper-ui** | Qt Quick control room (no Electron) |
| **altpaperd** | Daemon / catalog / monitor mapping |
| Isolated renderers | Scene · video · web |
| **Altpaper Engine Frame** | Thin Plasma plugin — shows frames via shared memory |

Heavy rendering stays in separate processes. Plasma mostly displays the current frame.

On the original setup, Wallpaper Engine Scene projects have hit about **58–60 FPS at 1080p** when the scene allows it.

```text
Wallpaper Engine Scene / Video / Web
        ↓
isolated renderer
        ↓
shared-memory transport
        ↓
Altpaper Engine Frame → KDE Plasma
```

---

## Status

| Feature | Status |
| --- | --- |
| KDE Plasma 6 / Wayland | Working |
| KDE Plasma 6 / X11 | Experimental (output mapping and daemon startup implemented; verify rendering on your setup) |
| Multi-monitor | Working |
| Steam library discovery | Working |
| Wallpaper Engine **Scene** | Working (experimental) |
| **Video** (mpv, isolated) | Working |
| **Web** on the desktop | Working, with limits — see [known issues](docs/known-issues.md) |
| Packaged installer / AppImage | In progress |
| Gaming Mode | Working — pauses every screen while a game runs |

Altpaper Engine does **not** ship Steam Workshop content or Wallpaper Engine proprietary assets. You need your own Steam + Wallpaper Engine install for Scene Workshop items.

---

## Tested on

Developer machine: CachyOS, Plasma 6 / Wayland, Ryzen 7 5700G, RX 6600, 32 GB RAM,
two monitors (DP + HDMI, 1080p).

- Scene wallpaper: ~58 FPS at 1080p (depends on the scene), daemon + renderer
  around ~4% CPU and ≤800 MB RAM in light use.
- Video wallpaper: follows the source frame rate (e.g. 30 FPS source → ~30 FPS).
- Full-workshop sweep (312 local Scene items): 306 animated, 6 static fallbacks,
  0 crashes — see [known issues](docs/known-issues.md).
- Not stress-tested: 10–20 Plasma Activities at once, NVIDIA / Intel GPUs,
  4K outputs. Reports welcome.

---

## Limitations (honest list)

- **One wallpaper per output, shared across Activities.** If Activity A and B both
  use Altpaper Engine Frame on the same screen, they show the same stream. Per-Activity
  wallpapers are future work (see issue #4).
- **Web wallpapers have limits.** A page that listens to sound goes offline, and
  fit and position work only on pages of a fixed size.
- **Gaming Mode pauses every screen,** not just the one with the game.
- **Experimental overall.** Expect sharp edges; file bugs with distro, Plasma
  version, GPU/driver, outputs, wallpaper type/ID, and journal lines.

---

## Install

### Build from source (Arch / CachyOS)

```bash
sudo pacman -S --needed \
  base-devel cmake pkgconf \
  qt6-base qt6-declarative qt6-webengine \
  kauth wayland \
  mpv libjpeg-turbo \
  mesa glew freeglut \
  sdl2 lz4 ffmpeg libpulse freetype2 dbus \
  libx11 libxrandr libxinerama libxcursor libxi libxxf86vm \
  noto-fonts-cjk

# from this checkout

cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="$HOME/.local"

cmake --build build -j"$(nproc)"
cmake --install build
```

Other distros: use CMake’s missing-package errors as the source of truth for package names.

### Start the daemon

```bash
systemctl --user daemon-reload
systemctl --user enable --now altpaper.service
systemctl --user status altpaper.service
```

Logs:

```bash
journalctl --user -u altpaper.service -f
```

### Use it

1. Open **Altpaper Engine** from the app menu, or run `altpaper-ui`.
2. Desktop → Configure Desktop and Wallpaper → wallpaper type → **Altpaper Engine Frame**.
3. Pick a wallpaper in the Altpaper Engine UI and apply it to an output (`DP-1`, `HDMI-A-1`, …).

Local install lands under `~/.local` (binaries, Plasma plugin, user systemd unit). No `sudo` for that prefix.

---

## Steam / Wallpaper Engine

Altpaper Engine looks for `libraryfolders.vdf` in common places (`~/.steam/...`, `~/.local/share/Steam/...`) and can span multiple libraries.

If Steam lives somewhere odd:

```bash
systemctl --user edit altpaper.service
```

```ini
[Service]
Environment="ALTPAPER_STEAM_VDF=/path/to/steamapps/libraryfolders.vdf"
```

Then reload and restart the user service.

---

## Troubleshooting

| Symptom | Things to try |
| --- | --- |
| Altpaper Engine Frame missing | `ls ~/.local/share/plasma/wallpapers/org.altpaper.frame` — reopen wallpaper settings |
| Daemon won’t start | `systemctl --user status altpaper.service` + journal; `which altpaperd` |
| Steam wallpapers missing | Confirm VDF path / `ALTPAPER_STEAM_VDF`; Workshop download finished |
| Scene `renderer unavailable` | Logs; `ls ~/.local/bin/altpaper-scene-engine`; try another scene; re-download Workshop item |
| Noisy UI renderer errors | Known cleanup area — note if the wallpaper still draws |

When filing a bug, include distro, Plasma version, Wayland/X11, GPU/driver, outputs, wallpaper type/ID, and recent journal lines. Don’t attach copyrighted Workshop project files.

---

## Contributing

Bugs, patches, packaging help, and Plasma-edge cases are welcome. Read [CONTRIBUTING.md](CONTRIBUTING.md).

Prefer small, reviewable PRs you tested on real hardware (no blind dumps, no secrets). This project iterates with AI assistance under human review — every change is owned, reviewed, and hardware-tested.

Help wanted especially around: more GPUs, Scene compatibility reports, packaging, and Gaming Mode detection.

---

## Uninstall

```bash
systemctl --user disable --now altpaper.service

rm -f ~/.local/bin/altpaperd \
      ~/.local/bin/altpaper-scene-engine \
      ~/.local/bin/altpaper-plasma-output-map
rm -rf ~/.local/share/plasma/wallpapers/org.altpaper.frame
rm -f ~/.local/share/systemd/user/altpaper.service
rm -rf ~/.local/libexec/altpaper ~/.local/share/altpaper

systemctl --user daemon-reload
```

---

## License / third-party

Altpaper Engine is licensed under the **GNU General Public License v3.0 or later** — see [LICENSE](LICENSE).

This is required because the Scene path statically links [Almamu/linux-wallpaperengine](https://github.com/Almamu/linux-wallpaperengine) (GPL-3.0-or-later) into `altpaper-scene-engine` (`-Wl,--whole-archive wallpaperengine-core`). That makes the combined work a GPL-3.0-or-later derivative when distributed. See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). The Scene path vendors/customizes that upstream — keep those licenses intact.

Wallpaper Engine / Steam Workshop assets stay under their own terms and are **not** redistributed here. Altpaper Engine is independent and not affiliated with Valve, Steam, Wallpaper Engine, or KDE.

---

<div align="center">

A fork of [Altpaper Engine](https://github.com/NixaXI/AnisPaper) by NixaXI · [Known issues](docs/known-issues.md)

</div>
