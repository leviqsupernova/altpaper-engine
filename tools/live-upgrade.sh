#!/usr/bin/env bash
# Upgrade a live ~/.local install with a way back. See docs/live-upgrade.md.
#
#   live-upgrade.sh backup   <build-dir>              prints the archive path
#   live-upgrade.sh install  <archive> <build-dir>
#   live-upgrade.sh rollback <archive>
#
# Never starts, stops or restarts anything: it prints those commands.
set -euo pipefail
umask 022
export LC_ALL=C

PREFIX="$HOME/.local"
CONFIG="$HOME/.config/anispaper"
BACKUPS="$PREFIX/share/anispaper/backups"
SCRATCH="$(mktemp -d)"
trap 'rm -rf -- "$SCRATCH"' EXIT

die() { printf 'live-upgrade: %s\n' "$*" >&2; exit 1; }

follow_up() {
  cat >&2 <<'EOF'

Now run these (this script does not):
  systemctl --user daemon-reload
  systemctl --user restart anispaper.service
  systemctl --user restart plasma-plasmashell.service
EOF
}

# Every path `cmake --install <build>` writes, from a staged install.
install_list() {
  local build=$1 stage="$SCRATCH/stage" path
  [[ -f "$build/CMakeCache.txt" ]] || die "not a build directory: $build"
  # The unit file has the configure-time prefix baked in, so --prefix is not enough.
  grep -qxF "CMAKE_INSTALL_PREFIX:PATH=$PREFIX" "$build/CMakeCache.txt" ||
    die "$build is not configured with -DCMAKE_INSTALL_PREFIX=$PREFIX"
  DESTDIR="$stage" cmake --install "$build" >"$SCRATCH/stage.log" 2>&1 ||
    { cat "$SCRATCH/stage.log" >&2; die "staged install failed; is the build complete?"; }
  # The manifest's last line has no newline.
  while IFS= read -r path || [[ -n "$path" ]]; do
    path=${path#"$stage"}
    [[ "$path" == "$PREFIX"/* ]] || die "install would write outside $PREFIX: $path"
    printf '%s\n' "$path"
  done <"$build/install_manifest.txt" | sort
}

backup() {
  local build=$1 dir path parent
  install_list "$build" >"$SCRATCH/files"
  mkdir -p "$BACKUPS"
  dir="$BACKUPS/$(date +%Y%m%d-%H%M%S)"
  mkdir -m 700 "$dir" || die "backup already exists: $dir"
  cp "$SCRATCH/files" "$dir/files"
  : >"$dir/present"; : >"$dir/added"; : >"$dir/added-dirs"
  while IFS= read -r path; do
    if [[ -e "$path" || -L "$path" ]]; then
      printf '%s\n' "${path#/}" >>"$dir/present"
    else
      printf '%s\n' "$path" >>"$dir/added"
      parent=${path%/*}
      while [[ ! -d "$parent" ]]; do
        printf '%s\n' "$parent" >>"$dir/added-dirs"
        parent=${parent%/*}
      done
    fi
  done <"$dir/files"
  [[ -d "$CONFIG" ]] && printf '%s\n' "${CONFIG#/}" >>"$dir/present"
  # posix format keeps sub-second mtimes, which Qt's QML cache compares.
  tar --format=posix -C / -cpf "$dir/backup.tar.part" --verbatim-files-from -T "$dir/present"
  tar -C / -df "$dir/backup.tar.part" >&2 || die "archive does not match the disk"
  mv "$dir/backup.tar.part" "$dir/backup.tar"
  # So rollback still works if this checkout is gone.
  cp "${BASH_SOURCE[0]}" "$dir/live-upgrade.sh"
  chmod 755 "$dir/live-upgrade.sh"
  printf '%s\n' "$dir/backup.tar"
}

# Sets BACKUP_DIR; refuses anything that is not a complete backup of ours.
open_backup() {
  local archive name
  archive=$(realpath -e -- "$1") || die "no such backup: $1"
  BACKUP_DIR=${archive%/*}
  [[ "$archive" == "$(realpath -e -- "$BACKUPS")"/*/backup.tar ]] ||
    die "not a backup under $BACKUPS: $1"
  for name in files present added added-dirs; do
    [[ -f "$BACKUP_DIR/$name" ]] || die "backup is incomplete, missing $name"
  done
  tar -tf "$archive" >/dev/null || die "archive is damaged: $archive"
}

install_build() {
  local build=$2 path
  open_backup "$1"
  install_list "$build" >"$SCRATCH/files"
  cmp -s "$SCRATCH/files" "$BACKUP_DIR/files" ||
    die "the backup was made for a different file list; run backup again"
  tar -C / -df "$BACKUP_DIR/backup.tar" >"$SCRATCH/diff" 2>&1 ||
    { cat "$SCRATCH/diff" >&2; die "files changed since the backup; run backup again"; }
  while IFS= read -r path; do
    [[ ! -e "$path" ]] || die "$path appeared since the backup; run backup again"
  done <"$BACKUP_DIR/added"
  printf 'Rollback: %q rollback %q\n' "$BACKUP_DIR/live-upgrade.sh" "$BACKUP_DIR/backup.tar" >&2
  # Always copy: "same mtime" must not leave an old file in place.
  CMAKE_INSTALL_ALWAYS=1 cmake --install "$build" >&2 ||
    die "install failed part way; run the rollback command above"
  follow_up
}

rollback() {
  local path
  open_backup "$1"
  while IFS= read -r path; do rm -f -- "$path"; done <"$BACKUP_DIR/added"
  # added-dirs lists children before parents.
  while IFS= read -r path; do rmdir -- "$path" 2>/dev/null || true; done <"$BACKUP_DIR/added-dirs"
  # Keep the upgraded config: it may hold choices made since the install.
  if [[ -d "$CONFIG" ]]; then
    mv -- "$CONFIG" "$(mktemp -d "$BACKUP_DIR/config-replaced.XXXXXX")/anispaper"
  fi
  # unlink-first: a running daemon or plasmashell keeps its old inode.
  tar -C / -xpf "$BACKUP_DIR/backup.tar" --unlink-first
  tar -C / -df "$BACKUP_DIR/backup.tar" >&2 || die "restored files do not match the archive"
  printf 'Restored %s\n' "$BACKUP_DIR/backup.tar" >&2
  follow_up
}

case "${1:-}:$#" in
  backup:2) backup "$2" ;;
  install:3) install_build "$2" "$3" ;;
  rollback:2) rollback "$2" ;;
  *) die "usage: backup <build-dir> | install <archive> <build-dir> | rollback <archive>" ;;
esac
