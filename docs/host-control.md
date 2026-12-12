# LMUX Host Control API

This document describes the structured host-side control API added for future
`lmux-mcp` integration. It is an internal local API between a trusted host
client and host `lmuxd`. It is not a public `lmux` CLI surface and does not add
target wire concepts such as MCP sessions, command tokens, cursors, transcripts,
or journals.

The existing human/legacy control socket remains in place for current commands
such as `lmux status`, `lmux term`, `lmux put`, `lmux get`, `lmux deploy`, and
`lmux boot`. The structured API is a separate listener owned by the same
`lmuxd` process and serviced by the same single `poll()` loop.

## Legacy text status requests

The legacy local control socket accepts these read-only requests:

```text
STATUS
STATUS SUMMARY
STATUS VERBOSE
CARRIER STATUS
CARRIER STATUS SUMMARY
CARRIER STATUS VERBOSE
CARRIER ACTIVE
```

Bare `STATUS` and `CARRIER STATUS` retain the pre-1.0.3 detailed text response
for scripts and tests that already consume it. The CLI uses `SUMMARY` for its
default human view and `VERBOSE` for the sectioned diagnostic view.
`CARRIER STATUS` variants are limited to carrier-manager, LMC1, and DIRTY
diagnostics. `CARRIER ACTIVE` is the bounded terminal-client snapshot and
returns only the active logical name and mode:

```text
OK CARRIER ACTIVE name=rescue mode=dirty
```

For compatibility, the retained detailed text spells a confirmed cleared
target hold as `target_admin=resumed`. Summary status and structured
`STATUS_DETAIL` normalize that same state to `unreleased`; `released` and
`unknown` have the same spelling in both representations.

These are local text-control additions. The separate HC2 `STATUS_DETAIL`
extension described below does not parse or reuse these text responses.

## Socket

`lmuxd` accepts an optional structured socket path:

```text
lmuxd --structured-control PATH
```

The standard host launcher currently uses:

```text
/run/lmux/control-v2.sock
```

The socket is a local Unix stream socket only. It is intended for trusted local
clients such as future `lmux-mcp`. It exposes target execution and host file
paths and therefore must not be exposed as a network service. Socket permissions
are set to `0777` by `lmuxd`, matching the existing local LMUX runtime policy
for host-created sockets under `/run/lmux`. This keeps a normal-user
`lmux-mcp` process able to connect when host `lmuxd` intentionally runs as
root. Do not make the structured socket a TCP listener.

Multi-HC2 M3.1 supports at most eight simultaneous connections in the same
daemon and poll loop, with independent HELLO, RX and TX state. All connections
can query `STATUS` and `STATUS_DETAIL` concurrently, including with identical
numeric request IDs. Excess connections are closed without displacing existing
endpoints. The poll array covers the structural host fd bound (99 entries,
including the M3.4a listener and four administrative peers);
unexpected exhaustion is fatal with a diagnostic, never silent omission.

The temporary M2 connection controller is superseded by the M3.1 logical-session
operator arbiter below. HELLO/SESSION_OPEN/RESUME do not grant an operator lease.
The first-HELLO connection key is retained only as a **legacy adapter candidate**,
never as mutation authority. M3.2 now supports independent complete MCP runtime
instances; see [MCP runtime isolation](mcp-runtime.md).

### M3.4 administrative management extension

`lmux mcp status`, safe/forced unlock and resource-scoped recovery diagnostics
use a bounded C management endpoint at `<legacy-control-path>.mcp`.
Mutations require server-side Linux SO_PEERCRED root/daemon-owner UID checks;
HC2 remains without force/unpin authority. See [administrative contract](mcp-admin.md)
for framing, snapshots, privilege model, exit codes and functional recovery retirement.
Earlier M3.1/M3.3 statements below describing no public force refer to HC2 and
the pre-M3.4a CLI; the trusted C force primitive itself is unchanged.

### M3.1 operator authority and scope

The lease controls MCP **structured HC2 EXEC/FILE mutations in this daemon**.
M3.4b foreground EXEC is a separate connection-scoped authority described above
and in [recovery retirement](recovery-retirement.md), with shared recovery gates.
It is not device-global exclusion or a sandbox against trusted legacy management.
Legacy text STATUS, carrier/boot/deploy administration and text EXEC/FILE remain
outside MCP arbitration. They still share the existing EXEC lane/FILE engine and
BUSY checks (including deploy refusal with live structured EXEC). They do not gain
an HC2 logical-session credential or adopt its operation ownership. In particular,
do not expose either trusted-local API as a network service.
Legacy text EXEC still addresses target exec IDs as trusted management; MCP
ownership is not a security sandbox against that separate API.

Connections, logical sessions, operator generation and operation ownership are
separate. Authority is `(authenticated logical-session generation, operator u64
generation)` scoped to the current daemon/session epoch. Only the logical owner
may address its EXEC/FILE; a lease never transfers those operations to another
session. SO_PEERCRED and resume-secret checks are unchanged.

#### State machine and FIFO

Global states are `FREE`, `OWNED`, `YIELD_PENDING`, `RECOVERY_REQUIRED`.
Session states are separately `STANDBY`, `WAITING`, `OWNER`, `FENCED`.
RECOVERY_REQUIRED may have an owner with a current lease: it blocks independent
mutations, not read-only observation or correctly authorized cleanup of that
owner's existing resources.

Explicit ACQUIRE on FREE grants a new generation. Otherwise it admits one FIFO
ticket per logical session; duplicate ACQUIRE preserves position. The queue has
16 fixed slots, matching the session registry (at most seven other attached
claimants with eight simultaneous connections). Detached waiters lose their
ticket and must explicitly acquire again. A new claimant cannot bypass the head.

