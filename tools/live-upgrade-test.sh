#!/usr/bin/env bash
# backup -> install -> rollback in a fake HOME seeded from the real install,
# then the ways an unattended upgrade can go wrong.
# Reads the real ~/.local and ~/.config/anispaper, writes neither.
#
#   live-upgrade-test.sh <build-dir>   (its prefix is changed, then put back)
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD="$(realpath -e -- "$1")"
REAL_HOME="$HOME"
ROOT="$(mktemp -d)"
FAKE="$ROOT/home"
PREFIX_WAS="$(sed -n 's/^CMAKE_INSTALL_PREFIX:PATH=//p' "$BUILD/CMakeCache.txt")"

configure() { cmake -S "$HERE/.." -B "$BUILD" -DCMAKE_INSTALL_PREFIX="$1" >"$ROOT/configure.log" 2>&1 || { cat "$ROOT/configure.log"; return 1; }; }
finish() { configure "$PREFIX_WAS" || true; chmod -R u+rwX "$ROOT" 2>/dev/null; rm -rf -- "$ROOT"; }
trap finish EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }

# Everything under the fake HOME except the backups themselves: type, mode,
# mtime, link target and content hash.
snapshot() {
  (cd "$FAKE" && find . -path ./.local/share/anispaper/backups -prune -o -print0 | sort -z |
    while IFS= read -r -d '' p; do
      if [[ -f "$p" && ! -L "$p" ]]; then
        printf '%q %s %s\n' "$p" "$(stat -c '%a %y' "$p")" "$(sha256sum <"$p")"
      elif [[ -d "$p" && ! -L "$p" ]]; then
        printf '%q %s\n' "$p" "$(stat -c '%a' "$p")"
      else
        printf '%q -> %s\n' "$p" "$(readlink "$p")"
      fi
    done)
}

mkdir -p "$ROOT/pristine"
(cd "$REAL_HOME" && {
  find .local/bin -maxdepth 1 -name 'anis*'
  printf '%s\n' .local/libexec/anispaper .local/share/anispaper/fallback.jpg \
    .local/share/applications/org.anispaper.ui.desktop \
    .local/share/color-schemes/AnisStarlight.colors \
    .local/share/icons/hicolor/256x256/apps/anis-star.png \
    .local/share/kwin/scripts/anispaper-fullscreen \
    .local/share/plasma/wallpapers/org.anispaper.frame \
    .local/share/systemd/user/anispaper.service \
    .config/systemd/user/graphical-session.target.wants/anispaper.service \
    .config/anispaper
} | tar -cf - --verbatim-files-from -T -) | tar -C "$ROOT/pristine" -xpf -
fresh() { rm -rf -- "$FAKE"; cp -a "$ROOT/pristine" "$FAKE"; }

export HOME="$FAKE"
configure "$FAKE/.local"
fresh
snapshot >"$ROOT/before"

UPGRADE="$HERE/live-upgrade.sh"
ARCHIVE="$("$UPGRADE" backup "$BUILD")"
snapshot >"$ROOT/after-backup"
# mkdir of backups/ touches no file, so the tree must be unchanged.
diff "$ROOT/before" "$ROOT/after-backup" || fail "backup changed the tree"

SO="$FAKE/.local/share/plasma/wallpapers/org.anispaper.frame/contents/ui/org/anispaper/frame/libanispaperframeprovider.so"
"$UPGRADE" install "$FAKE/no/such.tar" "$BUILD" 2>/dev/null && fail "installed without a backup"
cp -p "$FAKE/.config/anispaper/wallpapers.json" "$ROOT/state"
echo ' ' >>"$FAKE/.config/anispaper/wallpapers.json"
"$UPGRADE" install "$ARCHIVE" "$BUILD" 2>/dev/null && fail "installed over a stale backup"
cp -p "$ROOT/state" "$FAKE/.config/anispaper/wallpapers.json"

exec 9<"$SO"
"$UPGRADE" install "$ARCHIVE" "$BUILD" >/dev/null 2>"$ROOT/install.log" ||
  { cat "$ROOT/install.log"; fail "install"; }
