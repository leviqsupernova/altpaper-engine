#!/usr/bin/env bash
# One-time switch of a running ~/.local AnisPaper install to Altpaper Engine.
# Install the Altpaper Engine build first (docs/live-upgrade.md); the old files
# stay where they are, so going back needs no backup.
#
#   migrate-from-anispaper.sh migrate                 settings, desktop, KWin script, service
#   migrate-from-anispaper.sh rollback                back to anispaper.service and its plugin
#   migrate-from-anispaper.sh cleanup <old manifest>  delete the old files, after a good migrate
#
# The old manifest is install_manifest.txt of the build AnisPaper was installed from.
set -Eeuo pipefail

OLD=anispaper NEW=altpaper
die() { printf 'migrate: %s\n' "$*" >&2; exit 1; }

# Points every desktop that shows plugin $1 at plugin $2, keeping its Output.
switch_plugin() {
  qdbus6 org.kde.plasmashell /PlasmaShell org.kde.PlasmaShell.evaluateScript "
    for (const d of desktops()) {
      if (d.wallpaperPlugin !== 'org.$1.frame') continue;
      d.currentConfigGroup = ['Wallpaper', 'org.$1.frame', 'General'];
      const output = d.readConfig('Output');
      d.wallpaperPlugin = 'org.$2.frame';
      d.currentConfigGroup = ['Wallpaper', 'org.$2.frame', 'General'];
      d.writeConfig('Output', output);
      print(d.id + ': ' + output + '\n');
    }"
}

switch_kwin_script() {
  kwriteconfig6 --file kwinrc --group Plugins --key "$1-fullscreenEnabled" --delete
  kwriteconfig6 --file kwinrc --group Plugins --key "$2-fullscreenEnabled" true
  qdbus6 org.kde.KWin /KWin reconfigure
}

# The lock screen, if login-setup pointed it at the old plugin.
switch_lock_screen() {
  [[ "$(kreadconfig6 --file kscreenlockerrc --group Greeter --key WallpaperPlugin)" == "org.$1.frame" ]] ||
    return 0
  kwriteconfig6 --file kscreenlockerrc --group Greeter --key WallpaperPlugin "org.$2.frame"
}

migrate() {
  [[ -f "$HOME/.local/share/systemd/user/$NEW.service" ]] ||
    die "install the Altpaper Engine build first"
  # Past this point a failure leaves a half switch; rollback handles any step.
  trap 'printf "migrate: failed part way; undo with: %q rollback\n" "$0" >&2' ERR
  # Copies, so rollback finds the old files untouched. backups/ belongs to the old install.
  # Data first, while the old daemon still plays: it is the big part.
  local item
  for item in "$HOME/.local/share/$OLD"/*; do
    [[ -e "$item" && "${item##*/}" != backups ]] || continue
    cp -a -n -- "$item" "$HOME/.local/share/$NEW/"
  done
  # Settings after the stop: the daemon writes pending state on exit.
  systemctl --user disable --now "$OLD.service"
  if [[ -e "$HOME/.config/$NEW" ]]; then
    printf 'migrate: %s exists, old settings not copied\n' "$HOME/.config/$NEW" >&2
  elif [[ -d "$HOME/.config/$OLD" ]]; then
    cp -a -- "$HOME/.config/$OLD" "$HOME/.config/$NEW"
    # Saved file and folder picks carry this key.
    [[ ! -f "$HOME/.config/$NEW/wallpaper-properties.json" ]] ||
      sed -i 's/"anispaperGrant"/"altpaperGrant"/g' "$HOME/.config/$NEW/wallpaper-properties.json"
  fi
  # systemctl --user edit overrides, such as a Steam library path.
  local drop="$HOME/.config/systemd/user/$OLD.service.d"
  if [[ -d "$drop" && ! -e "$HOME/.config/systemd/user/$NEW.service.d" ]]; then
    cp -a -- "$drop" "$HOME/.config/systemd/user/$NEW.service.d"
    sed -i 's/ANISPAPER_/ALTPAPER_/g' "$HOME/.config/systemd/user/$NEW.service.d"/*.conf
  fi
  switch_kwin_script "$OLD" "$NEW"
  switch_lock_screen "$OLD" "$NEW"
  systemctl --user daemon-reload
  systemctl --user enable --now "$NEW.service"
  switch_plugin "$OLD" "$NEW"
  systemctl --user restart plasma-plasmashell.service
  echo "Done. If anything is wrong: $0 rollback"
  [[ ! -e "/etc/sddm.conf.d/zz-$OLD-autologin.conf" && ! -d "/var/lib/$OLD" ]] ||
    echo "Login screen: in Konsole run  $OLD-login-setup disable && $NEW-login-setup enable --autologin  (drop --autologin if you do not use it)"
}

rollback() {
  [[ -f "$HOME/.local/share/systemd/user/$OLD.service" ]] ||
    die "the old install was cleaned up; nothing to roll back to"
  systemctl --user disable --now "$NEW.service" || true
  switch_kwin_script "$NEW" "$OLD"
  switch_lock_screen "$NEW" "$OLD"
  systemctl --user enable --now "$OLD.service"
  switch_plugin "$NEW" "$OLD"
  systemctl --user restart plasma-plasmashell.service
  echo "Back on AnisPaper. ~/.config/$NEW and ~/.local/share/$NEW are left in place."
}

cleanup() {
  local manifest=$1 path
  [[ -f "$manifest" ]] || die "no such manifest: $manifest"
  [[ "$(systemctl --user is-active "$NEW.service")" == active ]] ||
    die "$NEW.service is not running; not deleting the old install"
  # Its login-setup is the only tool that undoes its autologin and SDDM theme edit.
  [[ ! -e "/etc/sddm.conf.d/zz-$OLD-autologin.conf" && ! -d "/var/lib/$OLD" ]] ||
    die "the old login setup is still on: run $OLD-login-setup disable first"
  # Check every line before deleting any: only the old install's own files.
  while IFS= read -r path || [[ -n "$path" ]]; do
    [[ "$path" == "$(realpath -m -s -- "$path")" && "$path" == "$HOME/.local/"*/* &&
       "${path#"$HOME"/.local/}" == *[Aa]nis* &&
       "${path#"$HOME"/.local/}" != *altpaper* ]] || die "unexpected path in manifest: $path"
  done <"$manifest"
  while IFS= read -r path || [[ -n "$path" ]]; do rm -f -- "$path"; done <"$manifest"
  find "$HOME/.local/share/plasma/wallpapers/org.$OLD.frame" "$HOME/.local/share/kwin/scripts/$OLD-fullscreen" \
    "$HOME/.local/libexec/$OLD" -depth -type d -empty -delete 2>/dev/null || true
  systemctl --user daemon-reload
  echo "Old files removed. Kept: ~/.config/$OLD and ~/.local/share/$OLD (settings, logins, backups)."
}

case "${1:-}:$#" in
  migrate:1) migrate ;;
  rollback:1) rollback ;;
  cleanup:2) cleanup "$2" ;;
  *) die "usage: migrate | rollback | cleanup <old install_manifest.txt>" ;;
esac
