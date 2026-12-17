# MCP EXEC release investigation

## Follow-up

The release-only results below are preserved as historical evidence, including
the failed stdout repetitions. The subsequent
[stdout and operator diagnostics report](mcp-exec-stdout-and-operator-diagnostics.md)
deterministically reproduces that output loss, repairs request-scoped Go command
registration/cursor ordering, and separates benign RETIRING presentation from
real lease errors. The C EXEC release/history conclusion below is unchanged.
Normal MCP results now report `released` / `deferred` / `error` for the separate
operator lease; raw BUSY remains diagnostic evidence rather than the transient
agent-facing message.
Follow-up qualification: deterministic before-fix stdout FAIL, then ten combined
output/release repetitions PASS, the exact ten-run release selector PASS, 39
instrumented safety cases PASS, native/race/services/lifecycle/ARM gates PASS,
clean verify-release PASS (850 s), and three post-clean process repetitions PASS.
See the follow-up report for the exact scope, raw historical failures and
the complete 18-file transfer list; no running production process was changed.

## Scope and conclusion

Baseline: clean worktree `8af85d12` (`fix: preserve initiating peer ownership
for HC2 FILE GET`), `/home/minisrv/WC/SourceCode/lmux-mcp-investigation`.
Only this worktree is modified. No production daemon/socket/carrier was
queried, signalled, restarted or otherwise used. No hardware testing, force
unlock, recovery acknowledgement, commits, tags or pushes.

The reported **diagnostic appearance is reproducible on clean HEAD**:
`FREE`, zero blockers, `ordinary_exec=1`, a terminal `active_ref`, no retired
records, after successful MCP release. This is not sufficient evidence of a
leak. The administrative snapshot counts `used` records, not `active` EXECs.
An acknowledged RELEASE makes its record inactive and immediately reusable;
it does not zero the host history record. A private read-only fixture snapshot
confirms `active=0`. A separate real target STATUS confirms NOT_FOUND.

No release-lifecycle production fix is justified by this reproduction. In
particular, changing generic GC, disconnect, force or debug retirement to erase
terminal records would be an unsupported response to this snapshot.
The historical live daemon's private `active` bit and actual wire exchange are
not known: this investigation does **not** claim to prove which requests that
process received. Nor does a new build change that running process.

## Supplied production observation (not collected by this investigation)

```text
state=FREE epoch=10884582118948730327 generation=10 operator=0 owner=none
waiters=0 guards=0 admission_pending=0 exhausted=0
worker_incarnation=3975254278224993624
blockers: mask=0
ordinary_exec=1 unclassified_exec=0 critical_pins=0 quarantined=0
queued_control=0 active_control=0 retiring_stream=0
uncertain_owner=0 uncertain_incarnation=0
resource=10884582118948730327:2 owner=4 generation=7
incarnation=3975254278224993624 exec_id=2 class=1 state=NOT_DEBUG
reason_mask=0 recovery=0 terminal_evidence=1 control_ambiguous=0 lost=0
remote_outcome=TERMINAL terminal_state=4 exit_code=0 term_signal=0
active_ref=2 start_dispatched_bytes=32 admission_effect=ordinary foreground=0
retired_records=0
capacity exec=4
```

Two independent MCP instances reportedly ran `/bin/uname -a`, observed exit 0,
and received `released:true`. Voluntary lease release temporarily reported
`BUSY ... blockers=0x4`. The terminal snapshot persisted for 10–15 minutes.

## Exact contract and source-derived transitions

These are separate lifetimes: MCP token/transcript, HC2 connection,
authenticated logical owner, operator generation, C host table record,
target execution object, control stream, and retired recovery record.

### START, evidence and ownership

* `cmd/lmux-mcp/operator.go:callTool` serializes this instance's mutating tools,
  explicitly acquires a lease, and refuses WAITING/BUSY or recovery admission
  before dispatch. No command token is removed on failed admission.
