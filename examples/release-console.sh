#!/bin/sh
set -eu
: "${LMUX_UART_TTY:?Set LMUX_UART_TTY to the host rescue UART device}"
# Explicit emergency escape, not a carrier switch. Use only after coordinating
# exclusive host UART ownership; this does not stop any competing reader.
printf '%s\r\n' '~LMUX CONSOLE' > "$LMUX_UART_TTY"
