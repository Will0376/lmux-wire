# M3.3 — classified EXEC, debug pins and quarantine

## Confirmed audit findings

Both command/debug START previously used unclassified EXEC. A running cat held
the lease, but generic pins were not linked to atomic START or EXEC lifecycle.
The allocator could recycle LOST/inactive records carrying uncertainty.

The asynchronous RSP writer read `app.leaseGeneration` at send time, allowing the
abstraction to substitute a later lease into old queued bytes. `fail()` invoked
automatic detach/TERM/KILL/EXEC_RELEASE, inappropriate after fencing/ambiguity.
MI detach ignored errors and treated its own response as sufficient cleanup.

All target-bound RSP (startup, MI reads, breakpoints, continue/step and Ctrl-C)
converges on `writeTargetStdin()`. A positive host `v2_runtime_stream_write()` is
the irreversible LMUX dispatch boundary, not HC2 stdin ACK, MI response or tool
completion. Already-dispatched bytes may arrive after force. Undispatched host
bytes can be fenced. Ordered-byte transport does not promise atomic RSP packets
or rollback.

## Trust and semantic classification

HC2 remains the existing **trusted-local** API with unchanged socket/peer-cred
policy. This is not a sandbox against malicious/full-access clients, same-UID
code, or separate legacy text management. A trusted client can lie about intent.

- `command_start`: ORDINARY; RUNNING alone does not pin the operator.
- `debug_start`: DEBUG_CRITICAL; atomic managed pin.
- Old EXEC_START/unknown clients: UNCLASSIFIED; conservative live blocker.

There is no executable/argv/substring/RSP-content inference, arbitrary post-hoc
`safe=true`, public UNPIN, force or quarantine clear. Classified admission needs
an authenticated logical owner, explicit operator opt-in and current generation.
Generic C classification/unpin hooks cannot relabel/unpin managed debug records.

## Atomic pin and authoritative lifetime

The bounded EXEC record and pin are registered before preparing the first target
START dispatch. Identity includes authenticated logical owner, original lease
generation, monotonic daemon ref, random 128-bit owner-scoped correlation token,
and target incarnation/exec ID when known. Ref exhaustion refuses allocation,
never wraps. Pin exhaustion rejects before target effects.

Capacities remain: 8 connections, 16 sessions/pins, **4 global EXEC slots**.
Unresolved critical/recovery records cannot be evicted. Local debug diagnostics
are bounded to 16 history plus target capacity.

```text
STARTING -> ACTIVE -> CLEANUP_PENDING -> RESOLVED
     \          \           \
      +----------+-----------+-------> QUARANTINED -> RESOLVED
```

STARTING exists before irreversible START dispatch, including without exec ID.
A correlated START reply binds the target execution. Definitive pre-dispatch
failure discards only its temporary pin. CLEANUP_PENDING is owner intent, not
unpin. Force/stale authority, ambiguous dispatch, bridge/MI failure or remote
transport discontinuity quarantine unresolved resources without target cleanup.

RESOLVED requires authoritative terminal process evidence (or authoritative
absence of a known exec ID in the same incarnation), no unresolved control
ambiguity, and settlement of the relevant active/retiring control lane.
Correlated control replies settle their own ambiguity. Resolution matches
owner/ref/original generation and is idempotent. Local MI/socket death, HC2 EOF,
timers, quiet RSP, controller changes and worker replacement are insufficient.
A new worker never erases unknown critical START outcome.

## Generation-aware bridge and cleanup

Each debug context binds immutable authority at START. RSP sends never borrow
later `app.leaseGeneration`, never ACQUIRE, never change generation and never
replay ambiguous START/chunks. Every send uses daemon generation fencing; the
daemon rechecks captured authority at actual stdin pumping.

All async packets and raw Ctrl-C use this boundary. While a peer waits or global
recovery is required, new MI calls are denied except narrow owned stop/detach. Already-
admitted same-generation traffic may finish. Cleanup intent does not authorize
arbitrary MI calls as cleanup; the daemon does not parse RSP.

Force purges undispatched host stdin with partial-delivery diagnostics. No
synthetic EOF/Ctrl-C/new packet/detach/target kill is inserted. Go stops forwarding
and closes local plumbing. A failed MI context without correlated result is not
rollback and quarantines the context. HC2 event callbacks never synchronously
wait on their own reader; bounded owner-scoped quarantine updates only tighten
state and cannot clear a later resource.

`debug_detach` requires successful MI detach **and** terminal remote debug EXEC.
MI success alone is insufficient. `debug_stop` is an explicit owner's TERM,
then bounded KILL escalation if needed, followed by terminal observation. Neither
is automatic handoff cleanup. Missing evidence yields RECOVERY_REQUIRED. No
EXEC_RELEASE is used as terminal proof; resolved history may remain retained.

## Disconnect, death and recovery

Temporary idle HC2 loss can authenticated-resume the same logical owner and
unchanged lease. Detached pins advertise recovery/OWNER_GONE; authenticated
same-lease attachment clears only this transient condition. Read-only observation
can retry after reconnect; ambiguous mutations cannot. Lost ACK for an in-flight
RSP mutation is not idle recovery. Force/remote discontinuity cannot be repaired
by reacquire or assigning old bytes a new generation.

Quarantined contexts may resolve after the daemon subsequently confirms terminal
EXEC and control settlement. There is no general clear operation. Unknown START
without exec ID or LOST old-worker resource without terminal evidence remains
blocked until authoritative resolution or separately authorized retirement below.

MCP EOF/SIGTERM/SIGKILL preserve M3.2 local-only shutdown. Parent-death termination
of local GDB is not remote cleanup. **Closing local GDB/RSP can itself affect a
remote debugger/inferior**: no intentional detach/kill does not prove that the
target is unchanged. New MCP processes cannot adopt prior credentials or debug
contexts by token/ref/socket. FILE/ordinary ownership remains independent.

M3.4a adds separately OS-authorized administrative revoke and read-only recovery
diagnostics, not force-clear: see [administrative contract](mcp-admin.md).
M3.4b adds [bounded recovery retirement](recovery-retirement.md):
separately revoke authority, settle local control dependencies, then acknowledge
the exact resource. Evidence remains UNKNOWN in the immutable retired ledger;
the old context/token is permanently fenced, never transferred to another MCP.
Independent foreground admissions obey the same critical/recovery gates.
Target EXEC, FILE, RSP/MI, LMUX/2 and OUTER protocols remain unchanged.
