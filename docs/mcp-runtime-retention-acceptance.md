# MCP runtime retention auto-archive acceptance

Date: 2026-12-21. Branch: `fix/mcp-stdout-operator`.
Baseline: `24c256a` (existing stdout/operator fixes preserved).

## Result and design

Startup at the 64-instance limit now archives inactive instances instead of
refusing solely because completed/crashed runtimes occupy the window. It holds
the shared `.instances.lock`, attempts exclusive nonblocking locks on existing
candidate `instance.lock` files, and retains each acquired lock through the
atomic rename. Busy instances and their history remain untouched.

Archival is threshold-only, not proactive: ordinary starts preserve the existing
window; a full window triggers at most 64 candidate inspections. This keeps the
common path unchanged and bounds work under the shared creation lock. All
inactive candidates in that batch move, not just enough to free one slot.

Destination: `archive/<UTC timestamp>-<128-bit random suffix>/<instance-id>`,
outside `instances/` and its quota. Directory traversal uses pinned directory
FDs and `NOFOLLOW`; current-UID ownership, inode type, permissions and lock link
count are checked, and names are rechecked against pinned inodes before moving.
`renameat2(RENAME_NOREPLACE)` preserves history/lock inodes without copying or
overwriting. Candidate contents, including diagnostic symlinks, are opaque.

No automatic deletion, archive age/size limit, PID/socket liveness inference,
daemon mutation or restart/resume adoption is introduced. Archive disk usage
can grow; deletion would require a separately approved policy/opt-in. Legacy
state outside `instances/` is neither moved nor removed.

Unsafe or missing locks/paths fail with an explicit manual-inspection diagnostic.
Successful earlier moves remain archived if a later candidate fails; an empty
batch may remain after a failed move. Below-threshold retries do not scan that
remaining history. All-busy or still-overfilled windows retain the explicit
retention-limit error. See [runtime policy](mcp-runtime.md#journals-cursors-and-retention)
for the complete behavior and manual offline archival procedure.

## Diff report

- `internal/mcpapp/instance.go`: invoke bounded archival at the retention limit,
  recount before creation, revalidate the creation lock, update diagnostics.
- `internal/mcpapp/archive.go`: isolated archival/path validation implementation.
- `internal/mcpapp/archive_process_test.go`: real subprocess managers and lifetime
  locks, complete/repeated windows, simultaneous starts, all-live refusal.
- `internal/mcpapp/archive_test.go`: hostile paths, missing/unsafe locks, inode
  replacement, bounded overfill, partial failure, opaque-history preservation.
- `cmd/lmux-mcp/archive_process_test.go`: real MCP executable startup, preserved
  live journal, repeated startup and hostile-path stderr/protocol boundaries.
- `docs/mcp-runtime.md`: actual retention behavior, archive layout and limits.
- This file: design, test evidence, scope and owner handoff.

No existing stdout/operator implementation was edited. No daemon/C source,
Makefile or `VERSION` change. No commits or staging.

## Tests and results

All commands use the Makefile convention `GOCACHE=$PWD/build/host/go-cache`.
PASS:

- `make go-test` (`go test ./...`), all five Go packages.
- `GORACE=halt_on_error=1 go test -race ./...`, all five Go packages.
- `go vet ./...`, no diagnostics.
- Native real-MCP process selection:
  `LMUX_MCP_IT=1 LMUX_MCP_IT_BINARY=/tmp/opencode/lmux-mcp-retention go test ./cmd/lmux-mcp -run '^TestMCPProcess(RuntimeArchive|ArchiveHostileRuntime)$' -count=1 -v`.
- Race-built MCP executable **and** race-built test executable:
  the same process selection with `go test -race`, `-count=5` and
  `LMUX_MCP_IT_BINARY=/tmp/opencode/lmux-mcp-retention-race`.
- Race stress, `-count=10`, selecting `TestRuntimeArchive` cases
  `LiveAndParallelStarts`, `FullWindowAndRepeat`, `AllLiveStillLimited`,
  `HostilePaths`, `PartialFailureRetainsMoves`, `BoundedOverfilledWindow`.
- `git diff --check`; changed Go files are gofmt-clean.

Coverage includes:

- Full dead window frees capacity; rename preserves original directory inodes.
- A helper process holds a live instance lock; its lock and journal survive.
- Two processes wait on the same held `.instances.lock`, then both start.
- Symlink directory/lock/archive attacks, hardlinked/missing/public locks,
  wrong inode types, FIFO locks and replaced directory/lock names are rejected.
- Repeat below threshold leaves the archive unchanged; a second full window
  creates another batch without overwriting earlier history.
- Archived entries and legacy state do not consume the instance quota.
- All-live retention still refuses; no archive is created unnecessarily.
- Overfilled windows scan at most 64 candidates; partial failure retains moves.
- Opaque symlinks retain their targets without target mutation; `instance.lock`
  retains its original inode, rather than being unlinked/recreated.
- Real MCP unsafe startup writes diagnostics only to stderr, not stdout.

Evidence on this machine:

- `/tmp/opencode/lmux-retention-go-test.log`
- `/tmp/opencode/lmux-retention-race.log`
- `/tmp/opencode/lmux-retention-vet.log`
- `/tmp/opencode/lmux-retention-process-race.log`
- `/tmp/opencode/lmux-retention-stress-race.log`
- `/tmp/opencode/lmux-retention.diff` (includes new/untracked files)

The normal whole-module commands skip daemon-dependent tests gated by
`LMUX_MCP_IT`; the new real-MCP process cases were run explicitly, offline,
with a private nonexistent control socket. No production daemon, socket,
runtime directory or hardware was accessed. Test binaries were built only in
`/tmp/opencode`; no production binary was replaced.

## Owner handoff

Review the unstaged diff, then instruct the separate integration agent to
transfer the changes and build/deploy the MCP executable through the normal
workflow. No production installation/restart was performed here. Existing
manually archived history stays where the owner put it. Monitor archive disk
usage and handle any unsafe/incomplete runtime state with the documented manual
procedure; automatic history deletion remains outside this change.
