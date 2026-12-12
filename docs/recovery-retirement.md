# M3.4b — active authority and retired recovery

## Audited boundaries

`lmux stream` uses HC2 on the structured socket, not legacy text EXEC. Before
M3.4b its `EXEC_START` implicitly acquired a compatibility operator session.
The CLI has bounded stdout/stderr queues, stdin acknowledgements, explicit
EOF/signals/release, and no local HC2 reconnect/resume implementation.
Carrier reconnect is different: the host retains the execution, verifies the
private EXEC worker incarnation and reattaches roles without another START.

The four `structured_execs` formerly combined execution, stream attachments,
START uncertainty, debug quarantine, allocator retention and historical owner.
Control operations/queued frames hold values (origin keys and refs), not EXEC
pointers. Target callbacks look up the current transaction's monotonic ref.
Buffered HC2 output contains copied old refs, never pointers into the allocator.
All mutations remain serialized in the single host poll loop.

## Retirement state machine

```text
active unresolved resource
  -> separate operator revoke/fencing
  -> local settlement barrier
  -> ADMIN_OVERRIDE_UNRESOLVED (immutable retired ledger)
```

Authoritative terminal reconciliation remains the normal M3.3 route. The
administrative route is not terminal reconciliation and never changes UNKNOWN
to DONE, RESOLVED, detached or cancelled.

`lmux mcp recovery acknowledge EPOCH:REF --force` uses the existing `.mcp`
endpoint and SO_PEERCRED authorization (root or daemon effective UID).
No second confirmation, generation/version token or implicit force is required.
It refuses a resource with still-valid original operator authority: revoke
separately. Stale epoch/unknown ref returns NOT_FOUND; repeated acknowledgement
of a retained identity returns `already-acknowledged changed=no`.

The conservative local barrier refuses BUSY, with `local-retirement-blocker`,
while any control transaction, queued control, retiring control stream, guard,
or incomplete control TX remains. It also refuses accepted undrained stdin/EOF,
undrained core stdin TX and unrelated control uncertainty. There is no timeout
that declares these dependencies settled. Partial records must really settle
or lose their transport before retirement. The daemon never retries START.

Before any retirement it finds a free ledger entry and reserves enough existing
LMUX control-queue capacity for all local attachment RESETs. Full ledger returns
RESOURCE_LIMIT without changing EXEC, pins or authority. Insufficient RESET
capacity returns BUSY without partial abandonment. RESET abandons local stdio
attachments; it is not synthetic stdin EOF, target EXEC_RELEASE, signal, GDB
detach or kill. **Attachment loss may affect remote processes** and provides no
termination guarantee. Previously dispatched transport bytes can still arrive.

After snapshot and attachment abandonment, only the matching managed pin
(owner, original generation, ref) and matching uncertain START ref are removed.
The active entry is cleared. Other pins, FILE owners and foreground executions
are untouched. Global recovery is recomputed from remaining active resources;
the retired record itself has `admission_effect=none`. Target environment safety
is NOT established: a remote gdbserver/inferior may still exist.

## Ledger and late traffic

Capacity is **16 immutable records per daemon lifetime**, matching the bounded
session/pin identity scale, separate from the unchanged four active EXEC slots.
No eviction or unbounded allocation. Each record copies epoch/ref, original
owner/generation/connection key, worker incarnation, known exec ID (possibly
zero), class, private debug correlation identity, START dispatched-byte evidence,
control ambiguity, quarantine reason and last authoritative terminal evidence.
It contains no resume credentials, stdin/RSP payload or EXEC/session pointers.
Acknowledgement and retirement reason are implicit in the retired record type.
Private debug correlation is retained for rejection of token reuse, not exposed
in diagnostics or treated as authority.

Refs are monotonically allocated without wrap/reuse. The local barrier prevents
an old control callback from still mutating the old entry. Old control streams
must finish retirement before the shared lane opens another stream. LMUX stream
identities and incarnation checks continue rejecting late old-stream traffic;
there is no retired executor, attachment, status polling or replay queue.
Copied, already-queued HC2 events still name the old ref, never a new slot.
Retired debug tokens cannot be used for a new START by the original owner.
Old ref/token lookups cannot regain control after operator reacquire.

Session GC consults active EXEC/control/FILE/pin state, **not the ledger**.
Historical owner values survive collection without retaining credentials or a
session registry slot. Status/list/show include active and retired records,
`ADMIN_OVERRIDE_UNRESOLVED`, `remote_outcome=UNKNOWN`, original identity,
dispatch evidence, retirement reason and current admission effect.
If terminal evidence already exists it is retained as TERMINAL, not overwritten.
Snapshots remain bounded at 16 KiB; overflow returns explicit RESOURCE_LIMIT
with `truncated=yes`, not a successful incomplete listing.

History is in memory only. Restart loses it; that is **not proof of target
recovery**. No persistent audit database or cross-daemon adoption is promised.

## Foreground authority

Additive host-local HC2 `FOREGROUND_START=90` uses the unchanged EXEC_START argv
payload and EXEC data/status replies; `CAP_FOREGROUND` is bit 8. The CLI requires
this capability and never silently falls back to the old ungated shortcut.
Target private EXEC, LMUX/2, OUTER and every other wire protocol are unchanged.

A fresh connection may select foreground mode with exactly one START. It has
no HC2 logical session, compatibility session or operator generation. Authority
is the full daemon epoch/connection serial/slot key, not fd or numeric EXEC ref.
Only that connection's ordinary execution accepts stdin/EOF, signals, status,
attach and release. It cannot open/resume a logical session, acquire a lease,
use MCP mutations, touch FILE/debug resources or administer recovery.

Foreground START checks recovery, every critical pin and conservative live
unclassified resources, shared EXEC capacity
and bounded control/reply capacity. Gates are rechecked when dequeued.
No separate waiter queue/arbiter is added: the existing eight-entry shared
control queue and per-connection reply reservations bound admission. Pending MCP
FIFO/grant opportunities take priority over new foreground STARTs; the existing
external/internal scheduler and per-connection budgets prevent data/control
starvation. An ordinary MCP lease alone is not a foreground blocker.

Admitted foreground data is not checked against later MCP generations.
Administrative MCP force does not purge its stdin or synthesize EOF/signals.
Existing streams may continue while a new recovery blocker denies new STARTs.
The same bounded queues, cumulative flow control, EAGAIN/partial I/O handling,
round-robin EXEC pumping and final-output-drain rules remain.

Carrier reconnect preserves same-worker execution continuity without another
START; output already consumed locally is not replayed, and target output
retention/gap limits are unchanged. Worker replacement gives LOST, never
resurrection by target exec ID. Local HC2 disconnect closes attachments under
the existing contract without target RELEASE; no new connection can adopt the
execution. Host terminal polling permits eventual slot reclamation after local
foreground disconnect. There is no new CLI reconnect credential or replay claim.
Legacy trusted text management remains a separate authority boundary; this is
not device-global exclusion or protection against malicious same-UID code.
