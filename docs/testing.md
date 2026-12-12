# Software test suites

LMUX tests are split by feedback time and subsystem.  The split is only an
execution interface: it does not replace test executables, duplicate their
assertions, or reduce the historical `make selftest` coverage.

All targets in this document are software-only.  They use local processes,
Unix sockets/socketpairs, PTYs, FIFOs, and temporary files.  They do not open
the configured production lmuxd sockets or physical carrier devices.

## Current M3 software acceptance

The [stabilization acceptance report](m3-stabilization-acceptance.md) records
PASS for the fresh clean release gate, services/lifecycle/soak, stripped ARM
builds, repeated PTY tests, sanitizers, Go race and real MCP children. Both
strict HC2 identity and administrative authorization selectors actually pass
in a disposable root Linux VM, including cross-UID/GID denial probes.
CI execution itself is NOT_RUN. Historical implementation-session FAIL/BLOCKED
results below are preserved, not current unresolved acknowledgement semantics.

## HC2 UID/GID session acceptance

The strict process selector is `LMUX_SUP_IT_ONLY_HC2_PEERCRED=1`.
Build `build/host/lmuxd` and `build/host/test_supervisor_integration` normally,
then run the selector in an isolated Linux environment with root and
`setuid`/`setgid` privilege. For example, on a disposable CI runner:

```sh
make build/host/lmuxd build/host/test_supervisor_integration
sudo -n env LMUX_SUP_IT_ONLY_HC2_PEERCRED=1 ./build/host/test_supervisor_integration
```

`make test-hc2-peercred` exposes the same strict check without acquiring
privileges itself. Without root the binary exits **77 / BLOCKED**, not PASS.
Root with insufficient capabilities or UID/GID mappings fails the probes;
it never silently skips them. CI runs the strict selector with `sudo -n` on its
disposable Ubuntu runner, after the normal build.

The test uses the real host daemon and isolated supervisor/worker processes.
Each peer is forked, closes inherited HC2 descriptors, sets all real/effective/
saved credentials, verifies its UID/GID, and only then connects a new Unix socket.
The daemon reads Linux `SO_PEERCRED` normally. The peer deliberately knows the
complete valid resume credential; no credential fields are injected into the
daemon and secrets are never placed in arguments or logs.

For both attached and detached sessions, the probes independently test a bad
secret, UID-only mismatch (65534), and GID-only mismatch (65534), using 65533
instead if the original identity already equals 65534. Each denial is followed
by successful owner observation and authenticated resume with the original
UID/GID, checking that the credential and attachment remain intact. A correctly
authenticated second attachment must still receive BUSY. Session OPEN/CLOSE and
bounded-registry checks run in the same selector.

The ordinary unprivileged session/recovery selectors explicitly report the
privileged probes as SKIP and are **not**, by themselves, full M2.3 acceptance.
The strict selector may also run as guest root in a disposable Linux VM while
the VM monitor remains an unprivileged host process; production capabilities,
socket modes, wire protocols and test timeouts need not change.

## Inventory

### M3.4b retirement and foreground acceptance

```sh
make test-mcp-admin
LMUX_MCP_IT=1 go test -race ./cmd/lmux-mcp -run '^TestAdminProcess' -count=3 -v
LMUX_MCP_IT=1 go test ./cmd/lmux-mcp -run 'TestMCPGDBCritical|TestHC2LegacyEXEC|TestMCPOrdinaryEXECAndFILE|TestMCPMultiProcess|TestMCPProcessIntegration|TestMCPProcessHostileRuntime' -count=1 -v
```

The administrative selector now includes functional retirement, not the
historical M3.4a always-BLOCKED stub. `retirement_process_test.go` uses isolated
real processes and private barriers in `lmuxd-operator-test` to check:

- Two real MCPs, an ordinary cat, independent binary foreground CLI, FIFO
  handoff, real GDB critical admission denial, force/quarantine, separate
  acknowledgement, new MCP/foreground admissions and permanently fenced old GDB.
- Exact stdin/stdout/stderr, EOF and nonzero exit status; force does not interrupt
  existing foreground bytes. A late copy of the **actual original START reply**
  is injected on its original retired LMUX stream after a new START/slot reuse;
  neither the new execution nor immutable UNKNOWN record changes.
- A partial control record stopped after exactly one positive transport byte:
  acknowledge returns BUSY without changes. The original transaction settles
  once before retirement; its token cannot be reused after a fresh lease.
- Detached owner session GC: privately age detached sessions, run the production
  collector and refill all sixteen logical slots while the recovery record
  remains independently readable.
- Sixteen real critical resources retired in sequence. Target fixtures have
  atomic PID acceptance markers and are explicitly terminated via pidfd by the
  harness **after** retirement, not by admin. The seventeenth acknowledgement
  returns RESOURCE_LIMIT with its active pin intact and all history retained.
- Four foreground connections admitted while an ordinary MCP lease remains
  owned and unchanged, fifth EXEC refused; numeric foreign refs cannot control
  stdin/EOF/signal/release/attach/status and foreground cannot acquire a lease.
- A live unclassified resource conservatively blocks foreground even while its
  original authority remains valid; force preserves the recovery gate and
  resource-scoped retirement permits admission without relabelling that history.
- A real slow foreground CLI saturates the measured daemon TX to >=64000 bytes
  before either of two MCPs starts work. Both finish; draining the CLI gives
  exactly 2 MiB of zeros. A subsequent foreground cat observes LOST on worker
  replacement, not resurrection.

The existing ambiguous-target-START process case additionally acknowledges an
old-worker critical record with `exec_id=0`, retaining UNKNOWN/control ambiguity
without another START. Existing lost HC2 response, reconnect, SIGKILL, FIFO,
quarantine, FILE and fd/slot reuse selectors remain mandatory regressions.