When a waiter exists, an old owner cannot continuously START independent EXEC/
FILE operations. It may finish already-admitted queued/control transactions and
operate existing **owned** resources for cleanup (stdin/RSP, EOF, SIGNAL, RELEASE,
CANCEL), so yielding cannot itself prohibit a necessary detach. This is not a
claim that arbitrary GDB/MI reads are side-effect-free.

Automatic handoff occurs at a later event-loop safe boundary. A FIFO successor
with further waiters gets **one pending admission opportunity**: otherwise a
grant could churn to the next waiter before its recipient can even observe the
generation. This is one bounded guard, not an unbounded request queue. It is
consumed by the first authorized mutation attempt, abandoned by explicit RELEASE,
or cleared on disconnect/force. After that opportunity, existing waiters again
prevent independent new admissions. A connected client that never uses/releases
its grant can hold this guard; M3.1 adds no lease timeout or public administrative
override. Diagnostics expose it and the internal force primitive can revoke it.

Safe RELEASE checks the current tuple and refuses with BUSY plus blocker mask
while there is an admission callback, queued mutation, critical control operation,
its retiring stream barrier, buffered accepted stdin/EOF, unclassified live EXEC,
or registered resource pin belonging to the owner. It does not kill, signal,
cancel, EOF, detach, reset the carrier, or replace a worker. An unused FIFO grant
may be explicitly abandoned. Old resources belonging to some *other* fenced
session remain recovery-blocked even if the current owner releases its lease.

The u64 generation increases on relinquish/revoke and grant; gaps are normal.
It never wraps: exhaustion leaves a read-only RECOVERY_REQUIRED arbiter and
ACQUIRE returns RESOURCE_LIMIT. Session numbers, PIDs, fds, refs and request IDs
are not substitute authority.

#### Request policy

| Request | Operator | Additional condition |
| --- | --- | --- |
| STATUS / STATUS_DETAIL / OPERATOR_STATUS | no | successful HELLO/local trust boundary |
| SESSION OPEN / RESUME / CLOSE | no | existing identity/live-operation constraints |
| EXEC STATUS / ATTACH | no | own ref; ATTACH observes existing authoritative roles |
| FILE STATUS / STATUS_TOKEN | no | own operation/token namespace |
| EXEC START | yes | no independent admission while yielding/recovery-blocked |
| EXEC STDIN / EOF / SIGNAL / RELEASE | yes | own ref and current generation |
| FILE START, including idempotent starts | yes | current generation; engine admission |
| FILE CANCEL | yes | own op and current generation |
| Internal INFO / STATUS / reconciliation | no | daemon work, never a new client mutation |
| Unknown/nested mutation types | never | protocol/argument error |

#### Additive HC2 messages

Framing stays version 1. SERVER_HELLO advertises `CAP_OPERATOR = 1 << 6`
alongside CAP_SESSIONS. Explicit OPERATOR_ACQUIRE opts the authenticated logical
session into generation fencing, persistently across RESUME. Once opted in,
plain mutation messages are rejected, not silently downgraded to compatibility.
No new message grants administrative force/unpin authority.

| ID | Message | Request payload |
| --- | --- | --- |
| 80 | OPERATOR_STATUS | empty |
| 81 | OPERATOR_ACQUIRE | empty; logical session required |
| 82 | OPERATOR_RELEASE | current generation u64 |
| 83 | OPERATOR_STATE | response described below |
| 84 | OPERATOR_MUTATION | envelope + unchanged EXEC/FILE payload |

All integers are little-endian. The mutation envelope is:

```text
u64 operator_generation
u16 original_mutation_type
u16 reserved = 0
u32 reserved = 0
bytes original_payload
```

The request ID is the outer HC2 ID. Responses retain the original EXEC/FILE
types, shapes, origin and request ID. The 4096-byte outer payload limit remains;
the inner payload limit is 4080 bytes (stdin data at most 4072 bytes after ref).
M3.3 classified START below binds intent atomically to authenticated admission;
there is no post-hoc public relabel/unpin operation.

OPERATOR_STATE is 48 bytes:

```text
u16 schema = 1
u8  global_state       # FREE=0, OWNED=1, YIELD_PENDING=2, RECOVERY_REQUIRED=3
u8  this_session_state # STANDBY=0, WAITING=1, OWNER=2, FENCED=3
u32 blockers           # owner's blockers OR global recovery blockers
u64 generation        # diagnostic, not authority by itself
u64 lease_generation  # zero unless this session owns the lease
u64 owner_session     # internal diagnostic ID, not a credential
u32 fifo_position     # one-based, zero if absent
u32 waiter_count
u32 admission_guards
u32 flags             # bit 0: generation exhausted
```

Blocker bits are GUARD=1, CONTROL=2, RETIRING=4, QUEUED=8, STDIN=16,
UNCLASSIFIED_EXEC=32, PIN=64, EXHAUSTED=128. WAITING is a successful bounded
ACQUIRE response, not a lease. Errors use the existing ERROR shape; new
`FENCED=14` rejects absent/stale authority. BUSY describes yield/recovery/safe
release blockers. A denied mutation normally leaves the connection usable.
No automatic reacquire or mutation retry follows FENCED.

#### Admission, dispatch and force

Authority is checked at incoming admission, captured in queued frames, rechecked
at dequeue, and checked again before the first EXEC control transport write.
Immediate host-side mutations run in a scoped admission guard in the one event
loop, so no ACQUIRE/force callback can interleave with filesystem side effects
or FILE CANCEL. Control records, accepted stdin/EOF and FILE admissions carry
immutable session/generation metadata.

The first positive `v2_runtime_stream_write()` is **transport dispatch**, not
proof that the target accepted the request. Before it, a fenced control request
can be rejected without target effects. Afterwards force does not pretend to
roll back: the one already-dispatched immutable record may finish and its reply
is tracked to its original origin. No new old-generation record is admitted.
The single target control stream and retirement barrier remain unchanged.

