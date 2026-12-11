#!/bin/sh
set -eu

SCRIPT_DIR=$(CDPATH= cd "$(dirname "$0")" && pwd -P)
DISPATCHER=${LMUX_DISPATCHER:-"$SCRIPT_DIR/../build/target/lmux-uart-dispatch"}
: "${LMUX_UART_TTY:?Set LMUX_UART_TTY to the prepared sole-reader console TTY}"
IPC=${LMUX_DISPATCH_SOCKET:-/tmp/lmux-uart.sock}

# Arguments, if supplied, are an explicit absolute console program and its
# arguments, e.g. /sbin/getty -L console 115200 vt100 (platform-specific).
# With no program, active loss returns to idle instead of launching a console.
set -- "$@"
if [ "$#" -gt 0 ]; then
    set -- --console-exec "$@"
fi
exec "$DISPATCHER" --tty "$LMUX_UART_TTY" --ipc-listen "$IPC" "$@"
