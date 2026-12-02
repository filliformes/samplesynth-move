#!/bin/bash
# Host-side tests in the builder image (native gcc): self-test + regenerate
# the chain_params / ui_hierarchy in src/module.json from the DSP.
set -e
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$SCRIPT_DIR/.."
IMAGE="schwung-samplesynth-builder"
docker build -q -t "$IMAGE" -f "$SCRIPT_DIR/Dockerfile" "$ROOT" > /dev/null || { echo "docker build failed" >&2; exit 1; }
OUT=$(MSYS_NO_PATHCONV=1 docker run --rm "$IMAGE" bash -c "set -e && \
    gcc -O1 -Wall -Wno-unused-parameter -Wno-unused-function -o /tmp/h tests/harness.c -lm && \
    /tmp/h selftest 1>&2 && /tmp/h dump") || { echo "tests failed" >&2; exit 1; }
mkdir -p "$ROOT/dist"
echo "$OUT" > "$ROOT/dist/params.json"
python "$SCRIPT_DIR/sync_module_json.py" "$ROOT/dist/params.json" "$ROOT/src/module.json"