Historical M3.4b implementation-session result (superseded by
[stabilization acceptance](m3-stabilization-acceptance.md)):

- PASS: `git diff --check`, `make host`, `make test-unit`, `go test ./...`,
  `go test -race ./...`, fourteen administrative process cases, three consecutive
  administrative race runs, and the focused M3.1–M3.3/HC2/FILE/stream/RPC suites.
- PASS: separate ASan/UBSan C daemon/CLI/driver and scheduler/client units;
  fourteen administrative cases plus ambiguous old-worker START with race-built
  MCP children. Sanitized STREAM_BASIC, STREAM_RECONNECT and HC2_FAIRNESS also pass.
- BLOCKED: strict privileged administrative selector, UID 1000 and unavailable
  passwordless sudo. No same-UID fallback; CI configuration is not acceptance.
- Aggregate `make test-services`: initially BLOCKED for missing default ash.
  The existing temporary `/tmp/opencode/m24-busybox/usr/bin/busybox` satisfies
  that prerequisite. A consistent-binary rerun then **FAILS** at the already
  tracked extended-PTY assertion `active builtin survives attach and live output
  is exact`, showing `^C` and prompt instead of the boundary token. No target PTY
  lifecycle fix or timeout increase was attempted. Full service/release gate is
  not declared green.
- Harness issues were distinguished from product failures: an earlier aggregate
  overlapped a rebuild and ran a new gate test with an old driver; `/tmp` filled
  during Go linking, so later compilation used `GOTMPDIR=build/host/go-tmp`
  (absolute path). A cumulative tool budget interrupted one selector batch;
  remaining stream/RPC/FILE selectors passed independently. These interrupted/
  mixed-build attempts are not counted as successful gates.

No public test opcode is added. Private test-driver commands freeze status
polling only for quarantined debug entries, report actual lane settlement,
age detached sessions, or inject saved old-stream data. They do not fabricate
terminal target evidence. Marker publication uses atomic rename; terminal
command evidence is not substituted for the separate operator FREE barrier.
Sanitizer executables must be invoked by **absolute path**, since the real RSP
fixture uses `os.Args[0]` as an absolute target EXEC path.

The slow-consumer test exposed a CLI batch-parser bug: read admission checked
space for one chunk, but a socket read could contain several frames. The parser
now leaves a complete output frame in bounded RX until its stdout/stderr queue
has room, rather than consuming and losing it on append failure. A deterministic
client unit test fills each sink and verifies byte retention and terminal-frame
ordering. No queue capacity or timeout was increased. A pre-existing zero-length
`memcmp(NULL, ..., 0)` in the term test helper was also guarded for UBSan; no
production PTY/term semantics changed.

`test_host_scheduler` now also checks ledger bounds/fail-before-mutation,
authority/no-implicit-force, active/retiring control, buffered stdin, RESET queue
capacity, matching uncertain ref/pin removal, preservation of unrelated pins,
unknown exec ID, and stale-ref callback isolation after active-slot reuse.

See [recovery retirement](recovery-retirement.md) for precise authority and
local-abandonment semantics. Privileged acceptance remains a separate strict
root/cross-UID gate; an ordinary same-UID run is not its substitute.

### M3.4a administrative process acceptance

```sh
make test-mcp-admin
make host
go test -c -o build/host/mcp-admin-test ./cmd/lmux-mcp
# Only on a disposable isolated Linux runner, never a production daemon:
sudo -n env LMUX_ADMIN_STRICT=1 build/host/mcp-admin-test -test.run '^TestAdminStrictAuthorization$' -test.v
```

`make test-mcp-admin-auth` exposes the same strict selector without acquiring
privilege. Non-root is **FAIL/BLOCKED**, not PASS or fallback to same-UID peers.
CI runs the compiled strict selector under root on its isolated Ubuntu runner.
The selector needs `/tmp/opencode` (pre-created by CI), setuid/setgid and local
Unix socket access. Root/capability/UID mapping failures remain failures.

`admin_process_test.go` drives actual CLI and C daemon endpoints. Functional
coverage includes FREE/idempotency, unchanged status generation, safe revoke,
old-generation fencing, FIFO admission guard, HC2 unknown-opcode denial, live
GDB BUSY, force/quarantine, separate functional acknowledgement and stale identity,
two real MCPs, first-RSP-byte transport barrier with no replay/cleanup,
offline/no-MCP status, bounded slow peers, framing, MCP SIGKILL, authoritative
terminal reconciliation and retained old-worker uncertainty.

The strict selector starts isolated production host/supervisor/worker processes,
holds a live debug pin with a waiting peer, then execs peers with distinct
kernel UIDs/GIDs (including foreign UID with root GID). Safe/force/acknowledge
and forged UID/GID/role text must return UNAUTHORIZED; generation, FIFO,
pin and EXEC diagnostics must remain unchanged. Root force then succeeds without
clearing quarantine; repeated fresh foreign connections test fd-reuse isolation,
including denied force/functional acknowledgement after fencing. A final root
acknowledgement of the same identity proves that authorization, not a defunct
BLOCKED implementation, prevented retirement. Logs include actual helper UID,
effective UID, GID and effective GID.
No production authentication bypass or public force hook is compiled for tests.

Historical local M3.4a verification: privileged acceptance was **BLOCKED** where `sudo -n`
requires a password. Do not equate functional tests or CI configuration with an
executed privileged PASS. The M3.4a sole-evidence retention blocker was removed
by the separate M3.4b ledger; current acknowledgement semantics are documented in
[mcp-admin](mcp-admin.md).

Recorded M3.4a session results (isolated software-only processes):

- PASS: `git diff --check`, `make host`, `make test-unit`, `go test ./...`.
- PASS: all eight `TestAdminProcess*` cases, also five consecutive suite runs.
- PASS: all eight cases with ASan/UBSan C daemon/CLI/test-driver binaries;
  sanitizer scheduler/debug/arbiter unit tests also pass.
