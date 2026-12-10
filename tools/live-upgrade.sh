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
# Inherited, these send the install elsewhere or make it links into the build.
unset DESTDIR CMAKE_INSTALL_MODE

PREFIX="$HOME/.local"
# Resolved, so a symlinked config directory is saved and restored by its contents.
CONFIG="$(realpath -m -- "$HOME/.config/anispaper")"
BACKUPS="$PREFIX/share/anispaper/backups"
SCRATCH="$(mktemp -d)"
PARTIAL=
trap 'rm -rf -- "$SCRATCH" ${PARTIAL:+"$PARTIAL"}' EXIT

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
  dir=$(mktemp -d "$BACKUPS/$(date +%Y%m%d-%H%M%S).XXXX")
  PARTIAL=$dir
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
  # tar -t passes an archive cut at a member boundary, and never reads file data.
  (cd "$dir" && sha256sum backup.tar files present added added-dirs >SHA256SUMS)
  PARTIAL=
  printf '%s\n' "$dir/backup.tar"
}

# Sets BACKUP_DIR; refuses anything that is not a complete backup of ours.
open_backup() {
  local archive name
  archive=$(realpath -e -- "$1") || die "no such backup: $1"
  BACKUP_DIR=${archive%/*}
  [[ "$archive" == "$(realpath -e -- "$BACKUPS")"/*/backup.tar ]] ||
    die "not a backup under $BACKUPS: $1"
  for name in files present added added-dirs SHA256SUMS; do
    [[ -f "$BACKUP_DIR/$name" ]] || die "backup is incomplete, missing $name"
  done
  (cd "$BACKUP_DIR" && sha256sum --quiet -c SHA256SUMS) >&2 || die "backup is damaged: $BACKUP_DIR"
}

install_build() {
  local build=$2 path dir
  open_backup "$1"
  install_list "$build" >"$SCRATCH/files"
  cmp -s "$SCRATCH/files" "$BACKUP_DIR/files" ||
    die "the backup was made for a different file list; run backup again"
  tar -C / -df "$BACKUP_DIR/backup.tar" >"$SCRATCH/diff" 2>&1 ||
    { cat "$SCRATCH/diff" >&2; die "files changed since the backup; run backup again"; }
  # tar -d does not see files added to the config directory.
  cmp -s <(tar -tf "$BACKUP_DIR/backup.tar" | sort) \
    <(tar -C / -cvf /dev/null --verbatim-files-from -T "$BACKUP_DIR/present" | sort) ||
    die "files were added since the backup; run backup again"
  while IFS= read -r path; do
    [[ ! -e "$path" && ! -L "$path" ]] || die "$path appeared since the backup; run backup again"
  done <"$BACKUP_DIR/added"
  # Where cmake cannot unlink it overwrites in place, and rollback could not undo that.
  while IFS= read -r path; do
    dir=${path%/*}
    while [[ -n "$dir" && ! -d "$dir" ]]; do dir=${dir%/*}; done
    [[ -w "${dir:-/}" ]] || die "cannot write to ${dir:-/}"
  done <"$BACKUP_DIR/files"
  printf 'Rollback: systemctl --user stop anispaper.service; %q rollback %q\n' "$BACKUP_DIR/live-upgrade.sh" "$BACKUP_DIR/backup.tar" >&2
  # Always copy: "same mtime" must not leave an old file in place.
  # Unattended, a half install would stay until someone ran the rollback.
  if ! CMAKE_INSTALL_ALWAYS=1 cmake --install "$build" >&2; then
    printf 'live-upgrade: install failed part way; rolling back\n' >&2
    rollback "$1"
    die "install failed; the backup was restored"
  fi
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
