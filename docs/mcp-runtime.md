# M3.2: MCP runtime instances

## Audit and identities

The previous `internal/mcpapp/session.go` treated the configured runtime path as
process-private: a process-lifetime exclusive `owner.lock`, shared `sessions/`,
startup `RemoveAll` retention, and shared `current.tmp`/`current`. Command
transcripts and the rotating JSONL journal were below those sessions.
`internal/debug/debug.go` independently derived `debug/<token>.sock` from that
same runtime path and removed an existing endpoint before listening.
`app.close()` called `StopAll`, which could detach/signal/release target work.

There is no separate `internal/journal` directory, persisted cursor database,
on-disk FILE credential journal or shared MI process registry. FILE events use
the MCP session journal; FILE tokens use its session ID as their namespace.
Command maps, FILE notification/dedup maps, MI diagnostics and HC2 resume
credentials are in memory. Shared configuration (CLI/environment, GDB executable,
symbols, sysroot) is not copied into an instance.

These are different identities: daemon lifetime, connection, HC2 logical session,
MCP process/runtime instance, MCP client session, command token, FILE token,
GDB process and Unix endpoint. No filesystem name grants HC2 ownership.

## Layout and compatibility

```text
configured base/                     current UID, mode 0700
    .instances.lock                 short bounded startup lock only
    instances/                      mode 0700
        <128-bit random hex>/
            instance.lock           mode 0600, held until local cleanup finishes
            current -> sessions/session-s-<random>
            sessions/
                session-s-<random>/
                    session.log     JSONL; current + one previous segment
                    session.log.1
                    command-<token>.transcript
            debug/
                d-<token>.sock      mode 0600
    owner.lock, current, sessions/   legacy state, if present: untouched
```

`--runtime-dir`, `--runtime`, `LMUX_MCP_RUNTIME_DIR` and the default
`$XDG_RUNTIME_DIR/lmux/mcp` remain supported. They now designate a shared base
for this UID, not one process's private directory. Identical configurations work
concurrently without separate user-generated paths. Legacy state is neither
deleted nor adopted; an old owner lock does not prevent new instances. History
discovery changes to `instances/*/current/session.log`; there is deliberately no
new shared `current` symlink racing between processes.

The base must be absolute, owned by the effective UID and private (0700).
Existing overly broad permissions fail with diagnostics, not silent chmod.
Different UIDs must configure different private bases even though daemon HC2
listeners follow the separate multi-UID socket policy. Same-UID processes and
root are trusted; this is lifetime isolation, not a sandbox against malicious
code running as the same UID.

Startup walks components with `openat(O_DIRECTORY|O_NOFOLLOW)`, rejects traversal,
untrusted ownership and non-sticky writable ancestors, and validates lock type,
ownership, link count and permissions. Sticky shared ancestors such as `/tmp`
are allowed, but not a public base. Creation uses cryptographic randomness and
exclusive atomic `mkdirat`; an existing identity is an error. A short creation
lock has a one-second bounded wait; it never becomes a process singleton.

The instance directory remains open for its lifetime. Existing path-based
journal/GDB code uses `/proc/<MCP-pid>/fd/<directory-fd>/...`, pinning operations
to that inode even if an ancestor is renamed/replaced. The explicit PID permits
the GDB child to resolve the same endpoint. This is a Linux `/proc` dependency,
not a PID-based identity/liveness test. Directory FDs are close-on-exec.
Short anchored paths avoid the Unix socket length limit even for long configured
bases; GDB also rejects an overlong socket path rather than truncating it.
Listening no longer removes a pre-existing endpoint on collision.
Endpoint cleanup pins the bound socket's filesystem inode with a close-on-exec
`O_PATH` descriptor until one-shot cleanup. A dev/inode number snapshot alone
is insufficient on filesystems that immediately reuse unlinked inodes.
Cleanup checks socket type and identity, then closes the pin; a failed bind or
replaced path is never treated as permission to unlink somebody else's endpoint.

## Journals, cursors and retention

MCP sessions and command tokens use independent cryptographically random
128-bit suffixes; randomness failure never falls back to timestamps/PIDs.
Command lookup is process-local. Cursors contain their MCP session namespace;
foreign-instance cursors are rejected, not interpreted as local sequence numbers.
FILE request tokens retain the existing MCP session namespace plus daemon logical
owner checks. Resume credentials are never written to files or journals.

