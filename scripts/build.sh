#!/bin/bash
# SampleSynth: ARM64 cross-compile via Docker. Uses the create + cp pattern
# (Windows-safe) with an explicit exit-code check, because `set -e` does not
# propagate docker failures on Git Bash and a stale dsp.so would ship silently.
set -e

MODULE_ID="samplesynth"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$SCRIPT_DIR/.."
IMAGE="schwung-samplesynth-builder"

if ! docker build -t "$IMAGE" -f "$SCRIPT_DIR/Dockerfile" "$ROOT"; then
    echo "ERROR: docker build failed (is Docker Desktop running?)" >&2
    exit 1
fi

CONTAINER=$(MSYS_NO_PATHCONV=1 docker create "$IMAGE" \
  bash -c "set -e && \
    mkdir -p /build/dist/$MODULE_ID && \
    cp /build/src/module.json /build/dist/$MODULE_ID/ && \
    cp /build/src/help.json   /build/dist/$MODULE_ID/ && \
    aarch64-linux-gnu-gcc \
      -O3 -shared -fPIC -ffast-math \
      -march=armv8-a -mtune=cortex-a72 \
      -Wall -Wno-unused-parameter \
      -I /build/src/dsp \
      -o /build/dist/$MODULE_ID/dsp.so \
      /build/src/dsp/samplesynth.c \
      /build/src/dsp/library.c \
      /build/src/dsp/patch.c \
      /build/src/dsp/arp.c \
      -lm -lpthread && \
    cd /build/dist && tar -czf /build/dist/$MODULE_ID-module.tar.gz $MODULE_ID/")

if [ -z "$CONTAINER" ]; then
    echo "ERROR: docker create failed (no container id returned)" >&2
    exit 1
fi

docker start -a "$CONTAINER"

EXIT_CODE=$(docker inspect "$CONTAINER" --format='{{.State.ExitCode}}')
if [ "$EXIT_CODE" != "0" ]; then
    echo "ERROR: compile failed inside container (exit $EXIT_CODE)" >&2
    docker rm "$CONTAINER" > /dev/null
    exit 1
fi

mkdir -p "$ROOT/dist/$MODULE_ID"
docker cp "$CONTAINER:/build/dist/$MODULE_ID/dsp.so"        "$ROOT/dist/$MODULE_ID/dsp.so"
docker cp "$CONTAINER:/build/dist/$MODULE_ID-module.tar.gz" "$ROOT/dist/$MODULE_ID-module.tar.gz"
docker rm "$CONTAINER" > /dev/null

cp "$ROOT/src/module.json" "$ROOT/dist/$MODULE_ID/"
cp "$ROOT/src/help.json"   "$ROOT/dist/$MODULE_ID/"

echo "Built  : dist/$MODULE_ID/dsp.so"
echo "Archive: dist/$MODULE_ID-module.tar.gz"
