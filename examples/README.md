# Reference launchers

These tracked POSIX-shell examples are starting points, not installation or
service-management scripts. `scripts/` contains project tooling;
`user-scripts/` is ignored machine-local configuration. No launcher kills other
processes, removes sockets, edits init configuration, changes USB roles, deploys
binaries or restarts an existing supervisor.

Copy and edit without overwriting existing local scripts:

```sh
mkdir -p user-scripts
cp -i examples/start-host.sh user-scripts/start-host.sh
$EDITOR user-scripts/start-host.sh
```

Binary defaults resolve relative to the script directory, so copies in
`user-scripts/` still find `../build/`. Elsewhere, set `LMUXD`, `LMUX`, or
`LMUX_DISPATCHER` explicitly. The `/dev/ttyACM0` host and `/dev/ttyGS0` target
defaults are USB-serial platform examples, not discovery or portable device
names. Launchers run in the foreground with `exec`; arrange permissions,
logging and persistence separately.

## Host: `start-host.sh`

Build host tools first. Prepare a writable `LMUX_RUNDIR` (default `/run/lmux`)
and permission to open `LMUX_CARRIER`. Socket access defaults to the launching
user (`umask 077`); do not run another daemon against the same socket paths.
Clients must use matching socket options when overriding the run directory.

The recommended set is `console1`, `console2`, `gdb`, `rpc`, `files` and the
automatically registered internal `__exec`: six of the eight available service
and desired-service slots. RPC uses the existing `unix-rendezvous` factory:

```sh
--unix rpc:/run/lmux/rpc.sock:/tmp/lmux-rpc.sock
```

It does not occupy the HC2 structured-control client slot. Host and target
applications connect to their respective sockets; LMUX neither starts the RPC
helper nor defines its framing or session recovery. Remove the `--unix rpc:...`
line from your local copy if not needed. See [the main README](../README.md#unix-rendezvous).

Optional dedicated rescue UART on the host:

```sh
LMUX_STANDBY_CARRIER=rescue=/dev/ttyUSB0 ./examples/start-host.sh
```

This is a platform-specific device example; adjust baud/flow control through
`LMUX_STANDBY_BAUD` and `LMUX_STANDBY_RTSCTS=1`.

## Target: `start-target.sh`

Set `LMUXD` to the installed target binary when not using the repository layout.
The supervisor runs independently from the host and UART dispatcher. Device
availability is handled by its reopen loop. The external service manager owns
supervisor persistence; do not start a second instance.

For a prepared shared-console rescue endpoint:

```sh
LMUXD=/path/to/lmuxd LMUX_STANDBY_DISPATCH=rescue=/tmp/lmux-uart.sock \
  ./examples/start-target.sh
```

Alternatively use `LMUX_STANDBY_CARRIER=rescue=/path/to/dedicated/tty` for a
dedicated raw UART. These two options are mutually exclusive. Logical carrier
names must match the host.

The root `lmux-start-target.sh` remains a compatibility deployment entrypoint:
existing instructions copy it next to target `lmuxd`, which it finds by default.
New repository-local configurations should use the examples above.

## Target UART: `start-uart-dispatcher.sh`

Set `LMUX_UART_TTY` explicitly and optionally `LMUX_DISPATCH_SOCKET` (default
`/tmp/lmux-uart.sock`). Match that socket in the supervisor's `--standby-dispatch`.
Pass an absolute console program and its arguments only after validating the
platform's getty/session setup. With no arguments, no console program is started.

This must be the sole userspace RX owner of the prepared TTY. It does not stop
getty or configure a controlling terminal for you. See the
[shared-console deployment guide](../docs/uart-dispatcher.md#shared-console-dirty-deployment)
before running it; init configuration and dispatcher respawn remain platform
responsibilities.

## Manual actions

- `switch-primary.sh`: request the named primary carrier (`LMUX_CARRIER_NAME`).
- `switch-rescue-dirty.sh`: request `LMUX_RESCUE_NAME` (default `rescue`) in
  DIRTY mode. Requires the prepared dispatcher topology, not merely a raw UART.
- `release-console.sh`: write the emergency `~LMUX CONSOLE` escape to the
  explicitly configured host `LMUX_UART_TTY`. Coordinate exclusive UART access
  first. This intentionally abandons the active DIRTY session and is not normal
  carrier switching.

The switch scripts use the normal `lmux` control-socket default; configure a
local copy if your control socket is elsewhere. See
[UART carrier operations](../docs/uart-carrier.md) for lifecycle and recovery.