- PASS: combined 24-case administrative/M3.2/M3.3 process selector; package race
  tests for debug/HC2/GDB MI/runtime/MCP.
- PASS: HC2 TRANSPORT, MULTI, SESSIONS, RECOVERY, FAIRNESS, OPERATOR;
  STRUCTURED CONTROL, RECONNECT, WORKER, DEPLOY; RPC_UNIX, STREAM_BASIC,
  STREAM_RECONNECT; FILE integration and LMUX integration.
- BLOCKED: strict administrative cross-UID selector explicitly failed its root
  prerequisite (UID 1000; `sudo -n` requires a password). CI wiring is not PASS.
- BLOCKED: aggregate `make test-services` stopped at PTY's missing host BusyBox
  ash prerequisite, after stream basic/cleanup and LMUX integration passed.
  Subsequent focused selectors were run separately. No PTY fix or budget change.

### M3.1 operator arbitration and fencing

Build with `make host`, then run:

```sh
env LMUX_SUP_IT_ONLY_HC2_OPERATOR=1 build/host/test_supervisor_integration
```

`make test-services` also runs this selector and builds its driver.
The production arbiter lives in `src/host/host_operator.c`; no test command or
environment-variable override is compiled into production `lmuxd`.

The harness launches real supervisor/worker/host processes. Its separate
`build/host/lmuxd-operator-test` links the same production host/runtime with
test-only wrappers around stream read/write and a private inherited socketpair.
Commands can block before the first control write, allow exactly one transport
byte, withhold a START reply after a marker proves target acceptance, block
stdin pumping, invoke the internal force primitive, or apply trusted generic
classification to a fixture known to be a plain cat/output helper. Ordinary
STATUS traffic wakes the host loop; no sleep approximates a dispatch boundary.
These hooks are not accessible through the 0777 HC2/legacy listeners.

The selector checks:

- No lease from HELLO/OPEN; one logical owner; read-only standby; mutation denial.
- FIFO A -> B -> C -> A, duplicate-ticket suppression, one successor admission
  guard and safe RELEASE BUSY while the existing control/unclassified EXEC lives.
- Force before dispatch: the prepared and two queued mutations each return
  FENCED once, with no marker/target effect.
- Force after one transport byte: the original immutable record finishes once,
  keeps its original reply origin and resource owner, and is not called rolled back.
- Host-buffered binary stdin is explicitly fenced, never replayed or converted
  to automatic EOF. Subsequent status reports fencing flags.
- FILE continues independently after admission/release and authenticated resume;
  neither the new operator nor a stale resumed generation can CANCEL another
  owner's operation.
- Worker replacement yields EXEC LOST. A separately accepted START with withheld
  reply reports TARGET_LOST/ambiguous, not cancellation. A new incarnation clears
  control uncertainty, but its unclassified recovery blocker remains until the
  fixture explicitly invokes trusted classification. A new START is denied first.
- SIGKILL of an idle client produces normal socket EOF/handoff. A new fd/slot
  attachment resuming its credential cannot inherit either its old generation or
  the new owner's publicly observable numeric generation.

`test_host_scheduler` additionally checks the arbiter core: eight attached peers,
seven waiters without duplicates, sixteen logical identities, sixteen generic
pins and explicit overflow, active callback guards, generation exhaustion with
no wrap, undispatched queued rejection with reply-reservation release, partial
control tracking, stale stdin purge, and recovery retained across reacquire/LOST.
The existing M2.4 budgets/partial-I/O/poll-capacity checks remain in the same binary.
Go `internal/hc2/operator_test.go` checks codec bounds, explicit negotiation,
exact binary envelopes, no automatic reacquire/retry, and connection usability
after a FENCED mutation.

M2 ownership/fairness fixtures that intentionally hand off while a known ordinary
cat/output process remains alive now use the **internal generic classification
hook**, never executable-name detection in production. Resumed owners explicitly
ACQUIRE before new mutations after handoff. Routing tests wait for the arbiter's
safe-boundary state rather than mistaking `exec_active=no` alone for permission.
The default unclassified-EXEC conservative blocker is independently tested.
The strict UID/GID identity-only selector still uses the normal production
daemon; authentication checks are unchanged and do not require a new VM run.

M3.2 adds MCP runtime standby/startup and owner.lock replacement (below).
M3.3 adds GDB-specific pins/quarantine (below); public forced unlock and
foreground-stream authority remain outside these stages.
The historical ash 1.37.0 extended-PTY attach failure is investigated separately
in [stabilization acceptance](m3-stabilization-acceptance.md), not assumed to be
an operator-arbitration regression.

### M3.2 real multi-process MCP isolation

```sh
make host
LMUX_MCP_IT=1 go test ./cmd/lmux-mcp -run 'TestMCP(MultiProcess|ProcessIntegration|ProcessHostileRuntime)' -count=1 -v
go test -race ./internal/mcpapp ./internal/hc2 ./cmd/lmux-mcp
```

`TestMCPMultiProcessIsolation` launches real MCP stdio processes against an
isolated production host/supervisor/worker. It checks startup without ACQUIRE,
private permissions/identities/journals, simultaneous calls, read-only standby,
ordinary EXEC independence (since M3.3), safe ownership-preserving handoff, foreign command/
FILE tokens, authenticated FILE resume through an explicit dropped-STATUS proxy
barrier, no duplicate START, FILE survival across EOF, SIGTERM, SIGKILL and fresh
process identity. No credentials are persisted or test-only daemon authority used.

`TestMCPMultiProcessCapacity` runs eight MCP processes, checks ninth HC2 rejection
without killing its MCP stdio server, then permits it after peer EOF.
`TestMCPMultiProcessGDBLocalLifetime` uses real MCP/MI subprocesses, a fake MI
executable and **two isolated targets**, deliberately not bypassing M3.1 to start
two target debuggers on one host. It checks distinct private sockets, 0600,
normal local-only cleanup without EXEC signal/release/EOF, peer survival, and
SIGKILL parent-death containment with pidfd exit barriers. It is not a claim of
multi-agent target GDB arbitration.