* `main.go:toolCommandStart` sends classified ORDINARY START in the immutable
  operator generation envelope. It registers a random, process-session-local
  token after EXEC_STARTED. `hc2_begin_control_op` captures origin, ref and
  authority; the host table separately captures logical owner.
* `docs/host-control.md` documents that logical ownership is not transferred by
  acquiring another operator generation. Connection key, resume credentials,
  SO_PEERCRED and per-operation owner checks prevent foreign numeric refs from
  becoming authority. Each MCP instance has an independent in-memory HC2 session.
* `service_exec.c` owns the real child and stdio. Host terminal evidence is
  distinct from output drain; cached terminal state and DONE survive separately
  from notification delivery. DONE is not RELEASE.

### What `released:true` actually acknowledges

For an existing, non-LOST command with a nonzero ref:

1. `main.go:toolCommandRelease` sends fenced HC2 EXEC_RELEASE and waits for its
   correlated response. Transport, admission or remote errors return before
   deleting the token; no automatic EXEC_RELEASE retry is implemented here.
2. `host_control_structured.c:hc2_handle_exec_status_or_release` validates the
   ref and owner. Unresolved DEBUG resources return BUSY. It prepares the
   existing private target RELEASE record on the shared control lane.
3. `service_exec.c:handle_control_record(V2_EXEC_REC_RELEASE)` resets the target
   object, including its resources, then queues zero-length STATUS_REPLY.
   Explicit RELEASE of a live execution can kill/reap it; **disconnect cannot**.
   These investigation tests normally wait for DONE before release.
4. `host_control.c:exec_handle_record`, RELEASE_ONCE branch, turns that target
   acknowledgement into a correlated HC2 EXEC_STATE containing ref and target
   ID, sets `se->active=0`, and completes the transaction. This 16-byte
   acknowledgement is not a new process-state sample.
5. Only after success does Go remove `execRefs[ref]`, close/delete the transcript,
   delete the command token, journal COMMAND_RELEASE and return `released:true`.
6. Voluntary **operator** release is attempted separately. Its BUSY error is
   added as `operator_release` without retracting the completed EXEC_RELEASE.

Two deliberate exceptions: releasing an absent/foreign token in the current
MCP namespace is an idempotent local `released:true` no-op, not evidence about
any remote ref. A LOST command skips remote release and releases local retained
presentation only. Neither exception gives another instance ownership.

### Why terminal `active_ref` persists

`host_admin.c:snapshot` increments `ordinary_exec` for **every used ORDINARY
entry**, regardless of `active`. `resource()` unconditionally prints
`active_ref=<ref>` for any such entry. The label means membership in the active
table (as opposed to the separate recovery ledger); it is not the `e->active`
boolean and does not establish a running child or unavailable capacity.

`host_control_structured.c:hc2_exec_alloc` scans at most four records:

* unresolved recovery and unresolved DEBUG records are protected first;
* an unused, DONE, LOST or inactive eligible entry can be reused;
* reuse closes remaining attachment streams, clears the record, and assigns a
  fresh non-reused host ref.

The first reusable entry wins, even before later unused slots. Thus ten
sequential terminal commands commonly leave **one** record, not ten. Another
START can reclaim it immediately. This is bounded lazy reclamation, without
a timer while its logical session remains attached. It cannot consume all four
live admission opportunities merely by retaining terminal history.

`hc2_session_collect` also frees owned records on authenticated idle SESSION_CLOSE
or detached idle GC. GC skips attached sessions; detached idle grace is 300 s
and live work/pending requests keep the owner alive. Merely relinquishing the
operator lease does not detach or close the logical session. An owner that stays
attached can retain eligible terminal metadata much longer than 15 minutes.
`docs/host-control.md` already documents bounded terminal-table eviction and
idle-session collection; this section spells out the implementation's lazy
reclamation event.

