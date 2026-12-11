#!/bin/sh
set -eu
SCRIPT_DIR=$(CDPATH= cd "$(dirname "$0")" && pwd -P)
LMUX=${LMUX:-"$SCRIPT_DIR/../build/host/lmux"}
exec "$LMUX" carrier switch "${LMUX_CARRIER_NAME:-primary}"