Runtime unit tests cover simultaneous creation despite a held legacy owner lock,
per-instance liveness locks, inode-pinned paths under ancestor replacement,
symlink/hardlink/traversal/public-directory rejection, foreign cursors, bounded
on-disk transcripts and the conservative 64-instance retention refusal without
deleting history. See [runtime policy](mcp-runtime.md) for offline archival.
`TestMCPMultiProcessReconnectAuthority` resumes A's FILE ownership while B owns
a live ordinary EXEC, then verifies a new admitted generation without changing
FILE ownership. A real-process hostile-base probe also verifies safe failure
without stdout noise or modification of foreign files.

### M3.3 debug critical resources and quarantine

```sh
make host
LMUX_MCP_IT=1 go test ./cmd/lmux-mcp -run 'TestMCPGDBCritical|TestHC2LegacyEXEC|TestMCPOrdinaryEXECAndFILE' -count=1 -v
go test -race ./internal/debug ./internal/hc2 ./internal/gdbmi ./internal/mcpapp ./cmd/lmux-mcp
```

These process fixtures launch real isolated host/supervisor/worker processes,
two real MCP stdio servers, **real gdb-multiarch MI subprocesses**, and a bounded
test-only x86-64 RSP peer over target EXEC stdio. The peer does not ptrace, touch
hardware, change target LMUX protocols, or replace a production target debugger.
Missing gdb-multiarch explicitly skips those cases, not full M3.3 acceptance.

Coverage includes:

- Pin registered behind a pre-dispatch write gate; safe rejection discards it.
- Accepted START with lost HC2 response: no duplicate START, retained quarantine.
- Accepted target START with withheld target response, followed by worker death:
  no known exec ID, persistent ambiguous resource even after replacement.
- Safe MI detach/explicit stop under FIFO yield, narrow cleanup admission,
  no unrelated START/MI bypass, terminal proof before pin resolution.
- Force after exactly the first `$` packet byte accepted by LMUX: no rollback
  claim, no subsequent old-generation bytes after unblocking, no synthetic EOF/
  interrupt, no automatic remote detach/signal/release, no foreign token authority.
- Idle authenticated resume (after an actual target-side memory-response ACK
  barrier), no second START/ACQUIRE; fenced resume remains quarantined.
- Real Ctrl-C through the same bridge followed by stopped-state observation.
- MCP SIGKILL and separate MI death, retained remote pin, local-only cleanup.
- Out-of-band isolated fixture termination followed by daemon terminal evidence:
  idempotent authoritative quarantine resolution, without public clear/unpin.
- Fixed pin exhaustion and four-EXEC exhaustion before new target effects;
  legacy START stays conservative; ordinary cat and FILE ownership coexist.

`lmuxd-operator-test` adds private inherited-fd barriers only; none are compiled
into production lmuxd or exposed through HC2. Its stdin gate locates the actual
packet `$` boundary, not a trailing startup ACK. The INFO/read-only STATUS barrier
precedes capacity probes; no START retries or timeout increases establish readiness.
Unit tests cover immutable-generation Go queues (including a newer app lease),
typed codecs, managed-pin refusal of generic unpin/reclassification, LOST/
ambiguous retention and terminal control-settlement conditions.

For actual race-instrumented MCP child processes:

```sh
go build -race -o /tmp/opencode/lmux-mcp-m33-race ./cmd/lmux-mcp
GORACE=halt_on_error=1 LMUX_MCP_IT_BINARY=/tmp/opencode/lmux-mcp-m33-race LMUX_MCP_IT=1 go test ./cmd/lmux-mcp -run 'TestMCPGDBCritical|TestMCPMultiProcessIsolation|TestMCPMultiProcessGDBLocalLifetime' -count=1 -v
```

The override is test-helper-only. ASan/UBSan arbiter/scheduler tests can be built
without replacing normal host binaries:

```sh
make HOST_DIR=/tmp/opencode/lmux-m33-asan HOST_CFLAGS='-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer' /tmp/opencode/lmux-m33-asan/test_host_scheduler
ASAN_OPTIONS=detect_leaks=1 /tmp/opencode/lmux-m33-asan/test_host_scheduler
```

See [the authority audit and lifecycle contract](mcp-debug-authority.md).

### M2.4 HC2 fairness

`make test-unit` includes `build/host/test_host_scheduler`, linked against the
production host/runtime code. It checks four-frame dispatch with buffered-only
continuation, partial headers and maximum frames spanning the RX byte budget,
unopened streams not being mistaken for EOF, seven-byte partial TX across frame boundaries, shared TX budgets
across repeated flush entry points, eight queued reply reservations, bounded
overflow, and internal events with a reused numeric ID not spending a required
reply's reservation.
It also checks SIGNAL's two-part reply reservation and the actual production
poll builder's capacity boundary.
It checks that explicit-detach orphan PTY RX releases credit, while a live
binding and daemon-owned EXEC output retain their exact buffered bytes.

The focused process selector (also in `make test-services`) is:

```sh
env LMUX_SUP_IT_ONLY_HC2_FAIRNESS=1 build/host/test_supervisor_integration
```

It uses real host/supervisor/worker processes in a private runtime directory.
Seven persistent flooders, including the highest slot, maintain eight-request
windows alternating STATUS and STATUS_DETAIL. Pipe counters count matched
responses (eight per notification), not sleeps or mere process survival.
The owner verifies 64 independent status round trips, ninth-client rejection,
256 KiB exact binary output and terminal autopoll, completed and live session
resume, FILE completion/byte equality, and nonblocking rejection of a FIFO
source. A file barrier holds a legacy EXEC transaction open on the one target
control lane while structured binary stdin/stdout must progress **before**
releasing that barrier.

