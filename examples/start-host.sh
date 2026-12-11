#!/bin/sh
set -eu

SCRIPT_DIR=$(CDPATH= cd "$(dirname "$0")" && pwd -P)
LMUXD=${LMUXD:-"$SCRIPT_DIR/../build/host/lmuxd"}
# USB serial platform example; override for your hardware.
CARRIER=${LMUX_CARRIER:-/dev/ttyACM0}
CARRIER_NAME=${LMUX_CARRIER_NAME:-primary}
STANDBY_CARRIER=${LMUX_STANDBY_CARRIER:-}
STANDBY_BAUD=${LMUX_STANDBY_BAUD:-115200}
STANDBY_RTSCTS=${LMUX_STANDBY_RTSCTS:-0}
RUNDIR=${LMUX_RUNDIR:-/run/lmux}

if [ ! -x "$LMUXD" ]; then
    echo "Build host tools first or set LMUXD=/path/to/lmuxd" >&2
    exit 1
fi

# No sudo, process killing, socket removal or backgrounding.
# Prepare this directory and its permissions before launching.
if [ ! -d "$RUNDIR" ] || [ ! -w "$RUNDIR" ]; then
    echo "Prepare a writable LMUX_RUNDIR first: $RUNDIR" >&2
    exit 1
fi
umask 077
set -- --role host --outer --carrier "$CARRIER" --carrier-name "$CARRIER_NAME"
if [ -n "$STANDBY_CARRIER" ]; then
    set -- "$@" --standby-carrier "$STANDBY_CARRIER" \
        --standby-baud "$STANDBY_BAUD"
    if [ "$STANDBY_RTSCTS" = 1 ]; then
        set -- "$@" --standby-rtscts
    fi
fi

exec "$LMUXD" "$@" \
    --control "$RUNDIR/control.sock" \
    --structured-control "$RUNDIR/control-v2.sock" \
    --pty "console1:$RUNDIR/console1.sock:/bin/sh" \
    --pty "console2:$RUNDIR/console2.sock:/bin/sh" \
    --unix "gdb:$RUNDIR/gdb.sock:/tmp/lmux-gdb.sock" \
    --unix "rpc:$RUNDIR/rpc.sock:/tmp/lmux-rpc.sock" \
    --file "files:$RUNDIR/file.sock" \
    --verbose
