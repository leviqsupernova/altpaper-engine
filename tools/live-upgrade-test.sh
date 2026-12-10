#!/usr/bin/env bash
# backup -> install -> rollback in a fake HOME seeded from the real install.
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
finish() { configure "$PREFIX_WAS" || true; rm -rf -- "$ROOT"; }
trap finish EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }

# Everything under the fake HOME except the backups themselves: type, mode,
# mtime, link target and content hash.
snapshot() {
  (cd "$FAKE" && find . -path ./.local/share/anispaper/backups -prune -o -print0 | sort -z |
    while IFS= read -r -d '' p; do
      if [[ -f "$p" && ! -L "$p" ]]; then
        printf '%s %s %s\n' "$p" "$(stat -c '%a %y' "$p")" "$(sha256sum <"$p")"
      elif [[ -d "$p" ]]; then
        printf '%s %s\n' "$p" "$(stat -c '%a' "$p")"
      else
        printf '%s -> %s\n' "$p" "$(readlink "$p")"
      fi
    done)
}

mkdir -p "$FAKE"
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
} | tar -cf - --verbatim-files-from -T -) | tar -C "$FAKE" -xpf -

export HOME="$FAKE"
configure "$FAKE/.local"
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