A stopped-worker barrier separately delays target control replies while 16
requests saturate the lane/queue: nine are admitted and seven explicitly report
RESOURCE_LIMIT; every request gets exactly one checked response. A continuous
four-request window of external STATUS against another running EXEC must not
prevent internal polling from reporting the first EXEC's terminal state.
Finally the single-client `lmux stream` CLI runs full duplex under all seven
floods, checking 64 KiB binary stdin/stdout and 32 KiB distinct stderr, exit
status and EOF. Stage counters require every flooder to keep progressing.
An additional two-owner phase fills A's EXEC TX to at least 64000 bytes using
the daemon's legacy diagnostic counter (no timing assumption), then requires
B's exact binary echo and terminal state while A remains attached and unread.
A starts before detaching, B claims the vacant temporary controller, and A
resumes only as observer: the test does not grant concurrent mutation rights.

Use the existing HC2_TRANSPORT/MULTI selectors for slow-consumer fail-closed
isolation, duplicate IDs across connections and disconnect/fd reuse; HC2_SESSIONS/
RECOVERY for ownership, detached operation history, authenticated resume and
worker replacement; STRUCTURED_SCHEDULER/CONCURRENT, STREAM_BASIC/RECONNECT and
RPC_UNIX for their focused regressions. None of these needs the privileged
peercred VM when scheduler changes leave authentication untouched.

The 99-entry poll bound is structural, not a claim that a process test can
instantiate 99 simultaneous live LMUX streams (the core stream table is
smaller). The unit executable also exercises the exact production snapshot
builder with 99 real ready pipe fds: all must appear in poll, and a forked
100th insertion must abort with the capacity diagnostic (core dumps disabled).
The daemon process admission boundary is eight HC2 connections with a
rejected ninth; all active entries still pass through checked poll insertion.
Unexpected capacity exhaustion is diagnosed fatally instead of silently
dropping an endpoint.

Filesystem latency is outside scheduler work bounds. A local 16-sample,
256-KiB regular-file write/fsync/rename probe during M2.4 measured maximums
0.355/0.022/0.049 ms on this host's temporary filesystem. This is a local
filesystem microbenchmark, not instrumentation of production FILE syscalls or
a latency promise; slow disks/NFS may block arbitrarily longer.

The integration fixture writer retains its original byte pattern but writes
4096-byte blocks. Previously the 64-MiB cancel/idempotency fixtures made tens of
millions of one-byte writes, exceeding an external 100-second suite guard on
the test machine; this was fixture preparation, not a reason to raise LMUX
timeouts.

The PTY fixture requires host BusyBox ash: production intentionally recognizes
ash's editor termios, not dash/Bash. It uses `/usr/bin/busybox` or an explicit
`LMUX_TEST_BUSYBOX=/absolute/path/to/busybox`, and exits 77 / BLOCKED if absent.
The previous `/bin/sh sh -i` fallback was invalid and could not exercise the
ash-specific attach assertions. A temporary extracted host BusyBox is sufficient;
no system installation, VM or target PTY lifecycle change is needed.
The supervised-respawn check drains output to read EOF rather than requiring
POLLHUP while the client's write half is still open; this matches the existing
host endpoint half-close contract.

The legacy FILE integration fd baseline now waits for the daemon's explicit
idle FILE endpoint state before sampling, rather than counting a just-completed
PUT's transient binding fd. The observed false failure was host fd count
10 versus a transient baseline of 11, with zero temp files and unchanged target
fd count. The final check uses the same idle barrier, not a longer sleep.

Historical extended-PTY caveat: with the temporary Debian BusyBox ash 1.37.0
fixture, the full PTY suite passed after orphan-credit cleanup, but a repeat
also failed `active builtin survives attach and live output is exact` with
`^C`/prompt instead of the FIFO-read builtin's output. This is not a stable
green result for the entire additional PTY suite. The target's ash/TIOCSIG
idle-editor recognition was not changed; follow-up investigation is recorded
in Project knowledge. The HC2/EXEC/FILE/stream/RPC focused acceptance results
must not be confused with resolution of that attach-boundary failure.

The stabilization fixture holds an open FIFO writer without data/EOF until the
new stream is **OPEN**, not merely assigned `last_stream` (which happens when
OPEN is sent). Thus the builtin cannot finish and return to the idle editor
before target attach. `LMUX_PTY_IT_ONLY_BUILTIN=1` runs setup/editor checks and
this exact-output assertion, then exits through normal child/fd cleanup:

```sh
LMUX_TEST_BUSYBOX=/absolute/path/to/busybox LMUX_PTY_IT_ONLY_BUILTIN=1 build/host/test_lmux2_pty_integration
```

Do not release the FIFO after local `connect()` alone: it acknowledges the host
listener backlog, not the target callback. Detached output is intentionally not
replayed, and idle-editor attach intentionally resets the partial input line.
See the causal trace and repeat counts in the stabilization report.

Sequential PTY churn also waits for the previous stream's close ACK before a
new OPEN; local socket close alone does not establish that boundary. The
scheduler executable includes a real-child/pipe-barrier regression for master
EIO before the child opens its slave: accepted OPEN must survive, then deliver
exact startup output. The collector defers EIO terminal decisions to the
existing runtime POLLHUP/child-reap guard, rather than inventing a timeout or
closing a still-live starting child.

The following timings were measured on the B2.1 development host on
2026-10-23.  They are wall-clock observations, not timeout budgets.  A warm
cached run will differ from a clean build and from another machine.

