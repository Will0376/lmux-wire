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
    archive/                        current UID, mode 0700; outside instance quota
        <UTC timestamp>-<random>/   mode 0700; one archival batch
            <instance-id>/          original directory, atomically renamed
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
lock has a one-second bounded wait; it never becomes a process singleton. It
serializes retention checks, any archival, and creation/locking of the new
instance. Candidate instance locks are always attempted without waiting.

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
**64 instances in `instances/` per base** (including live instances). Below this
limit startup preserves the window unchanged and creates a fresh instance.

At or above the limit, startup automatically archives inactive instances while
holding the exclusive `.instances.lock`. It inspects at most **64 candidates**
from a bounded directory read (sorted by name within that batch), opening each
directory with `O_DIRECTORY|O_NOFOLLOW` and its **existing** `instance.lock` with
`O_NOFOLLOW|O_NONBLOCK`, without creating or recreating the lock. The candidate
directory must belong to the current UID with mode 0700; the lock must be a
current-UID regular file with mode 0600 and exactly one link. An exclusive,
nonblocking `flock` is the **only** inactivity test. A busy lock is skipped with
the entire instance left in place. Other lock errors, missing/unexpected locks,
unsafe paths or permissions fail startup with an explicit archival diagnostic
requiring manual inspection; they never trigger PID/socket inference.

For each successfully locked candidate, startup keeps the lock open through an
atomic `renameat2(RENAME_NOREPLACE)` into
`archive/<UTC timestamp>-<128-bit random suffix>/<instance-id>`. The archive and
batch are opened relative to pinned directory FDs with `O_DIRECTORY|O_NOFOLLOW`,
must be current-UID owned and mode 0700, and are created lazily only when there
is an inactive candidate. Existing archive directories with unsafe permissions
are rejected, never silently chmodded. Immediately before moving, directory and
lock names are rechecked against the pinned inodes, including type, ownership,
permissions and link count; archive/batch names are likewise rechecked. No
candidate contents or symlink targets inside it are traversed. A destination
collision, cross-filesystem move or unsupported atomic rename fails explicitly;
there is no copy or overwrite fallback.

After the bounded pass startup recounts `instances/` before creating a fresh
instance. If the window remains full (for example, all 64 locks are busy), it
refuses with `runtime retention limit (64 instances): no room after bounded
inactive archival`, stating that locked instances were skipped and manual
inspection is required. A base populated externally beyond the supported bound
can likewise need manual archival; startup does not perform an unbounded scan.
If a pass fails after some successful moves, those moves remain in the archive;
the error explicitly says earlier moves were retained. An empty batch can also
remain after a failed move. Retrying never adopts or rewrites archived history;
below the limit it performs no archival at all. Startup errors go to stderr and
do not add output to the MCP protocol stream.

This threshold-only policy avoids archival work on ordinary starts while
reclaiming a full inactive window in one bounded pass. Archives are **outside
the quota**, never read for restart/resume, and have no automatic size/age limit
or deletion policy: diagnostic storage can grow and remains the owner's storage
management responsibility. Any future automatic deletion requires a separate
explicit policy/opt-in. Legacy directories are also outside this quota and are
never moved, adopted or removed by automatic archival.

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
The automatic threshold pass implements the same locking/path checks while
launchers are running; the shared creation lock serializes cooperating starts,
and live instances retain their lifetime locks. Offline archival remains the
manual recovery procedure for unsafe/incomplete state or an overfilled window.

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
for inspection or later inactive archival; it cannot remove another instance's files.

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
