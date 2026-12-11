#!/bin/bash
# anispaper-login-setup on a fake system.
# User part: a private kscreenlockerrc and a stub sudo that only records.
# Root part: tmpfs over the SDDM config, the SDDM themes and /var/lib inside a
# private user+mount namespace.  enable must point the lock and login screens
# at AnisPaper; disable must give back every file as it was.
set -euo pipefail
script=$(readlink -f -- "${1:?usage: login_setup_test.sh <anispaper-login-setup>}")
fail() { echo "login_setup_test: FAIL $*" >&2; exit 1; }

if [[ ${2:-} != --inside ]]; then
  command -v kwriteconfig6 >/dev/null || { echo "SKIP: no kwriteconfig6"; exit 77; }
  work=$(mktemp -d)
  trap 'rm -rf -- "$work"' EXIT
  mkdir -p "$work/cfg" "$work/data/plasma/wallpapers/org.anispaper.frame" "$work/bin"
  printf '#!/bin/bash\necho "$*" >> "%s/sudo.log"\n' "$work" > "$work/bin/sudo"
  chmod +x "$work/bin/sudo"
  printf '[Greeter]\nWallpaperPlugin=a2n.blur\n' > "$work/cfg/kscreenlockerrc"
  user() { PATH="$work/bin:$PATH" XDG_CONFIG_HOME=$work/cfg XDG_DATA_HOME=$work/data \
             "$script" "$@" >/dev/null; }
  lockrc() { XDG_CONFIG_HOME=$work/cfg kreadconfig6 --file kscreenlockerrc --group "$1" --key "$2"; }

  user enable --autologin
  [[ $(lockrc Greeter WallpaperPlugin) == org.anispaper.frame ]] || fail "lock screen plugin not set"
  [[ $(lockrc Daemon LockOnStart) == true ]] || fail "LockOnStart not set"
  grep -q -- '--root enable yes' "$work/sudo.log" || fail "root part not asked for autologin"
  user enable  # without --autologin: plugin stays, lock on login goes back
  [[ $(lockrc Greeter WallpaperPlugin) == org.anispaper.frame ]] || fail "plugin lost on re-enable"
  [[ -z $(lockrc Daemon LockOnStart) ]] || fail "LockOnStart left on without --autologin"
  user disable
  [[ $(lockrc Greeter WallpaperPlugin) == a2n.blur ]] || fail "old lock screen plugin not restored"
  [[ -z $(lockrc Daemon LockOnStart) ]] || fail "LockOnStart not removed"
  [[ ! -e $work/cfg/anispaper/login-setup.backup ]] || fail "backup left behind"
  grep -q -- '--root disable' "$work/sudo.log" || fail "root part not asked to disable"
  # disable without a backup keeps settings it did not make
  XDG_CONFIG_HOME=$work/cfg kwriteconfig6 --file kscreenlockerrc --group Daemon --key LockOnStart true
  user disable
  [[ $(lockrc Greeter WallpaperPlugin) == a2n.blur ]] || fail "disable dropped a foreign plugin"
  [[ $(lockrc Daemon LockOnStart) == true ]] || fail "disable dropped the user's LockOnStart"
  echo "login_setup_test: user part OK"

  [[ -d /etc/sddm.conf.d && -d /usr/share/sddm/themes ]] || { echo "SKIP: no SDDM"; exit 77; }
  unshare --map-root-user --mount true 2>/dev/null || { echo "SKIP: no user namespaces"; exit 77; }
  unshare --map-root-user --mount -- "$0" "$script" --inside
  exit
fi

mount -t tmpfs none /etc/sddm.conf.d
mount -t tmpfs none /usr/share/sddm/themes
mount -t tmpfs none /var/lib
mount -t tmpfs none /etc/pam.d
theme=/usr/share/sddm/themes/breeze
mkdir "$theme"
printf '[Theme]\nCurrent=breeze\n' > /etc/sddm.conf.d/kde_settings.conf
original=$'[General]\nbackground=cat.png\nshowClock=true\ntype=image\n'
printf '%s' "$original" > "$theme/theme.conf.user"

root() { SUDO_USER=root "$script" --root "$@"; }
root enable yes
[[ -d /var/lib/anispaper ]] || fail "no shared login dir"
grep -qx 'background=/var/lib/anispaper/wallpaper-still.png' "$theme/theme.conf.user" ||
  fail "theme background not pointed at the still: $(cat "$theme/theme.conf.user")"
grep -qx 'showClock=true' "$theme/theme.conf.user" || fail "other theme keys lost"
grep -qx 'User=root' /etc/sddm.conf.d/zz-anispaper-autologin.conf || fail "no autologin"
grep -qx -- '-auth      optional    pam_gnome_keyring.so' /etc/pam.d/kde ||
  fail "lock screen PAM does not unlock the keyring"
grep -q 'include *system-local-login' /etc/pam.d/kde || fail "lock screen PAM lost its auth stack"
root enable yes  # twice is the same as once
[[ $(grep -c '^background=' "$theme/theme.conf.user") == 1 ]] || fail "duplicate background keys"
[[ $(grep -c '^\[General\]' "$theme/theme.conf.user") == 1 ]] || fail "duplicate [General]"
root enable no
[[ ! -e /etc/sddm.conf.d/zz-anispaper-autologin.conf ]] || fail "autologin left on"
[[ ! -e /etc/pam.d/kde ]] || fail "keyring PAM file left without autologin"
root disable
[[ $(cat "$theme/theme.conf.user"; echo .) == "$original." ]] || fail "theme.conf.user not restored"
[[ ! -e $theme/theme.conf.user.anispaper-backup ]] || fail "backup left behind"
[[ ! -e /var/lib/anispaper ]] || fail "shared login dir left behind"
# The SDDM theme changes between enable and disable: the old one is restored.
root enable no
mkdir /usr/share/sddm/themes/other
printf '[Theme]\nCurrent=other\n' > /etc/sddm.conf.d/kde_settings.conf
root disable
[[ $(cat "$theme/theme.conf.user"; echo .) == "$original." ]] || fail "old theme not restored"
printf '[Theme]\nCurrent=breeze\n' > /etc/sddm.conf.d/kde_settings.conf
rm "$theme/theme.conf.user"
root enable no
root enable yes  # must not back up its own file
root disable
[[ ! -e $theme/theme.conf.user ]] || fail "a theme.conf.user that did not exist was left"
echo 'auth required pam_deny.so  # mine' > /etc/pam.d/kde
root enable yes
root disable
grep -q '# mine' /etc/pam.d/kde || fail "a hand-made /etc/pam.d/kde was changed"
echo "login_setup_test: root part OK"