| Existing suite | Kind and coverage | Production subsystems | Build needed | Process/resources and isolation | Focused selector | Measured execution |
| --- | --- | --- | --- | --- | --- | ---: |
| `test_protocol` | C unit: CRC-16, COBS, SHA-256, LXF record bounds | framing, LXF | host C | none | executable | 0.001 s |
| `test_lmux2` | C unit: LMUX/2 codec, handshake, streams, flow control, limits and stale traffic | LMUX/2 | host C | in-process connection pair | executable | 0.004 s |
| `test_carrier` | C unit: fd/unix/TTY carrier, partial I/O, reconnect, names, LMC1 codec and RAW demux | carrier, strict TTY, LMC1 | host C | unique `/tmp/lmux-carrier-test-*`, Unix socket, pseudo-TTY | executable | 0.001 s |
| `test_dirty` | C unit: DIRTY record codec, parser, CRCs, fragmentation, windows, ordering, retransmit, wrap and failure bounds | DIRTY carrier adapter | host C | in-process deterministic virtual time | executable | measured in the B3 report |
| `test_dirty_integration` | process integration: two adapters through a fault-injecting Unix proxy | DIRTY adapter, partial I/O and backpressure | host C | forked peers and private socketpairs; no device paths | executable / `make test-dirty` | measured in the B3 report |
| `test_dispatcher` | C unit: dispatcher IPC envelope, bounded C1/D1/escape parser and termios output transform | UART dispatcher | host C | in-process | executable / `make test-dispatcher` | measured in B4.1 report |
| `test_dispatcher_integration` | process integration: real dispatcher on PTY with `OPOST/ONLCR`, exact physical records and console restoration | UART dispatcher, TTY lifecycle | host C | private PTY and `SOCK_SEQPACKET` socket | executable / `make test-dispatcher` | measured in B4.1 report |
| `test_supervisor` | C unit: LMS1 message codec, proxy rings, fd hygiene and storage helpers | supervisor helpers, storage | host C | fork/pipe and unique temp directory | executable | 0.001 s |
| `test_link` | C unit: CRC32C, OUTER golden vectors, HELLO, sequence/error recovery and BOOT interleave | OUTER/1, BOOT | host C | in-process endpoints | executable | 0.001 s |
| `test_zeromux` | C unit/component: probe, marker parsing, sender/install/error paths | Zeromux/bootstrap | host C | child shell, pipes/socketpairs | executable | 5.634 s |
| `test_lmux_client` | C unit: terminal filter, carrier snapshot/fallback, modal commands, paths and progress helpers | `lmux` client | host C | captured local fds and socketpairs; failed local socket connects only | executable | 0.001 s |
| `go test ./...` | Go unit/component: HC2, MCP application, GDB/MI and bounded RSP/debug paths | HC2, MCP, GDB | Go host cache | `t.TempDir`, fake GDB subprocesses and local Unix sockets | Go package or `-run` | 0.214 s warm/cached |
| `test_lmux2_integration` | process integration: host/target LMUX, endpoint exchange, delayed peer/reconnect | LMUX/2, generic streams | host binaries | unique temp directory and Unix test carrier | executable | 56.870 s |
| `test_lmux2_pty_integration` | process integration: PTY durability, detach/reconnect, flow and cleanup | PTY, LMUX/2 | host binaries | unique temp directory, Unix sockets and FIFOs | executable | 7.557 s |
| `test_lmux2_file_integration` | process integration: FILE transfers, abort/reconnect/commit and CLI | FILE, LMUX/2 | host binaries | unique temp directory, Unix sockets and files | executable | 2.640 s |
| `test_supervisor_integration` default | full process regression: carrier, OUTER, worker, BOOT/deploy, services, recovery and in-suite soak loops | supervisor/worker and all host services | host binaries | each scenario uses `mkdtemp`; local Unix carriers and child processes | executable | 337.961 s to the recorded pre-change stream timeout; see Harness findings |
| supervisor carrier B1 filter | named endpoints, strict TTY/standby, missing primary/standby and status | carrier manager, supervisor | host binaries | unique temp resources and two Unix test carriers where needed | `LMUX_SUP_IT_ONLY_CARRIER_B1=1` | 2.295 s |
| supervisor carrier B2 filter | LMC1, RAW round-trip/recovery, administrative release/resume, lost administrative ACK and partial completion, ambiguous COMMIT, old-link loss, BUSY/unavailable | carrier, LMC1, OUTER/LMUX reconciliation, structured EXEC continuity | host binaries | unique temp resources and independent Unix test carriers | `LMUX_SUP_IT_ONLY_CARRIER_B2=1` | 17.0 s |
| supervisor carrier B4 filter | DIRTY bootstrap corruption, lost COMMITTED/QUERY recovery, console noise inside DATA, lost ACK/retransmit, explicit retry failure | DIRTY carrier handover, OUTER/LMUX reconciliation | host binaries | real host/supervisor/worker and deterministic private socketpair proxy | `LMUX_SUP_IT_ONLY_CARRIER_B4=1` | measured in the B4 report |
| supervisor lifecycle filters | first-contact loss, OUTER fault, reconnect, worker replacement, deploy and install/restart | OUTER, supervisor, worker, BOOT | host binaries | real local processes and unique Unix carriers | `LMUX_SUP_IT_ONLY_*` selectors used by `test-lifecycle` | 3.336 s for isolated structured reconnect |
| supervisor service filters | private/structured EXEC and generic stream basic/cleanup/reconnect | EXEC, HC2, streams | host binaries | real local processes and unique Unix sockets | `LMUX_SUP_IT_ONLY_*` selectors used by `test-services` | 49.248 s for isolated private EXEC; 8.881 s for isolated stream basic |
| MCP process integration | real lmuxd supervisor/host plus MCP stdio client, EXEC and FILE calls | MCP, HC2, EXEC, FILE | host binaries and Go | `t.TempDir`, explicit Unix sockets and runtime directory | `LMUX_MCP_IT=1` | 1.794 s isolated |
| lifecycle recovery loop | 20 carrier/worker recovery cycles with PTY and EXEC reconciliation | supervisor, OUTER, worker, PTY, EXEC | host binaries | unique temp resources; repeated real processes | `LMUX_SUP_IT_ONLY_LIFECYCLE_LOOP=1` | 95.647 s |
| EXEC lifecycle loop | repeated start/drain/release and stdin-close cycles, fd leak check | structured EXEC, HC2 | host binaries | unique temp resources; real processes | `LMUX_SUP_IT_ONLY_EXEC_LIFECYCLE=1` | 5.172 s |
| FILE worker torture | worker death during 8 MiB FILE put and fresh transfer after replacement | FILE, worker lifecycle | host binaries | unique temp resources and files | `LMUX_SUP_IT_ONLY_FILE_WORKER=1` | 5.099 s |
| mixed-service soak | 12 mixed PTY/FILE/EXEC/unix cycles across carrier, worker and peer restarts | full service reconciliation | host binaries | unique temp resources and real processes | `LMUX_SUP_IT_ONLY_MIXED_SOAK=1` | 24.057 s |