The retired recovery ledger is for explicit administrative risk acceptance of
unresolved resources, not normal terminal history. `retired_records=0` is normal
here. No ledger insertion is owed by ordinary command release.

### RETIRING is a different boundary

`exec_finish_simple` closes the control stream and records its retiring identity.
`exec_tick` waits for TERMINAL/RESET/UNUSED before opening the next control
stream. The arbiter refuses safe lease release while that owner's retiring
authority exists (`RETIRING=4`). An EXEC_RELEASE may already be acknowledged and
its table entry inactive at that moment.

Existing `maintainOperator` periodically attempts only safe lease relinquish
under its current generation; it does not replay EXEC_RELEASE or force revoke.
Once retirement completes, that maintenance or normal FIFO handoff can make
the operator FREE. If release was admitted behind an already retiring stream,
the original bounded transaction waits at the lane barrier; its token is not
deleted merely because it was admitted.

No pending asynchronous EXEC cleanup state machine is missing in the reproduced
case: remote RELEASE is synchronous and complete before the BUSY lease result.

### Disconnect and safety

`hc2_close_client_runtime` explicitly does not send RELEASE. Session-owned
operations retain ownership/streams; authenticated resume restores observation
and allows newly admitted owned mutations, not another client's authority.
In-flight transactions retain immutable origins; undispatched disconnected
origins are discarded. Foreground connection-scoped execution is a different
authority path and is not changed here.

Recovery/debug pins require authoritative reconciliation and settled control.
Their protected allocator checks, release refusal, quarantine and independent
administrative ledger remain unchanged. No production Go or C transition was
modified by this investigation.

## Coverage gap and added process qualification

The previous `TestMCPProcessIntegration` checked that release removed its token
from command_list. `TestMCPMultiProcessIsolation` tested ownership/handoff but
did not equate release success with an inactive C record or explicitly probe
the released target object. Existing C EXEC lifecycle, HC2 sessions/recovery,
operator, debug and retirement tests cover adjacent mechanisms, but the
misleading terminal administrative row was not tested end-to-end.

New `cmd/lmux-mcp/exec_release_process_test.go` reuses existing process helpers:

* `TestMCPExecReleaseCapacity`: two real MCP stdio children, ten exact
  `/bin/uname -a` START/DONE/read/RELEASE cycles (first two single-client,
  then alternating clients), observed release frames, FREE/zero blockers, four
  simultaneously live cats, fifth admission refusal, independent token denial,
  one-resource release with neighbouring cats still RUNNING, and slot refill.
* `TestMCPExecReleaseRetiring`: real target RELEASE ACK while a private adapter
  holds retirement observation. Checks `released:true`, exact RETIRING BUSY,
  retained `active=0` terminal history, eventual safe FREE after unblocking,
  exactly one RELEASE, and real target STATUS returning NOT_FOUND.
* `TestMCPExecReleaseBehindRetiring`: DONE followed by a real read-only target
  STATUS with held retirement. MCP release is admitted but cannot finish until
  that barrier opens. It then completes and the record becomes inactive.
* `TestMCPExecReleaseDisconnect`: before and after terminal evidence, HC2
  disconnect does not release/kill the owned execution; a foreign owner lease
  cannot RELEASE the numeric ref; authenticated resume can release it; idle
  SESSION_CLOSE finally removes the retained record.

All processes use newly created private Unix paths and only harness-owned child
processes are terminated. `host_operator_test_driver.c` adds a fixed-size
read-only dump of four entries and a gate on retirement **observation**, not on
terminal evidence. Make links that wrapper only into the existing private test
driver, never production lmuxd. No public opcode, protocol, buffer enlargement,
force path, sleep-based boundary or mutation replay was added.

## Baseline and additional finding

The first run against unchanged production binaries reproduced the supplied
snapshot after ten successful releases. Initial test-only expectations for the
fifth admission were corrected: the initiating MCP's local limit says
`max concurrent commands`, while another MCP reaches C's `exec capacity`.
These expectation failures were not release failures.

