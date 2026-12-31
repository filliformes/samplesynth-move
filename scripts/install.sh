#!/bin/bash
# Fast deploy of the module only (dsp.so + module.json + help.json).
# The sample library is pushed separately with scripts/push_library.sh.
# Run this from your COMPUTER, not on the Move.
set -e
MODULE_ID="samplesynth"
MOVE_HOST="${MOVE_HOST:-move.local}"
DEST_BASE="${DEST_BASE:-/data/UserData/schwung/modules/sound_generators}"
DEST="$DEST_BASE/$MODULE_ID"

if [ -e /dev/ablspi0.0 ]; then
    echo "ERROR: run this on your computer, not on the Move." >&2
    exit 1
fi

if [ ! -f "dist/$MODULE_ID/dsp.so" ]; then
    echo "ERROR: dist/$MODULE_ID/dsp.so not found. Run ./scripts/build.sh first." >&2
    exit 1
fi

echo "Installing $MODULE_ID to $MOVE_HOST..."
ssh ableton@$MOVE_HOST "mkdir -p $DEST /data/UserData/schwung/samplesynth/library"
scp "dist/$MODULE_ID/dsp.so" "dist/$MODULE_ID/module.json" "dist/$MODULE_ID/help.json" "ableton@$MOVE_HOST:$DEST/"
ssh ableton@$MOVE_HOST "chmod +x $DEST/dsp.so && chown -R ableton:users $DEST"

LOCAL_MD5=$(md5sum "dist/$MODULE_ID/dsp.so" | cut -d' ' -f1)
REMOTE_MD5=$(ssh ableton@$MOVE_HOST "md5sum $DEST/dsp.so" | cut -d' ' -f1)
if [ "$LOCAL_MD5" != "$REMOTE_MD5" ]; then
    echo "ERROR: md5 mismatch after copy (local $LOCAL_MD5, remote $REMOTE_MD5)" >&2
    exit 1
fi
echo "Verified: dsp.so on Move matches local build ($LOCAL_MD5)."
echo ""
echo "Power-cycle the Move if module.json changed (it is cached at startup)."