No test target requires an ARM binary.  ARM cross-builds remain part of release
verification.  The measured clean builds were 29.264 s for `make host` and
10.455 s for `make target`; `make clean` itself took 0.076 s.

Measured target-level results after the split were:

| Target | Result | Observed wall time |
| --- | --- | ---: |
| `make test-unit` | pass, steady-state build and Go cache | 5.849 s |
| `make test-carrier` | pass, warm binaries | 9.307 s |
| `make test-lifecycle` | pass | 33.778 s |
| `make test-services` | pass, including MCP process integration | 203.351 s |
| `make test-soak` | pass; this verification run also rebuilt changed prerequisites | 176.164 s |
| `make verify-release` | pass from clean tree artifacts through stripped ARM binaries | 472.769 s |

The supervisor executable also retains direct opt-in selectors for private
EXEC EPIPE, concurrent EXEC, scheduler behavior, multi-reconnect,
multi-worker replacement, upload/deploy fault injection, stream reconnect,
and composed recovery sequences.  The existing `agent-scripts/repeat-*.sh`
and `agent-scripts/phase1-stability.sh` remain available for larger external
repeat counts.

## Make targets

| Target | Contents | Intended use |
| --- | --- | --- |
| `make test-unit` | all nine C unit executables plus ordinary `go test ./...` | fast local validation; the opt-in MCP process test remains skipped |
| `make test-dirty` | DIRTY unit suite and two-process deterministic fault proxy | shortest DIRTY framing/reliability loop |
| `make test-dispatcher` | dispatcher unit/PTY tests plus real host/supervisor/worker DIRTY handover and emergency console CLI | console-aware UART development |
| `make test-carrier` | carrier and DIRTY unit suites, adapter fault proxy, B1 named endpoint/standby, B2 RAW and B4 DIRTY handover process groups | normal carrier development |
| `make test-carrier-switch` | B2 RAW plus B4 DIRTY switch/recovery process groups | quickest process-level switch/recovery check |
| `make test-carrier-soak` | adapter fault proxy and B2/B4 switch groups repeated `CARRIER_SOAK_RUNS` times (default 5) | repeated carrier recovery qualification |
| `make test-lifecycle` | supervisor unit plus first-contact loss, OUTER fault, reconnect, worker replacement, deploy, and install/restart process checks | supervisor/OUTER/worker changes without unrelated service suites |
| `make test-services` | LMUX generic, PTY and FILE process suites; private/structured EXEC; stream basic/cleanup; GDB/HC2 Go tests; opt-in MCP process integration | service, HC2, MCP and debugging work |
| `make test-soak` | repeated carrier switching plus EPIPE/concurrent/multi-session, lifecycle, EXEC, FILE, mixed-service and Go RSP backpressure stress | milestone and pre-acceptance stress; default `SOAK_RUNS=1` because individual scenarios contain their own loops |
| `make selftest` | the historical complete default C/Go suite and version consistency checks | unchanged compatibility/full default gate |
| `make verify-release` | canonical clean software release gate | fail-fast release/milestone verification, without hardware |

`SOAK_RUNS` and `CARRIER_SOAK_RUNS` must be positive integers.  Invalid or
zero values fail rather than reporting a false pass.  Larger external repeat
campaigns are intentionally opt-in, for example:

```sh
make test-soak SOAK_RUNS=3 CARRIER_SOAK_RUNS=10
agent-scripts/phase1-stability.sh
```

The opt-in tests are not silently added to `selftest`.  In particular,
`LMUX_MCP_IT`, concurrent/multi-session supervisor selectors, and the external
repeat scripts keep their previous opt-in status.  The default supervisor run
inside `selftest` already includes one execution of its lifecycle, EXEC, FILE,
and mixed-service loop tests.

`verify-release` runs, in order and fail-fast:

```sh
sh scripts/check-shell.sh
git diff --check
make clean
make host
make selftest
go test ./...
make target
make strip-target
```

Recursive Make invocations are sequential.  `selftest` reuses the preceding
host build, and `strip-target` reuses the preceding target build.  The explicit
second Go command is retained because it is part of the canonical gate; it
normally uses the populated build-local Go cache.

## Selection policy

| Change area | Fast checks | Focused process checks | Full gate required |
| --- | --- | --- | --- |
| Carrier framing | `make test-unit` (or `build/host/test_carrier`) | `make test-carrier` | at carrier milestone completion or when OUTER boundaries may change |
| LMC1/switching | carrier unit test | `make test-carrier-switch`; use `test-carrier-soak` for recovery repetition | at switching milestone completion |
| Supervisor lifecycle | supervisor/link/carrier unit tests | `make test-lifecycle` | for cross-subsystem lifecycle milestones |
| FILE/EXEC/PTY | affected C or Go unit/package tests | `make test-services` and relevant lifecycle selector | when lifetime/reconciliation semantics change |
| MCP/HC2 | affected Go package tests | `make test-services` (explicitly enables MCP process integration) | for protocol-facing or release changes |
| Test harness | affected executable/target | run every target whose selection or cleanup changed | when `selftest` or release orchestration changes |
| Release | `make test-unit` is only preliminary | affected integration and required soak targets | `make verify-release` |