`v2_host_operator_force()` is an internal event-loop-boundary primitive, not a
CLI/HC2 command. It changes generation, marks the former session FENCED, rejects
undispatched queued mutations, and explicitly fails undelivered host-buffered
stdin/EOF without replay or synthetic EOF. Bytes already accepted by transport
may still be delivered. A partially dispatched transaction is tracked/ambiguous,
never reported as cancelled. Existing EXEC/FILE ownership and history survive.

An admitted FILE operation is delegated to the daemon-owned engine at host
admission, before its mandatory immediate response. It continues under its
immutable operation identity even after lease release; later engine records
are not new operator admissions. FILE CANCEL is separately fenced at admission.

Unknown START outcome after remote loss records control uncertainty scoped to
its old worker incarnation. A confirmed replacement incarnation resolves that
control uncertainty, **not arbitrary critical-resource recovery**. A forced or
ambiguous unclassified resource retains a recovery record even after EXEC LOST,
until authoritative process termination or trusted internal classification/
resource reconciliation resolves it. Reacquire, SESSION_CLOSE, force and worker
replacement do not silently unpin such a resource.

EXEC state flags additionally report STDIN_FENCED=16, STDIN_FAILED=32,
CONTROL_AMBIGUOUS=64, RECOVERY_REQUIRED=128 in the existing flags field.
Authoritative process exit is recorded separately from output drain: an exited
process need not pin a lease merely because output remains, but DONE notification
still follows authoritative output drain. Accepted stdin made undeliverable by
process exit gets an explicit I/O failure.

#### Unclassified EXEC and compatibility limitations

M3.1 did not identify GDB from executable name, argv or stdin. Legacy EXEC is
unclassified by default and conservatively pins safe handoff while its process
may still run. Thus even a normal long-running command can temporarily block
handoff: this is a deliberate limitation until context classification/pinning
integration. M3.3 now supplies explicit semantic classification, below.

Trusted C hooks `v2_host_operator_classify_exec()` and
`v2_host_operator_pin(session, token, active)` provide the generic foundation.
They have no public protocol counterpart. Pins carry generation and survive
force/reacquire until explicitly reconciled/unpinned. M3.3 managed debug resources
use a stricter lifecycle; generic hooks cannot relabel/unpin them.

Old clients keep their EXEC/FILE payloads. A first-HELLO candidate may acquire
compatibility authority **atomically with its first mutation**, only on a free
arbiter without waiters/recovery; it cannot bypass an explicit operator/FIFO.
Sessionless clients receive a bounded internal non-resumable compatibility
identity in the same 16-slot registry. Logical operation ownership for those
old clients remains connection-local. Idle internal identities are collected;
unclassified live or recovery-blocked work retains them conservatively.

Disconnect removes connection attachment/ticket and requests yield, not target
cleanup. Admitted critical transactions/accepted stdin can finish under a lease
that has not yet been handed off. Undispatched queued frames retain old immutable
origins and are skipped after disconnect. Authenticated RESUME restores ownership,
not a transferred generation; an unchanged pinned lease may still authorize its
owner. Once released/fenced, compatibility requests cannot auto-reacquire merely
by reconnecting with a valid credential. Explicit ACQUIRE is required.

`internal/hc2` exposes typed OperatorStatus/AcquireOperator/ReleaseOperator/
OperatorMutation methods. M3.2 `lmux-mcp` explicitly admits mutating tools and
uses fenced envelopes, while startup/read-only tools remain standby.
M3.4 adds public administrative revoke and independent foreground authority;
see [recovery retirement](recovery-retirement.md) and [admin](mcp-admin.md).

### M3.3 classified START and debug resources

See [debug authority contract/audit](mcp-debug-authority.md). HC2 remains trusted
local API, not a sandbox against a client lying about ordinary/debug intent.
No executable-name inference or target protocol extension is used.
`CAP_CLASSIFIED_EXEC = 1 << 7` is additive; framing remains version 1.

| ID | Name | Payload and policy |
|---|---|---|
| 85 | EXEC_START_CLASSIFIED | OPERATOR_MUTATION inner type only; classified header + unchanged EXEC_START payload |
| 86 | DEBUG_STATUS | token[16]; authenticated owner only, no lease needed |
| 87 | DEBUG_STATE | 64-byte owner-scoped diagnostic response |
| 88 | DEBUG_QUARANTINE | token[16], original generation u64, reason u32; authenticated owner may only tighten its own resource |
| 89 | DEBUG_CLEANUP | OPERATOR_MUTATION inner type; token[16], current original generation; explicit owner cleanup, including under yield |

Classified header (24 bytes, little-endian):

```text
u16 schema = 1
u8 class                 # ORDINARY=1, DEBUG_CRITICAL=2
u8 reserved = 0
u32 reserved = 0
u8 correlation_token[16] # zero for ordinary, nonzero random identity for debug
bytes unchanged_EXEC_START_payload
```

The full 4096-byte outer limit still applies (16-byte operator envelope plus
24-byte header). Successful responses retain EXEC_STARTED/EXEC_STATE shapes.
The token is correlation, not authority or durable START idempotency. Repeating
a retained debug token is rejected; after loss/eviction NEVER infer safe retry.
Old EXEC_START is UNCLASSIFIED=0 and remains conservative.

DEBUG_STATE (64 bytes):

```text
u16 schema = 1
u8 state       # STARTING=1 ACTIVE=2 CLEANUP_PENDING=3 QUARANTINED=4 RESOLVED=5
u8 class = 2
u32 reasons
u64 original_operator_generation
u64 daemon_exec_ref
u64 target_exec_id
u64 target_incarnation
u8 correlation_token[16]
u32 process_terminal     # 0 or 1
u32 authority_valid      # diagnostic snapshot, never a new credential
```

