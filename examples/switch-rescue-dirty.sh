#!/bin/sh
set -eu
SCRIPT_DIR=$(CDPATH= cd "$(dirname "$0")" && pwd -P)
LMUX=${LMUX:-"$SCRIPT_DIR/../build/host/lmux"}
# Requires a prepared target dispatcher and matching named host endpoint.
exec "$LMUX" carrier switch "${LMUX_RESCUE_NAME:-rescue}" --mode dirty