During development, select tests by the changed subsystem and expand based on
actual cross-subsystem risk.  A full gate is not required after every file
edit.  At milestone completion, run the affected integration groups and the
necessary recovery repeats.  Before hardware acceptance or release, run a
clean `verify-release` plus the soak/torture groups relevant to the milestone.

For DIRTY carrier development, the minimum normal loop is:

```sh
make test-unit
make test-carrier
```

`make test-dirty` is the shorter adapter-only loop. Its process executable uses
two forked peers and a private Unix socketpair proxy. The proxy deterministically
inserts console garbage (including inside an encoded DATA record), drops a
fragment and an ACK, duplicates a fragment, and splits every read/write. It
compares all 8192 bytes in both directions and separately checks explicit peer
disappearance failure. No B3 target opens a TTY or hardware path.

Use `make test-carrier-switch` while iterating on process handover. The B4
filter uses real host lmuxd, target supervisor and worker processes. Its proxy
corrupts the first bootstrap record, drops COMMITTED, injects console bytes
inside a DIRTY DATA record, drops an ACK, and verifies QUERY recovery,
selective/full retransmission, worker continuity and post-handover structured
EXEC. A second scenario blackholes all DIRTY data and requires an explicit
`committed-but-down` result instead of a shortened live OUTER stream; its
companion closes the candidate immediately after COMMIT and requires the same
authoritative, non-rollback state. Finish a
carrier milestone with `make test-carrier-soak`, `make test-lifecycle`,
`make test-soak`, and `make verify-release`.

## Isolation and failure behavior

Focused targets deliberately run serially.  Process suites create unique
runtime directories with `mkdtemp`/`t.TempDir`, pass explicit carrier and
control socket paths, and clean child processes and temporary files.  They do
not discover or connect to a running production lmuxd.  No target enables
parallel process scenarios; do not add parallel execution until shared fd,
socket, and child cleanup have been audited.

Every test executable is an explicit Make prerequisite.  If it is missing,
Make rebuilds it; a missing source/tool or failed build is an error.  Recipe
commands and soak loops propagate the first nonzero status.  A selector count
cannot be zero, so a target cannot pass without actually executing tests.

## Harness finding from the audit

The observations below are historical. The later
[M3 stabilization report](m3-stabilization-acceptance.md) records freshly
executed gates and causal fixes, including PTY startup EIO and DIRTY's final
ACK still buffered after sender exit. `test_dirty_integration` now exercises
that final-ACK boundary explicitly: process exit is not socket EOF/drain.

The pre-change full supervisor timing run failed after 337.961 s in
`stream_cli_basic`: the diagnostic reported `in_pos=262144` and
`out_len=262144`, followed by a wait timeout.  The same focused scenario
passed immediately afterward in 8.881 s.  It failed once more after a long
services sequence, then again passed in isolation.  The FILE process suite
also failed its `bulk file does not starve PTY` assertion once and passed an
immediate isolated rerun in 2.610 s.  The first release-gate attempt stopped
on the PTY `continuous producer detaches` assertion with a stream left in
`LOCAL_CLOSED`; the immediate isolated PTY suite passed in 7.413 s, and the
next complete release gate passed.

Two existing Go debug tests exposed asynchronous observation races during the
audit.  `TestDebugSocketPathLifetimeAndEndpoint` read status before the
explicit RSP accept event; the test now waits on the session's `connReady`
event instead of polling timing.  A separate
`TestDebugConnectingRSPCloseThenTargetSelectErrorWins` failure lost its
secondary close diagnostic when target-select error publication won the
race; the focused test subsequently passed 10/10 without changes and remains
an open production-diagnostic ordering issue.

Failed process runs also left some unique `/tmp/lmux-*` directories, although
no failed-run lmuxd, `lmux stream`, or `cat` process remained alive.  Successful
runs use unique paths and did not collide with these directories, but failed
path cleanup should be tightened separately.

No timeout, retry budget, buffer, or production behavior was changed to hide
these findings.  Treat the stream, FILE fairness, PTY detach, target-select
diagnostic, and failed-path cleanup observations as sequence/load-sensitive
issues until independently diagnosed; a later successful full gate
demonstrates gate status but does not erase them.

## Continuous integration

GitLab push and merge-request pipelines and the GitHub push-mirror workflow use
the same entrypoint:

```sh
sh scripts/ci-check.sh
```

The entrypoint checks shell syntax and `git diff --check`, builds the host,
runs `test-unit`, `test-carrier`, `test-structured-dirty`, and the focused USB
regression, then builds and strips the ARM target binaries.  `test-unit`
already runs `go test ./...`, while `test-carrier` already includes the
dispatcher unit and process regressions, so CI does not run either group a
second time.  The final artifact check requires the target runtime binaries to
be stripped, statically linked 32-bit ARM executables marked for the soft-float
ABI.

The jobs need a native C toolchain, Go 1.25 (from `go.mod`), `file`, and the
GNU ARM EABI soft-float compiler and binutils.  Process tests use private Unix
sockets and child processes inside an ordinary unprivileged CI job; they do
not require serial devices, USB access, or a hardware runner.

Successful jobs retain the host runtime tools and stripped ARM runtime tools
for seven days.  These are diagnostic CI outputs, not release or
hardware-accepted artifacts.  Normal CI deliberately excludes
`verify-release`, `test-services`, soak/recovery repetition, deploy, release,
and hardware acceptance; those targets remain available for explicit gates.