Reason bits: FENCED=1, AMBIGUOUS=2, BRIDGE=4, REMOTE_LOST=8, OWNER_GONE=16.
OWNER_GONE alone is reversible by authenticated same-lease resume; force,
ambiguity or lost remote continuity are not. Existing EXEC state flags add
DEBUG_CRITICAL=256, DEBUG_QUARANTINED=512, DEBUG_RESOLVED=1024.

The managed pin exists before first START transport dispatch. Unresolved
records cannot be evicted, released as proof of cleanup, reclassified ordinary,
or cleared by a public client. Only correlated authoritative terminal/absence
evidence plus settled control state resolves it. Worker replacement does not
erase unresolved old-worker debug state. Pin/EXEC/session capacities are unchanged.
There is no public force, unpin, quarantine clear or administrative override.

### M2.4 bounded scheduling and backpressure

Each event-loop round rotates the first HC2 slot modulo eight. Snapshot events
still require the same fd **and** daemon epoch/slot/serial; a new connection
cannot inherit an old poll event. Budgets are independent:

- HC2 RX: four parsed frames, 16 KiB read, and eight read attempts per client.
  Complete frames left in the 4120-byte RX buffer request a nonblocking next
  poll round, even without another socket readiness event. Incomplete frames
  wait for level-triggered POLLIN, not a spin/retry loop.
- HC2 TX: 16 KiB and 16 frame starts per client per round, with at most 16 send
  attempts per flush call. Partial frames retain their remaining byte count;
  repeated flush entry points share the same round's byte/frame counters.
- EXEC data: up to four 512-byte chunks per stdout/stderr stream per round and
  one stdin write from each entry's existing 4096-byte buffer. All four entries
  are visited even when the target control lane is occupied. A separate data
  cursor rotates every round, independently of status polling, so multiple
  operations sharing one client's TX cannot permanently favor the first EXEC.
- EXEC control: at most one queued external request is dequeued per round.
  Due internal STATUS and queued external control alternate opportunities when
  both exist. The 1000 ms poll interval, round-robin EXEC poll cursor,
  incarnation reconciliation and retiring-stream barrier remain in force.
- Host endpoint accept: eight attempts per listener callback. Bare LMUX carrier
  input on the host: 64 reads of at most 256 bytes per callback; OUTER carrier
  input already has its existing eight-read/256-byte bound.

The shared target EXEC control lane is unchanged. An external transaction can
start while the previous stream is retiring, but opening the next target
control stream still waits at the existing retirement barrier. External
control queues remain bounded at eight entries, plus one active transaction.
Internal status notifications are explicitly distinguished from external
replies, including when a legacy event retains the original START request ID.

Every deferred external EXEC request holds one full-frame (4120-byte)
reservation **inside**, not in addition to, that client's existing 65536-byte
TX capacity. There are nine fixed reservation slots per connection. Async
output/progress/status cannot spend them. A required reply consumes its
own reservation; SIGNAL's immediate ACK consumes only its actual bytes and
holds the rest through the correlated target result (both response shapes
together fit one reservation). Duplicate use of a still-pending ID fails the connection
explicitly. A full control queue returns `RESOURCE_LIMIT`, without executing
the rejected request. Immediate requests check maximum reply capacity before
side effects. No unbounded pending-reply list is introduced.

