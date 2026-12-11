#!/usr/bin/env bash
# Renames AnisPaper to Altpaper Engine in the tracked files of this checkout:
# file names first, then contents. Safe to run again, for example on a branch
# that was started before the rename and then merged.
#
#   tools/rename-to-altpaper.sh          rename
#   tools/rename-to-altpaper.sh --check  list what is left, exit 1 if anything
#
# Left alone: links to the upstream project (NixaXI/AnisPaper), its copyright
# notices, tools/sweep/artifacts (logs of past runs), and the one-time
# migration script and its notes, which name the old install on purpose.
set -euo pipefail
cd "$(git rev-parse --show-toplevel)"

SKIP=(':!tools/sweep/artifacts' ':!tools/rename-to-altpaper.sh' ':!tools/migrate-from-anispaper.sh'
      ':!docs/live-upgrade.md')

# Longest forms first; identifiers lose the space, prose gets the full name.
rename() {
  sed -e 's#NixaXI/AnisPaper#@UPSTREAM@#g' \
      -e 's#FileCopyrightText: AnisPaper#@COPYRIGHT@#g' \
      -e 's/anis-paper-scene-engine/altpaper-scene-engine/g' \
      -e 's/anis-paperd/altpaperd/g' \
      -e 's/anis-paper-ui/altpaper-ui/g' \
      -e 's/anis-paper/altpaper/g' \
      -e 's/anis-star/altpaper/g' \
      -e 's/AnisStarlight/AltpaperStarlight/g' \
      -e 's/Anis Starlight/Altpaper Starlight/g' \
      -e 's/"ANIS"/"ALTP"/g' \
      -e 's/ANISPAPER/ALTPAPER/g' \
      -e 's/anispaper/altpaper/g' \
      -e 's/AnisPaper Frame/Altpaper Engine Frame/g' \
      -e 's/\([a-z]\)AnisPaper/\1Altpaper/g' \
      -e 's/AnisPaper\([A-Z]\)/Altpaper\1/g' \
      -e 's/AnisPaper/Altpaper Engine/g' \
      -e 's#@UPSTREAM@#NixaXI/AnisPaper#g' \
      -e 's#@COPYRIGHT@#FileCopyrightText: AnisPaper#g' "$@"
}
PATTERN='anis-?paper|anis-star|AnisStar|Anis Starlight|"ANIS"'

if [[ "${1:-}" == --check ]]; then
  ! git grep -n -I -i -E "$PATTERN" -- . "${SKIP[@]}" | grep -v -E 'NixaXI/AnisPaper|FileCopyrightText: AnisPaper'
  exit
fi

# Deepest paths first so a directory moves after its contents.
{ git ls-files -- . "${SKIP[@]}" | grep -i -E "$PATTERN" || true; } | sort -r | while IFS= read -r path; do
  new=$(printf '%s\n' "$path" | rename)
  [[ "$new" == "$path" ]] && continue
  mkdir -p "$(dirname "$new")"
  git mv -- "$path" "$new"
  rmdir -p --ignore-fail-on-non-empty -- "$(dirname "$path")"
done

{ git grep -l -z -I -i -E "$PATTERN" -- . "${SKIP[@]}" || true; } | while IFS= read -r -d '' file; do
  rename -i "$file"
done
echo "Renamed. Left over (should be only upstream links):"
"$0" --check && echo "  nothing"