# The printed rollback must stop the daemon first; it would write over the restore.
grep -qxF "$(printf 'Rollback: systemctl --user stop anispaper.service; %q rollback %q' \
  "${ARCHIVE%/*}/live-upgrade.sh" "$ARCHIVE")" "$ROOT/install.log" || fail "rollback line"
cmp -s /dev/fd/9 "$REAL_HOME/${SO#"$FAKE"/}" || fail "the plugin was overwritten in place"
exec 9<&-

# Every installed file equals what a staged install of this build produces.
DESTDIR="$ROOT/expect" cmake --install "$BUILD" >/dev/null
while IFS= read -r -d '' f; do
  cmp -s "$f" "${f#"$ROOT/expect"}" || fail "not installed: ${f#"$ROOT/expect"}"
done < <(find "$ROOT/expect" -type f -print0)

# What the upgraded daemon would leave behind in the config directory.
echo '{"version":3}' >"$FAKE/.config/anispaper/wallpapers.json"
echo '{}' >"$FAKE/.config/anispaper/settings.json"

# Roll back with the copy stored next to the archive.
"${ARCHIVE%/*}/live-upgrade.sh" rollback "$ARCHIVE" 2>"$ROOT/rollback.log" ||
  { cat "$ROOT/rollback.log"; fail "rollback"; }
snapshot >"$ROOT/after"
diff "$ROOT/before" "$ROOT/after" || fail "rollback is not identical"
"${ARCHIVE%/*}/live-upgrade.sh" rollback "$ARCHIVE" 2>/dev/null || fail "second rollback"
snapshot >"$ROOT/after"
diff "$ROOT/before" "$ROOT/after" || fail "second rollback is not identical"

echo "live-upgrade: ok ($(wc -l <"${ARCHIVE%/*}/files") installed files, added: $(sed "s|$FAKE/||" "${ARCHIVE%/*}/added" | tr '\n' ' '))"

# ---- attacks; each starts from a fresh copy of the real install ----
# That install may already hold every file the build installs; take one away so
# there is a path the build adds.
rm -f -- "$ROOT/pristine/.local/share/applications/org.anispaper.ui.desktop"

start() { fresh; snapshot >"$ROOT/before"; ARCHIVE="$("$UPGRADE" backup "$BUILD")"; }
unchanged() { snapshot | diff "$ROOT/before" - >&2 || fail "$1"; }
install_ok() { "$UPGRADE" install "$ARCHIVE" "$BUILD" >/dev/null 2>"$ROOT/install.log" || { cat "$ROOT/install.log"; fail "install"; }; }
refused() { "$UPGRADE" install "$ARCHIVE" "$BUILD" >/dev/null 2>&1 && fail "$1" || true; }
KWIN_CODE="$FAKE/.local/share/kwin/scripts/anispaper-fullscreen/contents/code"
mkdir -p "$ROOT/shim"
export REAL_CMAKE="$(command -v cmake)"

# The real install is killed once it has replaced $KILL_AFTER; it fails even if
# cmake got to the end first.
cat >"$ROOT/shim/cmake" <<'EOF'
#!/usr/bin/env bash
[[ -z ${DESTDIR:-} && $1 == --install && -n ${KILL_AFTER:-} ]] || exec "$REAL_CMAKE" "$@"
was=$(stat -c %i "$KILL_AFTER")
"$REAL_CMAKE" "$@" & pid=$!
while [[ $(stat -c %i "$KILL_AFTER" 2>/dev/null) == "$was" ]] && kill -0 $pid 2>/dev/null; do :; done
kill -9 $pid 2>/dev/null || true
wait $pid || true
exit 1
EOF
chmod +x "$ROOT/shim/cmake"
for victim in .local/bin/anis-paperd \
  "${SO#"$FAKE"/}"; do
  start
  PATH="$ROOT/shim:$PATH" KILL_AFTER="$FAKE/$victim" \
    "$UPGRADE" install "$ARCHIVE" "$BUILD" >/dev/null 2>"$ROOT/install.log" && fail "a killed install succeeded"
  unchanged "an install killed after $victim was not rolled back"
done

# A directory cmake cannot unlink in: it would overwrite in place and the
# rollback could not undo it, so nothing may be installed.
start
chmod 555 "$KWIN_CODE"
refused "installed into a read-only directory"
chmod 755 "$KWIN_CODE"
unchanged "an install refused for a read-only directory changed files"

# Files that appear after the backup: in the config directory (tar -d does not
# see them) and at a path the build adds, even as a dangling link.
start
echo '{}' >"$FAKE/.config/anispaper/settings.json"
refused "installed although a config file appeared after the backup"
rm "$FAKE/.config/anispaper/settings.json"
unchanged "a refused install changed files"
ADDED="$(head -n1 "${ARCHIVE%/*}/added")"
ln -s /nonexistent "$ADDED"
refused "installed over a link that appeared after the backup"
rm "$ADDED"

# Inherited, these send the install elsewhere or make it links into the build.
start
DESTDIR="$ROOT/elsewhere" CMAKE_INSTALL_MODE=ABS_SYMLINK install_ok
[[ ! -e "$ROOT/elsewhere" && ! -L "$FAKE/.local/bin/anis-paperd" ]] &&
  cmp -s "$BUILD/anis-paperd" "$FAKE/.local/bin/anis-paperd" || fail "DESTDIR or CMAKE_INSTALL_MODE leaked into the install"

# A damaged backup is refused before anything is touched.
for damage in truncate flip added; do
  start
  install_ok
  snapshot >"$ROOT/upgraded"
  case $damage in
    # Cut at a member boundary: tar -t still reads it without an error.
    truncate) python3 -I -c 'import os, sys, tarfile
members = tarfile.open(sys.argv[1]).getmembers()
os.truncate(sys.argv[1], members[len(members) // 2].offset)' "$ARCHIVE" ;;
    flip) python3 -I -c 'import sys, tarfile
member = [m for m in tarfile.open(sys.argv[1]).getmembers() if m.name.endswith("bin/anis-paperd")][0]
with open(sys.argv[1], "r+b") as f:
    f.seek(member.offset_data + 1000); b = f.read(1)[0]
    f.seek(member.offset_data + 1000); f.write(bytes([b ^ 1]))' "$ARCHIVE" ;;
    added) : >"${ARCHIVE%/*}/added" ;;
  esac
  "${ARCHIVE%/*}/live-upgrade.sh" rollback "$ARCHIVE" 2>/dev/null && fail "rolled back from a damaged backup ($damage)"
  snapshot | diff "$ROOT/upgraded" - >&2 || fail "a refused rollback changed files ($damage)"
done

# A symlinked config directory (dotfiles) is restored through the link.
fresh
mv "$FAKE/.config/anispaper" "$ROOT/dotfiles"
ln -s "$ROOT/dotfiles" "$FAKE/.config/anispaper"
cp -p "$ROOT/dotfiles/wallpapers.json" "$ROOT/v2"
ARCHIVE="$("$UPGRADE" backup "$BUILD")"
install_ok
echo '{"version":3}' >"$FAKE/.config/anispaper/wallpapers.json"
"${ARCHIVE%/*}/live-upgrade.sh" rollback "$ARCHIVE" 2>/dev/null || fail "rollback with a symlinked config"
[[ -L "$FAKE/.config/anispaper" ]] || fail "the config symlink was replaced"
cmp -s "$ROOT/v2" "$ROOT/dotfiles/wallpapers.json" || fail "a symlinked config was not restored"
rm -rf "$ROOT/dotfiles"

# Two backups in the same second, and a failed one leaves nothing behind.
fresh
printf '#!/bin/sh\necho 20261210-120000\n' >"$ROOT/shim/date"
chmod +x "$ROOT/shim/date"
A1="$(PATH="$ROOT/shim:$PATH" "$UPGRADE" backup "$BUILD")"
A2="$(PATH="$ROOT/shim:$PATH" "$UPGRADE" backup "$BUILD")" || fail "a second backup in the same second"
[[ "$A1" != "$A2" ]] || fail "two backups share a directory"
rm -rf "$FAKE/.local/share/anispaper/backups"
chmod 000 "$FAKE/.config/anispaper/wallpapers.json"
"$UPGRADE" backup "$BUILD" >/dev/null 2>&1 && fail "backed up an unreadable config"
chmod 644 "$FAKE/.config/anispaper/wallpapers.json"
[[ -z "$(ls -A "$FAKE/.local/share/anispaper/backups")" ]] || fail "a failed backup left a directory"

echo "live-upgrade attacks: ok"
