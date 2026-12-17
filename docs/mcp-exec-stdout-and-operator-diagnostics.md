# MCP stdout ordering and operator diagnostics

## Scope and result

Worktree: `/home/minisrv/WC/SourceCode/lmux-mcp-investigation`, baseline
`8af85d12`. The previous release investigation and its private process fixtures
are preserved. This follow-up repairs Go MCP output registration and presents
voluntary operator release separately from command execution/release.

No C production code, wire opcode, HC2 error code, blocker bit, operator arbiter,
target lifecycle, recovery ledger or Rust host implementation was changed.
No production daemon/socket/runtime, `/dev/ttyACM0`, hardware, launcher or main
checkout was accessed for runtime testing. No commits, tags or pushes.

## 1. Original failure and deterministic reproduction

The [release investigation](mcp-exec-release-investigation.md) retained the
failed repeated process runs: short `/bin/uname -a` commands reached DONE/exit 0
but their MCP transcripts sometimes lacked stdout. Those historical failures
remain failures; the original lifecycle conclusion (bounded host history,
not a demonstrated EXEC capacity leak) is unchanged.

`TestMCPStdoutBeforeStartReturn` uses real isolated C supervisor/worker/host
processes and the real Go HC2 reader/application dispatcher. A private Go
adapter holds **only the return to the START caller**, after the real request
already received its reply. It does not reorder, replace or drop wire frames.
The reader remains free to dispatch OUTPUT and DONE.

Before any production fix, the deterministic test failed:

```text
HC2 START received request=6 ref=1; caller return held
stdout bytes=106 ref=1 registered=false
state=4 ref=1 registered=false
stdout dropped before START caller return: got "" (0 bytes), want ... (106 bytes)
```

Log: `/tmp/opencode/mcp-stdout-boundary-before.log`. This was not an inference
from a flaky repetition: the real 106-byte output arrived at the application
dispatcher before registration, and the transcript was empty.

After the fix, the same boundary reports `registered=true` for stdout and DONE,
and verifies the exact local `/bin/uname -a` bytes from the returned initial
cursor. It also checks that the late START caller does not overwrite DONE.
The test has no sleeps, target START replay or larger timeout.

The deterministic application boundary lives inside the Go test process;
the separate repetitions additionally launch two **real MCP stdio processes**.
This distinction is intentional, not a claim that a fake daemon replaced C.

## 2. Source audit and root cause

### Wire and target order

* Target `service_exec.c:pump_child_output` maintains separate bounded stdout/
  stderr buffers, partial-write cursors and LMUX stream credit. Pipe reads do
  not invent strings or merge the streams. `maybe_done` distinguishes process
  exit from completed output.
* C `host_control.c:exec_handle_record` receives target START_REPLY, binds the
  target ID to the allocated host ref and queues HC2 EXEC_STARTED before the
  structured table's data pump reads those newly identified output streams.
  New-command OUTPUT before its START response is not the supported C ordering.
  Events for already existing commands can legitimately precede another START.
* `host_control_structured.c:hc2_exec_read_stream` checks destination TX capacity
  before consuming bounded output chunks. The single C event loop and existing
  reply reservations retain backpressure.
* `hc2_exec_queue_final_if_ready` gates terminal delivery on authoritative
  stdout/stderr drain and destination capacity. A target terminal sample can
  precede host output drain internally; the external DONE event cannot be used
  as an early output EOF. STATUS during pending drain reports BUSY.

No C misordering was needed to reproduce the loss.

### The broken local transition

`internal/hc2.Client.readLoop` previously sent a correlated EXEC_STARTED to a
buffered request channel, then immediately continued dispatching subsequent
OUTPUT/DONE frames. Sending the reply did **not** establish that the waiting
`toolCommandStart` goroutine had processed it.

`cmd/lmux-mcp/main.go:toolCommandStart` used to create its command and install
`execRefs[ref]` only after `OperatorMutation` returned. `ExecOutput` looked up
that map and discarded an unknown ref; `ExecState` likewise could not update a
not-yet-registered command. Thus legal wire order became:

```text
START reply -> buffered request channel
OUTPUT -> ExecOutput -> unknown ref -> discard
DONE -> ExecState -> unknown ref
START caller wakes -> NewCommand -> register ref -> initially RUNNING
```

A second local boundary also needed correction: `initial_cursor` used the
session's **current** next-event position at tool return. Even retained output
could then lie before the cursor if it arrived before START returned. The
cursor must be pinned at command creation, not after output has arrived.