An unmodified-production run then passed the full capacity scenario. The
deterministic post-RELEASE retirement test also passed, with target output:

```text
ERR EXEC remote status=2 exec_id=1
```

Here private EXEC status 2 is NOT_FOUND (`src/services/services.h`), not HC2 code 2.

A subsequent three-run qualification found **one missing uname stdout
transcript**, despite DONE/exit 0; the other two capacity runs and all retirement
and disconnect runs passed. The assertion is retained and marks the suite FAIL;
release/capacity checks continue after that assertion to collect separate
evidence. Source inspection finds an independent potential early-output window:
`ExecOutput` drops events whose ref is not registered, while `toolCommandStart`
registers it only after the START request returns. This is not evidence that
EXEC_RELEASE was omitted. The precise cause of that output occurrence has not
yet been deterministically established; it must not be relabelled a green gate
or patched speculatively as a release leak.

## Read-only comparison with the main worktree

Both trees reported the same committed HEAD. Read-only `git diff` in
`/home/minisrv/WC/SourceCode/lmux` found no changes in production MCP/HC2/session,
operator, structured control, admin or target EXEC implementation. The changed
C production files were `host.h`, `host_services.c`, `lmux2_runtime.c`
(SERVICE_ERROR correlation) and `lmux2_core.c` (stream reclamation/reset credit/
close handling). Rust and black-box harness work was not copied or modified.

Transport differences can affect stream scheduling, so this is not differential
acceptance of dirty R3b. However the terminal diagnostic retention is already
reproduced on clean HEAD, and its counting/allocator/release transitions are
unchanged. No dirty-source build or production runtime probe was needed or made.

## Gate results, limitations and reproduction

Executed results (logs in `/tmp/opencode/mcp-exec-*.log`):

* PASS: `make host`, `git diff --check`, `make test-unit`, `go test ./...`,
  `go test -race ./...`, `make test-lifecycle`, `make target`.
* `make test-services`: first BLOCKED at its missing BusyBox ash prerequisite.
  Downloaded/extracted Debian `busybox-static` 1.37.0-6+b9 privately, without
  installing a package or modifying system paths. The subsequent complete
  `make test-services` with explicit `LMUX_TEST_BUSYBOX` **PASSed**, including
  the new process cases. This does not erase the independent repeat failure.
* Native 10-run focused qualification: all ten post-RELEASE RETIRING cases,
  all ten behind-RETIRING cases and all twenty disconnect subcases PASS.
  All ten iterations completed the release/capacity assertions. Nine capacity
  cases PASSed completely; one FAILed solely for missing stdout in two uname
  transcripts. Total focused command exit 1, **not acceptance PASS**.
* PASS: combined native `TestAdminProcess*`, `TestMCPGDBCritical*`,
  `TestHC2LegacyEXEC*`, `TestMCPOrdinaryEXECAndFILE*`, `TestMCPMultiProcess*`
  selection, with real gdb-multiarch. Recovery ledger/capacity, debug quarantine,
  lost replies, partial dispatch, ownership, MCP death and foreground boundaries
  remain covered. This is not a new strict cross-UID acceptance claim.
* PASS: ASan/UBSan production scheduler unit executable, leak detection and
  halt-on-error enabled. Separate instrumented C binaries and race-built MCP/
  Go test binary reside under ignored
  `agent-scripts/mcp-exec-artifacts/sanitized`, not in the native build.
* A first sanitizer process invocation erroneously used `./mcp-tests`;
  RSP fixtures pass `os.Args[0]` as a target executable, so the relative path
  caused expected INVALID_ARGUMENT/GDBSERVER_START_FAILED fixture failures.
  New release cases passed in that run, but it is **not** counted as a green
  sanitizer safety suite. The corrected invocation uses the absolute path.
