#!/bin/bash
# Push a SampleSynth library (made by tools/sfm_import.py) to the Move.
#
#   bash scripts/push_library.sh <out_dir> [Synth ...]
#
# Only patches that are new or changed are sent (compared by patch.json md5), as
# a tar stream over ssh (no rsync needed). index.json goes last, atomically, so
# the plugin never sees an index that points at folders still being copied.
# Refuses to run if the Move would be left with less than 2 GB free.
set -e
OUT="${1:?usage: push_library.sh <out_dir> [Synth ...]}"
shift || true
MOVE_HOST="${MOVE_HOST:-move.local}"
DEST="/data/UserData/schwung/samplesynth"
MIN_FREE_KB=$((2 * 1024 * 1024))

[ -f "$OUT/index.json" ] || { echo "ERROR: $OUT/index.json not found (run tools/sfm_import.py first)" >&2; exit 1; }
[ -e /dev/ablspi0.0 ] && { echo "ERROR: run this on your computer, not on the Move." >&2; exit 1; }

SYNTHS=("$@")
if [ ${#SYNTHS[@]} -eq 0 ]; then
    mapfile -t SYNTHS < <(cd "$OUT/library" && ls -1)
fi

ssh ableton@$MOVE_HOST "mkdir -p '$DEST/library'"
REMOTE=$(ssh ableton@$MOVE_HOST "cd '$DEST/library' && find . -name patch.json -exec md5sum {} + 2>/dev/null" || true)

# Collect changed patch folders.
LIST=$(mktemp)
NEED_KB=0
for S in "${SYNTHS[@]}"; do
    [ -d "$OUT/library/$S" ] || { echo "WARN: no synth '$S' in $OUT/library" >&2; continue; }
    while IFS= read -r -d '' PJ; do
        REL="./${PJ#$OUT/library/}"
        SUM=$(md5sum "$PJ" | cut -d' ' -f1)
        if ! grep -qF "$SUM  $REL" <<< "$REMOTE"; then
            D=$(dirname "${PJ#$OUT/library/}")
            echo "$D" >> "$LIST"
            NEED_KB=$((NEED_KB + $(du -sk "$OUT/library/$D" | cut -f1)))
        fi
    done < <(find "$OUT/library/$S" -name patch.json -print0)
done

N=$(wc -l < "$LIST" | tr -d ' ')
if [ "$N" = "0" ]; then
    echo "Library on the Move is already up to date."
else
    FREE_KB=$(ssh ableton@$MOVE_HOST "df -Pk /data | awk 'NR==2{print \$4}'")
    echo "Sending $N patch folder(s), $((NEED_KB / 1024)) MB. Free on Move: $((FREE_KB / 1024)) MB."
    if [ $((FREE_KB - NEED_KB)) -lt $MIN_FREE_KB ]; then
        echo "ERROR: not enough space (would leave under 2 GB free). Use the lite tier for some synths or push fewer synths." >&2
        rm -f "$LIST"; exit 1
    fi
    # Remove stale copies of the changed folders first (e.g. full -> lite re-import).
    RMCMD=""
    while IFS= read -r D; do
        Q=${D//\'/\'\\\'\'}             # escape single quotes (patch names like Bard'sTale)
        RMCMD+="rm -rf '$DEST/library/$Q'; "
    done < "$LIST"
    ssh ableton@$MOVE_HOST "$RMCMD"
    tar -C "$OUT/library" -cf - -T "$LIST" | ssh ableton@$MOVE_HOST "tar -C '$DEST/library' -xf -"
fi
rm -f "$LIST"

scp -q "$OUT/index.json" "ableton@$MOVE_HOST:$DEST/index.json.tmp"
ssh ableton@$MOVE_HOST "mv '$DEST/index.json.tmp' '$DEST/index.json' && chown -R ableton:users '$DEST' 2>/dev/null || true"
echo "Done. In SampleSynth, Settings > Rescan (or reload the module) to see new patches."
