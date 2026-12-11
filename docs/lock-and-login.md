# Wallpaper on the lock screen and the login screen

```
altpaper-login-setup enable               # lock screen + SDDM background
altpaper-login-setup enable --autologin   # also: boot straight into a locked session
altpaper-login-setup disable              # undo all of it
altpaper-login-setup status
```

`enable` asks for the sudo password once.

## What it changes

| Where | Change | Undone by `disable` |
|---|---|---|
| `~/.config/kscreenlockerrc` | `[Greeter] WallpaperPlugin=org.altpaper.frame` | old value restored |
| `~/.config/kscreenlockerrc` | `[Daemon] LockOnStart=true` (only with `--autologin`) | old value restored |
| `/var/lib/altpaper/` | owned by you; the daemon copies its still here | removed |
| `<SDDM theme>/theme.conf.user` | `background=/var/lib/altpaper/wallpaper-still.png` | old file restored |
| `/etc/sddm.conf.d/zz-altpaper-autologin.conf` | `[Autologin] User=<you>` (only with `--autologin`) | removed |
| `/etc/pam.d/kde` | the lock screen's PAM stack plus `pam_gnome_keyring` (only with `--autologin`; a hand-made file is left alone) | removed |

## How it behaves

- **Lock screen** (after sleep, or right after an autologin): kscreenlocker draws
  the `org.altpaper.frame` plugin, which shows the same live frames as the
  desktop. While the lock screen shows it, the daemon does not pause for the
  lock or for windows under it. A dark screen or a running game still pauses it.
- **Wallpaper still**: five seconds after a wallpaper starts, the daemon saves
  the first screen's picture to `~/.local/share/altpaper/wallpaper-still.png`,
  and a copy in `/var/lib/altpaper/` when that dir exists. A wallpaper that
  is still loading, shows a placeholder or is in safe mode is retried for up
  to 30 s and never saved.
- **Fallback**: with no live frames (daemon not up yet at login, crashed,
  wallpaper failed), the plugin shows that still, then the shipped
  `fallback.jpg`. A wallpaper that is starting shows the still as well, until
  its first frame. The password box is never affected.
- **SDDM** (logout, switch user, boot without autologin) shows the still. SDDM
  runs before your session, so it cannot be live.
- **Autologin**: no password is typed at login, so the GNOME login keyring is
  unlocked by the password typed on the lock screen instead (`/etc/pam.d/kde`).
  It must be the same as your login password. KDE Wallet gets no such unlock.

## Stuck on a broken lock screen

Ctrl+Alt+F3, log in, then:

```
altpaper-login-setup disable && loginctl unlock-sessions
```
