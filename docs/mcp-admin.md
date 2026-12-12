# M3.4 — administrative operator control and recovery retirement

## Authority audit and privilege model

HC2 HELLO, authenticated sessions, leases and EXEC/FILE ownership are separate.
Session IDs, generations and debug tokens are not OS administrator credentials.
Legacy trusted-local commands remain outside structured operator exclusion,
including their existing target controls and BUSY rules. This is not device-global
exclusion or a hostile-local-client sandbox.

The C host adds a **local management extension** at `<legacy-control-path>.mcp`
(default `/run/lmux/control.sock.mcp`). It is independent of the legacy request fd:
boot/deploy/legacy EXEC and offline carrier do not prevent diagnostics. No new HC2
opcode, TCP listener, Go broker or target protocol is added.

The extension socket has mode **0666 for diagnostic access**. Socket access is
**not** mutation authority: every non-read-only request checks Linux `SO_PEERCRED`
on its live accepted fd. Only UID 0 or the daemon's effective UID passes. A root
daemon requires root; a non-root daemon is administratively owned by its own UID
(all code as that UID is trusted). No group, role, numeric session, lease, fd slot
or supplied UID/GID grants access. Missing peer credentials fail closed.
CLI never invokes sudo. Existing sockets and permissions are unchanged.

As with existing management, configure the socket below a trusted directory.
The `.mcp` suffix must fit the Unix pathname limit; creation failure fails host
control startup. It is created only when legacy control is enabled.

## CLI and exit contract

```sh
lmux mcp status
lmux mcp unlock
lmux mcp unlock --force
lmux mcp recovery list
lmux mcp recovery show EPOCH:REF
lmux mcp recovery acknowledge EPOCH:REF --force
```

Each accepts trailing `--control LEGACY_SOCKET`; CLI appends `.mcp`.
Commands connect directly to C lmuxd, not MCP and not journals.

- Exit **0**: complete successful diagnostic/action reply. Successful force can
  still report RECOVERY_REQUIRED: revocation succeeded, recovery did not.
- Exit **1**: daemon ERR or connection/I/O failure, including empty reply.
- Exit **2**: CLI usage/invalid arguments; nothing sent.
- Errors preserve UNAUTHORIZED, BUSY, NOT_FOUND, BAD_REQUEST, RESOURCE_LIMIT,
  RECOVERY_REQUIRED. An unavailable endpoint prints NOT_CONNECTED. Old-generation
  HC2 mutations still return FENCED.
- No JSON option. All u64 values are lossless decimal text.

## Management framing and bounded snapshot

One ASCII request line and one textual reply per connection, closed after reply:
`STATUS`, `UNLOCK`, `UNLOCK FORCE`, `RECOVERY LIST`, `RECOVERY SHOW EPOCH:REF`.
`RECOVERY ACKNOWLEDGE EPOCH:REF` is separately authorized; CLI requires `--force`.
NULs, trailing commands, overlong/unknown requests are rejected. No target data
or binary HC2 framing is accepted on this management extension.
Normal complete replies terminate with `END MCP`; CLI rejects an incomplete
successful reply. A lost action response is not proof of no side effects: inspect
status instead of blindly replaying force.

The daemon serializes one response in **one event-loop callback**. Status never
acquires/releases authority or invokes target operations. It includes:

- FREE/OWNED/YIELD_PENDING/RECOVERY_REQUIRED, epoch, generation, diagnostic owner
  session, attached/detached/none, waiter count and ordered positions, guards,
  pending FIFO admission opportunity, generation exhaustion.
- Named blocker mask: admission guard, active/uncertain control, retirement,
  queued control, accepted stdin/EOF, unclassified execution, pins, exhaustion.
- Retained ordinary EXEC count, unresolved unclassified count, critical pin and
  quarantine counts; known worker incarnation.
- Active control ref/owner/generation/dispatched bytes/ambiguity, queue length,
  retiring stream, uncertain owner/incarnation.
- Every pin's diagnostic owner/original generation/ref/recovery state.
- Every retained EXEC's identity `epoch:monotonic_ref`, owner, original generation,
  incarnation and EXEC ID, classification, debug state, reason mask and names,
  recovery/terminal/ambiguity/lost flags, UNRESOLVED versus TERMINAL remote outcome.
- Retired recovery identities, ADMIN_OVERRIDE_UNRESOLVED, acknowledgement state,
  UNKNOWN outcome, original owner/generation/incarnation, START dispatch evidence,
  retirement reason and `admission_effect=none`.

`recovery list` selects critical/recovery/ambiguous EXEC records while retaining
global blockers/pins. `show` requires exact current epoch/ref, not bare ref/slot;
stale/unknown identities return NOT_FOUND. Identifiers grant no resource control.