These are presentation/registration lifetimes, not operator authority, C host
slot identity or target execution identity.

## 3. Minimal production changes and bounds

### Request-scoped registration, no early-output queue

`internal/hc2` adds `OperatorMutationRegistered` and an internal request-scoped
registrar. The existing pending-request entry owns its registrar and reply
channel. For the correlated non-ERROR response, the reader:

1. removes exactly that request from the pending map;
2. invokes its registrar in wire order;
3. only then delivers success to the waiting caller and reads the next frame.

Ordinary START passes a registrar which validates EXEC_STARTED/ref, verifies
the current app connection and absence of an existing mapping, creates the
command, binds its ref and records initial state. The START caller no longer
performs a late initial-state update.

There is **no** early OUTPUT buffer, global unknown-ref adoption, worker loop,
new request replay or additional asynchronous authority. The already-existing
per-request four-element channel capacity is unchanged. Byte storage remains
the existing bounded HC2/LMUX queues and transcript retention budget; inline
registration naturally backpressures the same reader while local metadata is
created.

Registrar execution does not hold `Client.mu`: application code can query
Closed without a lock inversion. A per-request mutex serializes registration
against cancellation/write failure. Either cancellation disables the registrar
before entry, or cancellation waits for the entered registrar to finish.
Consequently no registrar mutates the application **after** its request returns.
Callbacks must not make synchronous requests on the reader they run inside.

Failure to decode/register/create the transcript closes that HC2 transport and
returns an explicit error, never a successful START with dropped output.
Registration is skipped for ERROR replies and abandoned requests. Accepted
remote outcomes on cancellation/transport failure remain potentially ambiguous;
they are not automatically restarted or killed. If registration already ran,
its command remains discoverable in the local command list.

### Command lifetime and byte delivery

`Session.NewCommand` pins `Command.InitialCursor` under the session mutex,
before any command event. START returns that immutable cursor and a fresh state
snapshot; early DONE is not overwritten by RUNNING.

The reader appends OUTPUT exactly once, in per-connection frame order. Existing
output-buffer copies and transcript encoding preserve all bytes, including NUL
and invalid UTF-8. Existing retention overflow still reports CURSOR_EXPIRED;
the retention budget was not increased. DONE does not delete the transcript.
Explicit RELEASE still removes the token only after its target acknowledgement.

Correlation belongs to one request/client, not just a numeric ref held in a
global pending-START variable. Cancellation removes that exact pending request.
Late replies cannot register against a subsequent request, and duplicate refs
cannot replace a command mapping. Existing owner/session/generation checks on
every mutation are unchanged. Reconnect still resumes the original logical
session without mutation replay; it does not promise lossless replay of output
destroyed by transport failure. LOST and explicit RELEASE retain their existing
distinct meanings, and do not deliver later frames into a reused token.

## 4. MCP-facing operator release semantics

The existing tool output schema is an open object; no fixed output schema or
in-tree code consumes the formerly optional `operator_release` string as a
machine-parsed BUSY message. Its type remains string; normal mutating results
now use:

* `operator_release="released"`: release ACK succeeded, or current status proves
  this instance no longer owns that lease without fencing/recovery uncertainty.
  This does not claim that some other client's lease is FREE.
* `operator_release="deferred"`, `operator_release_reason="RETIRING"` and a
  short explanatory `operator_release_message`: the tool operation completed,
  but safe relinquishment of this still-owned lease is pending retirement.
  No command replay or force unlock is required for this transient condition.
* `operator_release="error"`, `operator_release_error` and
  `operator_release_blockers`: an unresolved/error condition remains explicit.
  The raw HC2 denial, including its original diagnostic mask, is preserved.
  The numeric blocker field is the observed status snapshot, not an atomic
  replacement for the error-time diagnostic.

An actual EXEC_RELEASE failure still returns a tool error without
`released:true`; its token/ref/transcript remain available. Idempotent release
of a missing local token does not acquire or relinquish a lease and does not
pretend to have acknowledged a foreign EXEC.

### Conservative transient classification

Only all of the following permit benign deferral:

* actual HC2 code BUSY;
* the exact supported C diagnostic `operator denied code=6 blockers=0x4`;
* a fresh read-only operator status confirming OWNER, the same nonzero lease
  generation, OWNED/YIELD_PENDING, no flags, and blockers either pure RETIRING
  or already zero;
