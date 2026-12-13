<div align="center">

<img src="assets/banner-altpaper.svg" alt="Altpaper Engine banner" width="100%" />

# Altpaper Engine

Live wallpapers for Linux desktops that run KDE Plasma 6. It plays Wallpaper Engine content from your own Steam library.

[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-blue.svg)](LICENSE)

A fork of [AnisPaper](https://github.com/NixaXI/AnisPaper) by NixaXI

</div>

## What it is

Altpaper Engine plays Wallpaper Engine scenes, videos and web pages as your desktop wallpaper. It ships no Workshop content and none of Wallpaper Engine's own files. For Workshop scenes you need your own Steam and Wallpaper Engine install.

It is a fork of AnisPaper, renamed and extended. The section "What this fork adds" lists the differences.

## Which systems

It needs:

- Linux.
- The KDE Plasma 6 desktop. The wallpaper is a Plasma plugin, so GNOME and other desktops cannot use it.
- A Wayland session for every feature. Plasma on X11 has code paths from AnisPaper, which marks them experimental. I have not tried X11.

Where it has run:

- Arch Linux, Plasma 6.8 on Wayland, Ryzen 7 5700X, Radeon RX 570, one 2560×1440 monitor. This is the machine the fork is developed and tested on.
- CachyOS with a Radeon RX 6600 and two 1080p monitors. That was AnisPaper's development machine, before the fork's changes.

Where it could run, untested:

- Other Arch-based distros, with the install commands below as they are.
- Any other distro that ships Plasma 6, if you find the package names yourself. CMake reports what is missing.
- NVIDIA and Intel graphics, and 4K screens.

## How it works

The rendering runs in separate processes, outside Plasma. Plasma only shows the finished frames, so a wallpaper that crashes does not take the desktop with it. AnisPaper already worked this way, and the fork keeps that design.

There are four parts: `altpaper-ui` (the app you click in), `altpaperd` (a background service), the renderer processes, and a small Plasma wallpaper plugin called Altpaper Engine Frame. A KWin script, `altpaper-fullscreen`, tells the service which screens are covered by a fullscreen window.

## What this fork adds to AnisPaper

- A redesigned app window, with filters for type, tag and resolution in your library.
- Workshop search inside the app, and downloads without the Steam client. Login is by QR code, so the app never sees your password. This needs [DepotDownloader](https://github.com/SteamRE/DepotDownloader) at `~/.local/share/altpaper/depotdownloader/DepotDownloader`.
- The options a wallpaper's author defined (colours, sliders, files) show up in the app and apply without a blink. Presets work too.
- One wallpaper across several screens (clone or span), plus fill, fit, stretch, centre, zoom and mirror.
- A speed slider.
- The wallpaper on the lock screen, and a still of it on the SDDM login screen. See [docs/lock-and-login.md](docs/lock-and-login.md).
- Frames go from the renderer to the desktop as shared GPU buffers where possible, instead of being copied through memory. See [docs/zero-copy.md](docs/zero-copy.md).
- Scene fixes. On my 128 Workshop scenes and presets, 109 worked and 9 crashed before the fixes; 117 work and none crash after them.
- Web wallpapers can react to the system's sound, and scene wallpapers can follow the mouse.
- Pause rules: a screen pauses under a fullscreen window, when it is off, and when the session is locked. Each screen shows whether it is paused, and wallpapers can be muted. Gaming Mode, which pauses while a game runs, came from AnisPaper.

## Limitations

- 3D scenes (the ones with a perspective camera) are not supported. The app refuses them.
- Application wallpapers are not supported.
- Some scene scripts are only partly supported, so a few wallpapers show missing text or effects. The list is in [docs/known-issues.md](docs/known-issues.md).
- A web wallpaper that listens to sound loses its network connection while it listens. This is on purpose, so that what it hears cannot leave your machine.
- Fit and position work for web wallpapers only when the page has a fixed size.
- Each screen has one wallpaper, shared by all Plasma Activities.
- Gaming Mode pauses every screen, because it cannot tell which screen the game is on.
- Long video sessions slowly use more memory, some tens of MiB per hour.
- Pausing under fullscreen windows needs Wayland and the `altpaper-fullscreen` KWin script switched on.

Built but not yet proven on real hardware: a full Workshop download with a real Steam login, clone and span on two physical monitors (tested on virtual screens only), and mouse following with a real mouse.

## Install

Build from source on Arch Linux:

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

Everything goes under `~/.local`, so the install itself needs no `sudo`.

Start the service:

```bash
systemctl --user daemon-reload
systemctl --user enable --now altpaper.service
```

Then:

1. Right-click the desktop, choose Configure Desktop and Wallpaper, and set the wallpaper type to Altpaper Engine Frame.
2. Open Altpaper Engine from the app menu, or run `altpaper-ui`.
3. Pick a wallpaper and apply it to a screen.

If Steam is in an unusual place, run `systemctl --user edit altpaper.service` and add:

```ini
[Service]
Environment="ALTPAPER_STEAM_VDF=/path/to/steamapps/libraryfolders.vdf"
```

## When something is wrong

Logs:

```bash
journalctl --user -u altpaper.service -f
```

| Problem | Check |
| --- | --- |
| Altpaper Engine Frame is not in the wallpaper list | `ls ~/.local/share/plasma/wallpapers/org.altpaper.frame`, then reopen the wallpaper settings |
| The service does not start | `systemctl --user status altpaper.service` and `which altpaperd` |
| Steam wallpapers are missing | The `ALTPAPER_STEAM_VDF` path, and whether the Workshop download finished |
| A scene says `renderer unavailable` | The logs, and `ls ~/.local/bin/altpaper-scene-engine` |

For a bug report, include your distro, Plasma version, Wayland or X11, GPU and driver, the wallpaper's type and Workshop ID, and the log lines. Please do not attach Workshop files.

## Uninstall

If you set up the lock screen or login screen, run `altpaper-login-setup disable` first. Then:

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

## Contributing

Bug reports and small patches are welcome. See [CONTRIBUTING.md](CONTRIBUTING.md). All of this fork's code was written by Claude, Anthropic's AI model. I direct the work and test it on my own machine.

## License

GPL-3.0-or-later, see [LICENSE](LICENSE). The scene renderer includes [Almamu/linux-wallpaperengine](https://github.com/Almamu/linux-wallpaperengine), which has the same licence. Details are in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

Wallpaper Engine and Workshop content stay under their own terms and are not included. This project is not affiliated with Valve, Steam, Wallpaper Engine or KDE.