* PASS: corrected absolute-path ASan/UBSan C process selection with race-built
  MCP children and race-built test executable: all 31 top-level tests, including
  the four new release tests, administrative recovery/debug safety, real GDB,
  foreground and multi-process isolation. No sanitizer or Go race diagnostic.
  Log: `mcp-exec-sanitizer-process-absolute.log`.
* PASS: full clean `make verify-release`, **848 seconds**. This rebuilt native
  binaries, passed the full historical C/Go selftest and version checks, then
  built and stripped ARM runtime binaries. Log: `mcp-exec-verify-release.log`.
  This canonical target does not enable opt-in MCP process tests: their separate
  service/safety/sanitizer results and the failed repetition above remain
  necessary evidence, not superseded by this green clean gate.
* Final `git diff --check` PASS; committed HEAD and tracked VERSION unchanged.

**Historical release-only qualification limitation:** release reclamation, capacity, RETIRING and
ownership evidence support bounded terminal retention, not a lifecycle leak.
Nevertheless the requested all-green repeated START/DONE/read/RELEASE acceptance
is **not met**, because the stdout loss remains unresolved. It has a separate
project todo; no speculative production fix or silently weakened assertion was
made. The production incident cannot be reconstructed beyond the supplied
snapshot without additional authorized evidence, which was deliberately not
collected.

Tests are serialized; no full-green release claim is made from unit tests alone.

```sh
make host
LMUX_MCP_IT=1 go test ./cmd/lmux-mcp -run '^TestMCPExecRelease' -count=3 -v
git diff --check
make test-unit
go test ./...
make test-services
make test-lifecycle
make target
```

For the full clean gate, the private BusyBox and Go temporary directory must
be **outside `build/`**, since `verify-release` removes that directory:
The follow-up renamed the Go scratch directory to `.go-tmp` to exclude generated
sources from Go package discovery; historical logs retain the original path.

```sh
LMUX_TEST_BUSYBOX="$PWD/agent-scripts/mcp-exec-artifacts/busybox" \
GOTMPDIR="$PWD/agent-scripts/mcp-exec-artifacts/.go-tmp" \
make verify-release
```

Sanitizer reproduction (all paths remain within the investigation worktree):

```sh
root="$PWD"
san="$root/agent-scripts/mcp-exec-artifacts/sanitized"
mkdir -p "$san/build/host" "$root/agent-scripts/mcp-exec-artifacts/.go-tmp"
make HOST_DIR="$san/build/host" \
  HOST_CFLAGS='-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie -no-pie' \
  "$san/build/host/lmuxd" "$san/build/host/lmuxd-operator-test" \
  "$san/build/host/lmux" "$san/build/host/test_host_scheduler"
cp Makefile "$san/Makefile" # root marker for the existing process helpers
export GOTMPDIR="$root/agent-scripts/mcp-exec-artifacts/.go-tmp"
go build -race -o "$san/build/host/lmux-mcp" ./cmd/lmux-mcp
go test -race -c -o "$san/mcp-tests" ./cmd/lmux-mcp
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
  "$san/build/host/test_host_scheduler"
(
  cd "$san"
  ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
  GORACE=halt_on_error=1 LMUX_MCP_IT=1 \
    "$san/mcp-tests" \
    -test.run 'TestMCPExecRelease|TestAdminProcess|TestMCPGDBCritical|TestHC2LegacyEXEC|TestMCPOrdinaryEXECAndFILE|TestMCPMultiProcessIsolation' \
    -test.count=1 -test.v
)
```

Run commands only from this isolated checkout, never through production
launchers. The process helpers supply every carrier/control/runtime path.

### Patch files

* `cmd/lmux-mcp/exec_release_process_test.go`
* `tests/integration/host_operator_test_driver.c`
* `Makefile` (test-driver link wrapper only)
* `docs/mcp-exec-release-investigation.md`

There is deliberately no production lifecycle patch to transplant. The tests
and documented distinction between retained history and live capacity are
portable to the main tree after review; no automatic integration was attempted.