* the same live app client/generation, not shutting down;
* less than five seconds since the first pending release for this generation.

ERROR has no binary blocker field. The exact diagnostic match is deliberately
conservative supplemental recognition, not a new wire contract or authority
source. Changed/unknown diagnostic text remains an error. GUARD, CONTROL,
QUEUED, PIN, EXHAUSTED, unknown bits, mixed masks, FENCED, recovery-required,
unexpected codes and failed status confirmation are never automatically
relabeled pure RETIRING.

The five-second value is a **diagnostic escalation threshold**, not a changed
transport timeout, release barrier, force permission or mutation retry budget.
Prolonged pending release becomes an explicit unresolved error; safe attempts
continue under the unchanged current generation until settlement or loss of
authority. This tracks pending relinquishment age, not proof that one specific
stream has made no progress.

### Scheduling and observability

The existing main starts `maintainOperator` before serving MCP requests. Its
250-ms loop attempts only safe lease relinquishment while `hc != nil` and the
stored generation remains nonzero, under the same per-instance admission mutex.
Busy retains that generation; retirement clearing permits a later ACK or
normal FIFO handoff. No new retry loop, timeout or force action was added.
Scheduling is not a guarantee of eventual FREE: a dead/disconnected MCP, a held
mutating tool, continuing blockers or lost authority can prevent completion.

`lmux_status.operator_lease` adds current observed global/session state,
decimal-string generations, the last release classification, pending age,
safe-retry scheduling and raw diagnostics. It remains standby/read-only.
The embedded typed status preserves existing fields and integer serialization.
`last_release` is historical; `state` is the current C observation. Raw BUSY
also remains in the bounded OPERATOR_RELEASE_BLOCKED journal.

Non-START debug/MI result shapes were intentionally kept unchanged; their
critical pins and authority admission are untouched.

## 5. Executed tests and evidence

Evidence prefix: `/tmp/opencode/mcp-stdout-`.

* Deterministic before-fix boundary: **FAIL**, zero/106 bytes, unknown ref.
* After-fix boundary: PASS three initial repetitions, two expanded repetitions,
  then ten final repetitions with exact stdout, creation cursor and final DONE.
* Combined final process selection `^(TestMCPStdout|TestMCPExecRelease)`,
  `-count=10`: **PASS**, all 80 top-level cases (42.878 s).
  This includes 100 exact uname commands in the retained two-MCP capacity test,
  80 binary fixture executions with 32769-byte stdout and 49157-byte stderr,
  immediate output/DONE behind the caller gate, command/ref slot reuse,
  rejected START without a token, foreign tokens, live neighbouring EXEC,
  disconnect/resume/foreign numeric RELEASE, both RETIRING boundaries, START
  deferral and deterministic normal release ACK.
* Unit tests cover registrar failure/transport close, cancellation and late
  replies, ERROR replies without registration, lock reentrancy for Closed,
  initial-cursor retention, mask/code/flag/fencing/recovery classification,
  artificially aged unresolved retirement (no sleep), and preservation of the
  token on failed EXEC_RELEASE.
* `go test -race ./...` with isolated dot-prefixed Go temporary directory: PASS.

Historical development failures are not relabeled PASS:

* Adding lease fields to non-START debug results initially broke an existing
  exact memory-read shape assertion. The change to that debug path was reverted;
  its assertion was not weakened (`mcp-stdout-operator-unit.log`).
* One whole-module race command accidentally traversed concurrently generated
  cgo sources under a non-dot Go temporary directory inside the module. Product
  packages passed, but the command itself **FAILed** setup of those incidental
  packages. Renamed that private directory to `.go-tmp`, excluded by Go's normal
  `./...` traversal, and reran successfully (`mcp-stdout-go-race.log` versus
  `mcp-stdout-go-race-isolated.log`). No production retry/timeout change.

* PASS: `git diff --check`, `make host`, `make test-unit`, `go test ./...`,
  final `go test -race ./...`, `make test-services`, `make test-lifecycle`,
  `make target`.
* PASS: the separately requested exact selector
  `LMUX_MCP_IT=1 go test ./cmd/lmux-mcp -run '^TestMCPExecRelease' -count=10 -v`
  (13.178 s), in addition to the combined ten-run selection above.
* PASS: native administrative/GDB-critical/legacy EXEC/ordinary EXEC+FILE/
  multi-MCP safety selection (15.184 s). Debug pin/quarantine, partial dispatch,
  lost replies, recovery ledger/capacity, owner handoff, foreground execution,
  reconnect and MCP death tests remain green.
