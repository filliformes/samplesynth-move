#!/bin/bash
# Host-side tests in the builder image (native gcc): self-test + regenerate
# the chain_params / ui_hierarchy in src/module.json from the DSP.
set -e
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$SCRIPT_DIR/.."
IMAGE="schwung-samplesynth-builder"
docker build -q -t "$IMAGE" -f "$SCRIPT_DIR/Dockerfile" "$ROOT" > /dev/null || { echo "docker build failed" >&2; exit 1; }
OUT=$(MSYS_NO_PATHCONV=1 docker run --rm --security-opt seccomp=unconfined "$IMAGE" bash -c "set -e && \
    SRC='tests/harness.c src/dsp/library.c src/dsp/patch.c src/dsp/arp.c' && \
    FLAGS='-O1 -g -Wall -Wno-unused-parameter -Wno-unused-function' && \
    gcc \$FLAGS -fsanitize=address,undefined -o /tmp/h_asan \$SRC -lm -lpthread && \
    setarch \$(uname -m) -R /tmp/h_asan selftest 1>&2 && \
    gcc \$FLAGS -fsanitize=thread -o /tmp/h_tsan \$SRC -lm -lpthread && \
    setarch \$(uname -m) -R /tmp/h_tsan selftest > /dev/null && \
    gcc \$FLAGS -o /tmp/h \$SRC -lm -lpthread && \
    /tmp/h dump") || { echo "tests failed" >&2; exit 1; }
mkdir -p "$ROOT/dist"
echo "$OUT" > "$ROOT/dist/params.json"
python "$SCRIPT_DIR/sync_module_json.py" "$ROOT/dist/params.json" "$ROOT/src/module.json"