Capacities: four administrative connections, 255 request bytes, 16 KiB reply per
connection, five-second lifetime; existing four EXEC and sixteen pin/session/
waiter limits. The retired ledger adds sixteen compact immutable records, not
active EXEC slots. RX/TX are nonblocking, one bounded receive/send per callback;
slow/incomplete peers cannot block the loop or displace existing peers.
Capacity exhaustion has an explicit error. Overflow replaces the whole snapshot
with ERR RESOURCE_LIMIT and `truncated=yes`; successful snapshots say
`truncated=no` with capacities. No resume credentials, debug correlation tokens,
stdin/RSP data, or journal content is included.

## Safe unlock and forced revoke

Safe unlock refuses BUSY without changing authority if global recovery or
current-owner blockers exist. Unlike voluntary RELEASE it cannot abandon another
session's one-admission opportunity. It uses the same relinquish/grant transitions,
serialized in the event loop. FREE/unblocked is harmless without generation/FIFO
mutation. Resource ownership and target processes are untouched.

Force calls the unchanged M3.1 primitive at the event-loop boundary; active
callback guards still refuse BUSY. The old owner is FENCED, generation advances
without wrapping, queued mutations fail and undispatched stdin/EOF is fenced.
Positive LMUX transport writes cannot roll back: partially dispatched control
finishes under its immutable origin and remains potentially ambiguous, not
CANCELLED/DONE.

EXEC/FILE owners are unchanged. Pins remain and debug resources quarantine as
required. No EOF, signal, release, FILE cancel, GDB detach/kill is synthesized.
Old MCP/RSP contexts cannot borrow a new generation. FIFO grants the next attached
waiter with the existing one-admission guard. Receiving a lease does not bypass
global recovery or transfer another owner's resources.

Force with no owner is harmless: no generation or FIFO churn. Each separate force
against an actual current owner revokes *that* authority; CLI never automatically
retries/replays it. Exhaustion remains RESOURCE_LIMIT/recovery-blocked.
The reply separates authority revocation from recovery completion, reports
`target_cleanup=none`, blocked admissions and retained resource diagnostics.

## Recovery: functional administrative acknowledgement

Authoritative terminal EXEC evidence and settlement of relevant active/uncertain/
retiring control allow unchanged M3.3 reconciliation. MI/MCP death, disconnected
sockets, timers, operator changes and worker replacement are not terminal proof.
Absence of a record is NOT proof of absence of a process.

M3.4b separates four active EXEC entries from sixteen immutable retired records.
Inspect `recovery show EPOCH:REF`; revoke the old authority separately using the
existing policy, then `recovery acknowledge EPOCH:REF --force` accepts the remote
risk. Acknowledge **does not implicitly force**. Still-valid original authority
returns BUSY. Unknown epoch/ref returns NOT_FOUND. Full ledger returns
RESOURCE_LIMIT before changing the old EXEC/pin.

The local barrier requires actual control/queue/retiring-stream settlement and
no accepted undrained stdin/EOF or core stdin TX. BUSY includes
`local-retirement-blocker=... changed=no`. No timeout stands in for settlement.
Enough local RESET queue capacity is reserved before abandoning attachments;
this is not a target cancellation. See the [complete barrier and reference
audit](recovery-retirement.md).

Success returns `state=ADMIN_OVERRIDE_UNRESOLVED`, `target_cleanup=none`,
`remote_outcome=UNKNOWN`, `retained=retired`, `acknowledged=yes`,
`authority=permanently-fenced`, `admission_effect=none` and
`retirement_reason=administrative-risk-acceptance`. Original terminal evidence,
if any, is preserved explicitly rather than replaced. Only the matching managed
pin/control uncertainty is removed; other resources remain blockers. The active
slot becomes available with a new monotonic ref. Old token/ref cannot regain
control, even after operator reacquire. Repetition returns
`already-acknowledged changed=no`, without generation mutation.

No EXEC_RELEASE, EOF, signal, GDB kill/detach or FILE_CANCEL is synthesized.
Local attachment RESET/loss can itself affect a remote peer; successful
retirement does **not** prove remote execution ended or the environment is safe.
An unknown START can retain `exec_id=0`; no START is replayed.

Snapshots and the ledger are bounded in-memory diagnostics, not a durable
audit database. Records are not evicted within this daemon lifetime. Session GC
does not retain credentials solely for historical identities. Daemon restart
loses the history and is **not proof of target recovery**.

See [testing](testing.md#m34b-retirement-and-foreground-acceptance) for combined
acceptance and the strict root/cross-UID selector. Same-UID PASS is not cross-UID
acceptance. Administrative operator revoke is not foreground stream management.