Output is read from LMUX only when the destination has unreserved TX capacity.
A slow or detached owner therefore backpressures its own output streams.
Terminal output notification waits for drain and capacity; terminal history
survives missing notification delivery. STATUS/ATTACH that discovers terminal
state before local output drain receives `BUSY` ("terminal output drain
pending"), not an early DONE ahead of output; the authoritative terminal history
and later terminal event remain intact. Streams not yet opened due to resource
pressure do not count as EOF. STDIN_READY and periodic status can
wait/coalesce. FILE progress remains sparse/coalesced, and FILE terminal history
is stored before notification. An impossible required enqueue fails only that
connection, not other clients' TX. Transport failure after an accepted mutation
can leave an ambiguous outcome: do not automatically retry START, stdin or FILE.

The poll bound is `2 carriers + 4 control/listener fds + 1 admin listener +
4 admin clients + 8 services * (listener + pending + 8 bindings) + 8 HC2 = 99`.
This deliberately conservative structural bound does not depend on cleanup
timing or the smaller global LMUX stream table. Host EXEC attachments and the
daemon-owned FILE fd are not independent readiness entries: EXEC uses LMUX
streams and FILE uses bounded synchronous regular-file work.

These are work limits, **not hard real-time latency guarantees**. LMUX shared
flow-control/resource limits still apply. Regular-file open/read/write/fsync/
rename and legacy synchronous filesystem work can block the single loop on a
slow filesystem. FIFO FILE PUT sources are opened nonblocking and rejected as
non-regular, rather than blocking before fstat. No threads, larger HC2 buffers,
lossless detached-output replay were added by M2.4. The M3.1 arbiter above
preserves these transport work/memory bounds.

Explicitly detached **legacy PTY** attachments have one additional cleanup:
LOCAL_CLOSED/TERMINAL streams with no remaining socket binding release orphan
RX credit. Otherwise a continuous producer can leave a full orphan RX ring and
prevent its own close from retiring. This does not discard a live consumer's
data, does not touch daemon-owned EXEC/FILE streams, and does not change target
PTY lifecycle. The scan is bounded by the 32-entry core stream table.

Legacy detailed/verbose status includes `hc2_scheduler` and one `hc2_client`
line per attached connection: slot/serial, buffered RX bytes, unsent TX bytes
and reserved reply bytes. These diagnostics contain no session credentials and
do not confer mutation rights or alter HC2 framing.

Linux `SO_PEERCRED` is recorded for every accepted connection. Socket mode and
the existing trusted-local-client model are unchanged; HELLO role strings confer
no rights. Permission hardening and administrator authorization are separate work.

## Framing

Every structured frame starts with a fixed 24-byte little-endian header:

```text
u32 magic        "LHC2" as 0x3243484c
u16 version      1
u16 type
u16 flags        reserved, currently 0
u16 reserved     must be 0
u64 request_id
u32 payload_len
payload[payload_len]
```

Bounds:

```text
max payload          4096 bytes
structured RX frame  24 + 4096 bytes
structured TX queue  65536 bytes per client
HC2 client table      8 entries (~547 KiB including buffers/metadata on LP64)
logical sessions      16 entries, fixed memory, detached idle GC after 300 s
EXEC control queue    8 entries shared by all admitted origins; one target lane
operator waiters      16 fixed entries (one ticket per logical session)
generic resource pins 16 fixed entries
max argv count       16
max argv bytes       4096
FILE client namespace 63 bytes
FILE request token    127 bytes
FILE operation history 8 entries
```

The daemon supports partial reads and writes, fragmented headers, fragmented
payloads, and multiple frames in one socket read. A bad magic/version, malformed
header, oversized payload, unknown required type, or invalid length closes or
rejects the request without unbounded allocation.

`request_id` is client-chosen for request/response correlation. `request_id=0`
is used for unsolicited/asynchronous events such as stdout/stderr/lost events.
It is scoped to a connection, not globally unique. Deferred control requests,
transactions, EXEC entries and FILE history retain a daemon-epoch / slot /
monotonic-serial request origin. Operations separately retain their logical owner.
Poll snapshots validate this key as well as the fd.
Serial exhaustion rejects new admission rather than wrapping. Reusing an fd or
slot never makes an old reply/event eligible for the new connection.

## Handshake

Structured client state is deliberately small:

```text
NEW
  -> valid CLIENT_HELLO
READY
```

### Logical sessions (additive, framing version remains 1)

`SERVER_HELLO` advertises `CAP_SESSIONS` (bit 5). A client explicitly negotiates
it by sending OPEN or RESUME after HELLO, before any EXEC/FILE request. Empty
legacy HELLO remains valid; clients which do not negotiate remain connection
owned and cannot recover operations after disconnect. A bound connection cannot
switch logical identities. Session messages require nonzero connection-local IDs:

```text
SESSION_OPEN    (4): empty
SESSION_RESUME  (5): u64 daemon_session_epoch, u8 session_id[16], u8 credential[32]
SESSION_READY   (6): same 56-byte layout, correlated to OPEN/RESUME
SESSION_CLOSE   (7): empty
SESSION_CLOSED  (8): empty
```

Epoch, identifier and resume credential use Linux `getrandom(GRND_NONBLOCK)`.
Entropy failure fails closed, never falls back to PID/time/fd. The 256-bit
credential is secret; the epoch/identifier are not authority. Resume requires
both the credential (constant-work comparison) and matching `SO_PEERCRED` UID/GID.
PID need not match: a logical session and a process are different lifetimes.
For a retained identity, credential and peer checks precede the attachment check:
an invalid credential, UID-only mismatch or GID-only mismatch returns
`UNAUTHORIZED` (13), even if the owner is still attached. Correct authentication
with a second live attachment returns `BUSY`; there is no implicit takeover.
Neither denial changes the attachment, credential or operation owner.
An unknown identifier, daemon epoch mismatch or session expiry returns
`SESSION_LOST` (12). A lost session never proves an old operation did not execute.

OPEN/RESUME on an already session-bound connection, or after any admitted
EXEC/FILE request on that connection, returns `BUSY`. OPEN requires an empty
payload and RESUME exactly 56 bytes; malformed payloads on an unbound connection
return `INVALID_ARGUMENT`. CLOSE requires an empty payload and an attached
session (otherwise `PROTOCOL_ERROR`); successful CLOSE releases the binding,
allowing a subsequent explicit OPEN/RESUME on that connection.

The registry has 16 fixed entries. A detached session without live operations or
pending accepted control requests expires after 300 seconds. Live EXEC, in-flight
EXEC transactions and RUNNING FILE operations pin ownership even beyond this
interval, with a full idle grace interval after live work ends. Resource pressure
does not evict these sessions: OPEN returns
`RESOURCE_LIMIT`. Explicit authenticated CLOSE collects an idle session and its
retained terminal metadata; it returns `BUSY` if operations/requests remain live.
Terminal EXEC/FILE metadata also remain subject to their existing bounded-table
eviction; neither global operation capacity is increased.

Resume binds notification delivery to the new authenticated attachment, not the
old request namespace. Request replies remain bound to their original connection.
No START, stdin or other mutation is replayed. A client with a lost START reply
and no known EXEC ref must treat that outcome as ambiguous, not start it again.
No listing/replay protocol is introduced here.

The Go client uses `DialSession` with the same in-memory `hc2.Session` across
connections; `lmux-mcp` keeps it for its process lifetime, not in command tokens,
journals or the runtime directory. Old daemons without the capability still use
legacy mode for a new client. A previously negotiated session never silently
downgrades to legacy or opens a new identity on resume failure.
`hc2.SessionLostError` distinguishes daemon/session loss from transport EOF.
Neither outcome retries ambiguous mutations. Recovering a new daemon identity
requires an explicit fresh client/session after reviewing old outcomes (or MCP
process restart). M3.2 isolates each process runtime without persisting credentials.

The first client frame must be:

```text
CLIENT_HELLO
```

The server replies:

```text
SERVER_HELLO
  u32 capabilities
  u32 max_payload
  u32 tx_queue_bytes
  string build_version
```

Current capabilities:

```text
CAP_STATUS          (bit 0)
CAP_EXEC            (bit 1)
CAP_FILE            (bit 2)
CAP_FILE_LIFECYCLE   (bit 3)
CAP_STATUS_DETAIL   (bit 4)
CAP_SESSIONS        (bit 5)
CAP_OPERATOR        (bit 6)
CAP_CLASSIFIED_EXEC (bit 7)
CAP_FOREGROUND      (bit 8)
```

`FILE` is advertised only by builds that implement the path-based structured
PUT/GET operations over the existing LMUX FILE/LXF service.
`FILE_LIFECYCLE` advertises the v1.0.1 daemon-owned status/cancel and
caller-token idempotency extension. A v1.0.1 `lmux-mcp` diagnoses its absence
explicitly instead of sending lifecycle frames to a v1.0.0 daemon.
`STATUS_DETAIL` advertises the additive 1.0.3 read-only observability request.
Clients that do not know it continue to use the unchanged `STATUS_REPLY`.
`CAP_SESSIONS` advertises the additive logical-session messages described above;
clients opt in with SESSION_OPEN/RESUME after HELLO, not by changing framing.
`CAP_OPERATOR` advertises the M3.1 arbiter; explicit OPERATOR_ACQUIRE opts a
logical session into generation-stamped mutations. Old payloads use the limited
compatibility admission adapter, not an operator privilege from HELLO.

M3.4b `FOREGROUND_START=90` is the stream CLI's independent, connection-key-owned
ordinary EXEC admission, not operator compatibility admission. It uses the
existing START payload and data/control replies. Global recovery/critical pins
and MCP FIFO admission opportunities gate START; admitted data needs no MCP
lease. Active EXEC state and immutable administrative recovery history now have
separate lifetimes. See [the complete contract](recovery-retirement.md).

Before `CLIENT_HELLO`, all non-hello operations receive a protocol error.
`SERVER_HELLO` uses the same `request_id` as the `CLIENT_HELLO`. After the
connection is READY, a duplicate `CLIENT_HELLO` is a protocol error and does
not reset the connection state. Normal request replies use the request's
nonzero `request_id`; asynchronous events use `request_id=0`.

## Error Frame

Errors and small acknowledgements use:

```text
ERROR
  u32 code
  string message
```

`code=0` means OK for request types that only need a small local acknowledgement.

Normalized codes:

```text
OK                  (0)
INVALID_ARGUMENT    (1)
NOT_CONNECTED       (2)
SERVICE_UNAVAILABLE (3)
NOT_FOUND           (4)
STALE_TARGET        (5)
BUSY                (6)
RESOURCE_LIMIT      (7)
TARGET_LOST         (8)
IO_ERROR            (9)
PROTOCOL_ERROR      (10)
INTERNAL            (11)
SESSION_LOST        (12)
UNAUTHORIZED        (13)
FENCED              (14)
```

The message is diagnostic text. Clients should branch on the normalized code,
not on errno strings.

## Structured Status

`STATUS_REQUEST` returns a compact machine-readable snapshot using only state
already owned by host `lmuxd`.

The payload includes:

- host build version;
- carrier open state and byte counters;
- OUTER state, local/peer connection IDs, and selected error counters;
- LMUX state, local/peer connection IDs, and establishment count;
- factory availability bits for `pty`, `unix-rendezvous`, `file`, and `exec`;
- desired service entries with name, type, acknowledged flag, service ID, and
  internal-only flag.

The status reply is intentionally a useful stable subset, not a binary copy of
every line from `lmux status`.

`STATUS_DETAIL_REQUEST` is a separate capability-gated request. Its versioned
reply adds carrier-manager endpoints, administrative and target confirmation
state, current connection health, decimal-preserved OUTER/LMUX identities,
service reconciliation counts, bounded structured EXEC scheduler state, and
current DIRTY adapter counters. It reads the same authoritative runtime state
as the CLI but remains structured. It does not change the legacy
`STATUS_REPLY`, create another HC2 connection, query the target directly, or
add an LMUX/target service. A client connected to an older daemon must report
the detail as unsupported rather than infer a logical carrier.

## Execution References

The structured API returns an opaque host execution reference:

```text
exec_ref: u64
```

The reference is generated by host `lmuxd` and maps internally to the current
private-exec service incarnation plus target private-exec `exec_id`:

```text
exec_ref -> exec_incarnation + exec_id
```

It is not the target `exec_id`, an LMUX stream ID, a service ID, an LMUX peer
restart counter, or an MCP command token.

Properties:

- usable across OUTER/LMUX reconnect while the same worker and same `lmuxd`
  host process live;
- usable after HC2 reconnect only by its authenticated resumed logical owner;
- stale after worker replacement or target loss;
- not persistent across host `lmuxd` restart;
- never intentionally reused while the host process is running.

Structured exec event payloads may include the target `exec_id` for diagnostics,
but clients must use `exec_ref` for control requests.

The `exec_incarnation` is learned through the private exec service control
stream, not through LMUX/2 HELLO or generic `SERVICE_OK` metadata:

```text
EXEC INFO
EXEC INFO_REPLY:
  le64 exec_incarnation
```

The value is worker-local, nonpersistent, and owned by the worker exec service.

## Exec Operations

Structured exec operations are:

```text
EXEC_START
EXEC_ATTACH
EXEC_STATUS
EXEC_STDIN_DATA
EXEC_STDIN_CLOSE
EXEC_SIGNAL
EXEC_RELEASE
```

`EXEC_START` starts a private exec execution and attaches stdio immediately:

```text
string cwd        empty or absolute target cwd
u16 argc
string argv[argc]
```

V1 semantics:

- `argv[0]` is a direct target executable path;
- no implicit shell;
- shell behavior must be requested explicitly with `/bin/sh -c ...`;
- inherited target environment;
- no environment mutation API.

The response/event path returns:

```text
EXEC_STARTED
  u64 exec_ref
  u64 target_exec_id
  u8  state
  u8  status_kind
  u16 start_errno
  u32 exit_code
  u32 term_signal
  u32 flags
```

Ongoing state changes use `EXEC_STATE` with the same status shape. States cover
the private exec lifecycle, including starting/running, exited/signaled,
start-failed, done, and lost conditions. Process exit is not the same as output
drain; `DONE` is emitted only after the private exec service reports its final
drained state.

Stdout/stderr are byte-clean asynchronous frames:

```text
EXEC_STDOUT
  u64 exec_ref
  bytes

EXEC_STDERR
  u64 exec_ref
  bytes
```

Per-stream byte order is preserved. Cross-stream ordering is host arrival/event
ordering, not an exact target syscall interleave guarantee.

Stdin is sent as:

```text
EXEC_STDIN_DATA
  u64 exec_ref
  bytes

EXEC_STDIN_CLOSE
  u64 exec_ref
```

Accepted stdin bytes are delivered before EOF. If target stdin or the LMUX path
is backpressured, the daemon rejects additional stdin with `BUSY` rather than
building an unbounded queue.

Signals use a small symbolic enum:

```text
INT
TERM
KILL
HUP
```

The target private-exec service maps these to process-group signals.

## Attach, Disconnect, and Reconnect

Local structured client disconnect does not send EXEC_RELEASE or kill the target
execution. For session-owned operations the daemon preserves authoritative role
streams and accepted stdin buffers; it stops delivering output while detached
and continues status observation. For legacy operations it retires the local
attachment as before. An already-started shared control transaction is allowed
to finish, with its immutable origin; its late reply cannot reach another client.
Not-yet-started requests from disconnected origins are skipped at dequeue.

After authenticated session resume, ATTACH/STATUS and permitted mutations
authorize against the retained logical owner. A foreign `exec_ref` returns
`NOT_FOUND` (or operator `BUSY`/`FENCED` for a denied mutation), never grants authority. Legacy clients still
require their original connection. Debug-related EXEC refs use the same checks.
No debug-specific lease, forced cleanup, quarantine or automatic RELEASE is added.

Operation continuity, control reattachment and retained status recovery are
supported; lossless data replay is not. Bytes already sent to a destroyed HC2 TX
queue are not recoverable. An ACK lost after accepted stdin does not authorize
resending those bytes. Output still in authoritative bounded LMUX/target buffers
can continue, but the daemon cannot promise a gap-free transcript. Terminal
session-owned EXEC state is recorded independently of notification delivery.

When OUTER/LMUX disconnects while the local structured client remains connected,
the execution remains target-owned if the worker survives. After fresh
OUTER/LMUX convergence and `__exec` reconciliation, host `lmuxd` first asks the
exec service for its `exec_incarnation` using the private exec `INFO` control
record. If it matches the `exec_ref` binding, `lmuxd` automatically reattaches
the same `exec_ref` and resumes stdout/stderr/status delivery. The structured
client does not see or manage LMUX stream IDs.

If the worker is replaced, the new exec service reports a different
`exec_incarnation`. The old `exec_ref` becomes stale and the client may receive:

```text
EXEC_LOST
```

Further control using the old reference fails with a deterministic stale/not
found style error. Commands are never automatically recreated on a fresh worker.

## Backpressure

The structured socket has a bounded TX queue. If the local structured client
stops reading stdout/stderr events, `lmuxd` stops draining the corresponding
private-exec output stream once the local queue cannot accept another bounded
frame. That propagates back through LMUX flow control and the target
private-exec pipe path instead of accumulating unbounded host memory or dropping
bytes.

Each connection has its own bounded queue. Read/write work is bounded per loop;
no client is synchronously awaited. Progress events can be coalesced. Before
dispatching a request, space for a maximum-sized immediate reply is checked.
If a mandatory reply/event cannot be enqueued later, that connection is failed
closed rather than silently losing a reply on an apparently healthy transport.
An accepted mutation may consequently have an ambiguous outcome on transport
failure; clients must not blindly retry it. Other connections are unaffected.

The same principle applies to stdin in the reverse direction: local accepted
stdin is bounded, and excess data is rejected with `BUSY` until progress occurs.

## FILE Operations

Structured FILE operations are long-running, path-based operations over the
same target FILE/LXF service used by legacy `lmux put` / `lmux get`. They do
not use shell, private exec, base64, or a second transfer protocol.

Requests:

```text
FILE_PUT_START
  string local_source_path
  string target_destination_path

FILE_GET_START
  string target_source_path
  string local_destination_path

FILE_PUT_START_IDEMPOTENT
  string client_namespace
  string request_token
  string local_source_path
  string target_destination_path

FILE_GET_START_IDEMPOTENT
  string client_namespace
  string request_token
  string target_source_path
  string local_destination_path
```

All paths are absolute strings in v1. The local paths are interpreted by trusted
host `lmuxd`; target paths are sent to the target FILE service. One structured
FILE operation is active at a time in `lmuxd`. A second start request while one
is active returns `BUSY` and names the active operation ID in the diagnostic.

Start response:

```text
FILE_STARTED
  u64 file_op_id
  u8  kind          1=put, 2=get
  u64 expected_bytes_or_0
  u64 lmux_incarnation
```

Progress is asynchronous and may be sparse:

```text
FILE_PROGRESS
  u64 file_op_id
  u64 bytes
```

Completion and failure are unsolicited (`request_id=0`) and include the
operation ID. This prevents a terminal event from an operation created before
an HC2 reconnect colliding with a reused request ID on the new connection:

```text
FILE_DONE
  u64 file_op_id
  u64 bytes
  u8  sha256[32]

FILE_ERROR
  u64 file_op_id
  u32 code
  string message
```

The start request only creates the daemon-owned operation. Its request ID is
not the operation identity and the operation does not depend on the requesting
HC2 connection remaining open. Status and cancellation require its logical
owner (or its original connection for legacy operations) and the opaque `file_op_id`:

```text
FILE_STATUS / FILE_CANCEL
  u64 file_op_id

FILE_STATUS_TOKEN
  string client_namespace
  string request_token

FILE_STATE
  u64 file_op_id
  u64 lmux_local_conn
  u64 lmux_peer_conn
  u64 lmux_incarnation
  u64 bytes_transferred
  u64 total_bytes
  u32 error_code
  u8  kind
  u8  state             1=RUNNING, 2=DONE, 3=FAILED, 4=CANCELLED, 5=LOST
  u8  total_known
  string error
  string local_path
  string target_path
  u8  sha256[32]
```

For `FILE_STATUS` only, ID zero means "the current active operation". It is
diagnostic convenience only. Zero never selects an arbitrary terminal result
and is invalid for cancellation. Ambiguous START recovery uses
`FILE_STATUS_TOKEN`, so it also finds retained terminal operations.

The idempotent START variants return `FILE_STATE` directly. The key is the
pair `(client_namespace, request_token)`. Repeating a retained key with the
same direction and paths returns the original RUNNING or terminal operation;
it never creates a second transfer. Reusing a retained key with different
parameters returns `INVALID_ARGUMENT`. `lmux-mcp` uses its random MCP session
ID as the namespace and requires the agent to supply `request_token` before an
asynchronous START. The internal deduplication key is `(owner, namespace, token)`;
a namespace/token is not authorization. The resumed owner finds the same retained
operation, including after a lost START response. Another session's identical
strings are independent keys, not a way to disclose or adopt an old result.
Foreign status/cancel returns `NOT_FOUND` (or operator `BUSY`/`FENCED` if mutation
authority is absent). Repeating a retained START still requires current operator
authority; an idempotency token is not an acquisition or fencing bypass.

The on-wire `FILE_STATE` uses a fixed 96-byte prefix followed by the three
length-delimited strings; SHA256 occupies bytes 64..95. Terminal results are
retained in a bounded eight-entry daemon table. Once evicted, status returns
`NOT_FOUND` with an ambiguous-outcome diagnostic. Absence after eviction or a
daemon restart does not prove that START was never executed and must not cause
an automatic retry. Deduplication is guaranteed only while the keyed operation
is retained in the current daemon lifetime. Operation IDs are seeded per daemon lifetime, and the LMUX
connection IDs plus establishment counter identify the incarnation in which
the operation started.

PUT computes SHA256 from local bytes while streaming and verifies the target
FILE service's final digest. GET writes to a temporary host file in the
destination directory, verifies byte count and SHA256 from the target, then
renames the verified temporary file to the requested local destination. On FILE
failure, the active operation is reported with `FILE_ERROR`, temporary local
GET files are cleaned up best-effort, and `lmuxd` remains usable. Every terminal
path records state before clearing the active engine state.

For a new local GET destination, UID/GID come from the initiating HC2 socket's
Linux `SO_PEERCRED`, never from request arguments. The daemon-owned operation
retains this identity across disconnect/resume. For an existing regular
destination, atomic replacement preserves its UID/GID instead (including a
different owner's file); remote mode bits remain limited to `0777`. GET rejects
symlink/non-regular destinations and fails if the destination's existence,
inode or ownership changed during transfer. After size/SHA256 verification,
the temporary inode receives ownership (`fchown`), then mode
(`fchmod`), then `fsync`, before `rename`. Any of these failures prevents
publication and cleans up the temporary file. No parent-directory fsync is
performed: this is not a promise of rename durability across power loss.

This remains a trusted-local, daemon-authority path API, not per-peer filesystem
authorization. A root daemon can access arbitrary host paths for trusted local
clients. Parent path resolution and the final check/rename assume trusted
directory writers; the check does not eliminate adversarial path races. No new
UID/GID request parameters or filesystem sandbox are introduced. Legacy
`lmux get` writes through its own CLI process, not this daemon-owned GET engine;
FILE PUT and the target FILE protocol are unchanged.

`make test-file-get-identity` exercises GET publication, disconnect/resume,
overwrite, ownership/SHA failure cleanup, changed destinations, temporary-path
collision and symlink rejection with the test-only host driver. The separate
strict selector `make test-file-get-peercred` additionally forks real HC2 peers
with UID/GID 1000 and 1001 against the production root-owned `lmuxd`, followed by
fault-driver checks with peers 65534 and 65533. Run it only in an isolated
privileged Linux runner. Missing root privilege is `BLOCKED` (exit 77), never a
same-UID substitute. The production checks include detached completion before
authenticated resume, a root observer occupying the released HC2 slot, UID-only
and GID-only resume denials, root-owned and peer-owned destination replacement,
actual peer reads (or `EACCES` for root-owned `0600` output), and rejection of
forged UID/GID request fields. Fault-driver hooks are private to the harness;
none are compiled into the production daemon.

Structured-client disconnect does not abort an active FILE operation; it keeps
running under `lmuxd`. Authenticated resume allows status/token lookup, terminal
state recovery and authorized cancellation; async progress/DONE/ERROR go only to
the owner's current attachment with request ID zero. The original START reply
is never remapped to a new connection. Progress history is not replayed.
Terminal history is recorded even with no notification destination. Explicit same-owner cancel
closes the FILE stream, removes temporary local output, records `CANCELLED`, and
releases the single active slot. If OUTER/LMUX is lost during FILE transfer, the
operation becomes `LOST` with `TARGET_LOST`; it is never reconstructed in the
new incarnation. Daemon shutdown closes local descriptors and removes a local
GET temporary file, but naturally cannot preserve in-memory status across
daemon process death.

## Legacy Coexistence

The structured listener does not replace the existing control socket. Legacy CLI
clients and the structured client may coexist as independent local clients
subject to existing host operation serialization. The target wire, LMUX/2,
BOOT, FILE, PTY, unix-rendezvous, deployment, and private-exec target protocols
are not changed by this host API.