* PASS: instrumented real-process selection with ASan/UBSan C binaries,
  race-built MCP children and race-built test executable: all **39 top-level
  tests**, including the new output/lease cases and safety tests. No sanitizer
  or DATA RACE diagnostic (`mcp-stdout-sanitizer-process.log`). The instrumented
  C binaries are the unchanged C source from the release investigation; the
  current Go binaries were rebuilt. No C protocol/control lifecycle was altered.

* PASS: full clean `make verify-release`, **850 seconds**, including complete
  historical selftest, native rebuild, version consistency, Go tests, ARM build
  and stripping (`mcp-stdout-verify-release.log`). No hardware prerequisite or
  hardware test was used.
* PASS: three additional combined output/release process repetitions against
  the binaries produced by that clean gate (`mcp-stdout-postclean-process.log`).
  This is separate from the canonical gate, which does not itself enable these
  opt-in MCP regressions.
* Final `git diff --check` PASS. HEAD remains `8af85d12`; tracked VERSION is
  unchanged. All patch files remain uncommitted in the investigation worktree.

### Remaining limitations

* No hardware/production acceptance or new strict cross-UID acceptance is
  claimed; no C peer-credential or privilege logic was changed.
* Registration and existing transcript handlers perform local filesystem I/O.
  Memory/queues are bounded and apply backpressure; they are not hard real-time
  filesystem-latency guarantees. Cancellation waits for an entered registrar
  rather than allowing a late mutation after returning.
* Transport-loss replay remains deliberately unsupported. An explicitly failed/
  cancelled START can have an ambiguous accepted target outcome, never an
  implicit retry. No synthetic cleanup or foreign ownership is inferred.
* Transient recognition supplements BUSY with one exact supported denial text
  and a current authority snapshot. Unknown formatting remains an error.
  The diagnostic age is per pending lease generation, not a stream-progress
  proof or a reason to bypass any C barrier.
* No running production process receives this patch merely because the source
  or isolated build changed.

## 6. Reproduction

All commands run from the isolated investigation checkout. BusyBox is the
previously downloaded private software prerequisite, not a system installation.
Keep prerequisites and temp files outside `build/` for the clean release gate.
The dot prefix prevents Go package discovery from traversing concurrent build
temporary sources.

```sh
export GOTMPDIR="$PWD/agent-scripts/mcp-exec-artifacts/.go-tmp"
export LMUX_TEST_BUSYBOX="$PWD/agent-scripts/mcp-exec-artifacts/busybox"
make host
git diff --check
make test-unit
go test ./...
go test -race ./...
LMUX_MCP_IT=1 go test ./cmd/lmux-mcp -run '^(TestMCPStdout|TestMCPExecRelease)' -count=10 -v
LMUX_MCP_IT=1 go test ./cmd/lmux-mcp -run '^TestMCPExecRelease' -count=10 -v
make test-services
make test-lifecycle
make target
make verify-release
```

The deterministic caller gate is test-only Go code; no environment hook is
compiled into production MCP or C. Normal process helpers supply every new
Unix carrier/socket/runtime path and terminate only their own children.
No hardware or production-runtime testing is part of these commands.

## 7. Files for review/transfer

Production Go and user-facing documentation:

* `internal/hc2/hc2.go`
* `internal/hc2/operator.go`
* `internal/mcpapp/session.go`
* `cmd/lmux-mcp/main.go`
* `cmd/lmux-mcp/operator.go`
* `cmd/lmux-mcp/operator_presentation.go`
* `docs/lmux-mcp.md`

Tests and reports, including preserved release-investigation work:

* `internal/hc2/registration_test.go`
* `internal/mcpapp/session_test.go`
* `cmd/lmux-mcp/debug_tools_test.go`
* `cmd/lmux-mcp/stdout_boundary_test.go`
* `cmd/lmux-mcp/stdout_process_test.go`
* `cmd/lmux-mcp/operator_presentation_test.go`
* `cmd/lmux-mcp/exec_release_process_test.go`
* `tests/integration/host_operator_test_driver.c` (previous private additions)
* `Makefile` (previous private driver link wrapper)
* `docs/mcp-exec-release-investigation.md`
* `docs/mcp-exec-stdout-and-operator-diagnostics.md`

No automatic main-tree integration was performed. A new source/build does not
alter the already-running production daemon or MCP processes.