Existing transcript/journal budgets remain per session. Transcript eviction
also compacts the already-open file inode, bounding disk bytes rather than only
the in-memory visible events. Rotation touches only this instance's journal.

All instances, including graceful exits and crashes, retain their diagnostic
history. Automatic cross-instance deletion is intentionally absent: no recursive
`RemoveAll`, PID guessing or stale-socket guessing. There is a hard limit of
**64 retained instances per base** (including live instances). At that limit
startup refuses *before creating another instance*, with an explicit retention
diagnostic. This trades automated GC for conservative, bounded preservation.
Legacy directories are outside this new quota and are never automatically GC'd.

Offline archival policy: stop launchers that can create MCP processes, stop the
MCP processes for this base, exclusively lock the existing `.instances.lock`,
then exclusively/nonblockingly lock each candidate's existing `instance.lock`.
Failure to lock means **do not touch it**. Keep those locks open while moving
the inspected instance directory to a private archive outside `instances/`.
Open directories/locks without following symlinks, verify current-UID ownership
and recheck directory/lock inodes before moving; unexpected/missing lock files
require manual inspection, never PID/socket inference. Do not copy/move live
instances, unlink/recreate their lock files, or use a blanket recursive cleanup.
Archive contents are diagnostic history only, never restart/resume authority.
Archiving does not release daemon operations or operator blockers.

## Operator policy

Startup performs SESSION_OPEN/RESUME and serves MCP stdio without ACQUIRE.
`lmux_status`, command list/status/read, FILE status/wait, and local debug
capabilities/list/status/diagnostics/wait are standby-safe.

New command/FILE/debug admissions call typed `AcquireOperator` with a bounded
deadline. WAITING is returned as a readable tool error (queue position/blockers,
no mutation sent), not a disconnect or an infinite wait. Retrying admission uses
the daemon's existing one-ticket-per-session FIFO. There is no Go arbiter.
Tools that send MI commands, including evaluate, memory, threads and context
selection, are conservatively admitted; names do not prove read-only behavior.

HC2 mutations, including asynchronous RSP stdin, use `OperatorMutation` and the
generation obtained by admission. M3.3 debug transports bind the resource's
original generation, not a later app-wide cached lease; existing debug tools
validate that authority without implicit reacquire.
The daemon remains authoritative for YIELD_PENDING, BUSY, FENCED and recovery.
An independent new START cannot bypass a queued peer; owner operation controls
still pass through daemon fencing.

At tool completion MCP attempts safe `ReleaseOperator`. BUSY retains the
blocker, journals it and includes `operator_release` in successful object results.
A bounded periodic check retries only release, not mutations, when a blocker
becomes terminal. An unused FIFO grant after a completed WAITING call is likewise
voluntarily released instead of being held by an idle process. No operation is
automatically sent after a waiting call has returned. No target cleanup or
forced revoke is used to achieve handoff.

## Exit, reconnect and restart

EOF and SIGTERM/SIGINT cancel stdio serving, close this process's local GDB
listeners/bridges/MI subprocesses, attempt safe lease release, close HC2 and
journal files, and release the instance lock. They do **not** close the HC2
logical session, release target EXECs, cancel FILEs or send GDB detach/kill to
free the lease. Explicit owner-requested debug stop/detach remain separate tools.
Linux parent-death SIGKILL contains a local GDB subprocess if its MCP is killed;
it sends no target command. SIGKILL leaves its private socket directory/history
for offline inspection; it cannot remove another instance's files.

In-process HC2 reconnect reuses only the in-memory `hc2.Session`, restoring own
EXEC/FILE observation, never replaying START. Cached local operator authority
is discarded; subsequent mutations explicitly ACQUIRE and receive the daemon's
current generation. A fresh MCP process always opens a new logical session and
new runtime/MCP identities, even with the same base. It cannot adopt old tokens
or ambiguous operations from a directory.

M3.3 adds ordinary EXEC independence, atomic debug pins and quarantine; see
[debug authority](mcp-debug-authority.md). Live legacy/unclassified EXEC remains
conservative. M3.4a [administrative control](mcp-admin.md) is a separate C/OS-authorized
management path. M3.4b [foreground authority and recovery retirement](recovery-retirement.md)
allow a separately owned stream CLI without holding an MCP lease.
Local socket isolation is not parallel target-GDB authority.
