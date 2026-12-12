# M3 stabilization — software acceptance

## Decision

**PASS — M3 is software-accepted.** All mandatory software gates below were
actually executed successfully after the causal fixes, including privileged
authorization in a disposable Linux VM. This is not hardware acceptance or a
release action. CI execution itself is NOT_RUN; the privileged requirement was
satisfied by the isolated VM, not by CI configuration.
This report supersedes the historical gate results in `m3.4b-acceptance.md`.
No commit, tag, push, VERSION edit or hardware operation is part of this work.
The existing dirty M2/M3 worktree is preserved.

## Evidence and environment

Session evidence: `/home/minisrv/WC/lmux-m3-evidence/`, with logs in `logs/`.
Initial status and tracked diff: `logs/initial-status.txt`,
`logs/initial-tracked.diff`. These identify inherited changes, not changes made
by stabilization.

Host identity is UID/GID 1000; `sudo -n true` requires a password. The live
hardware daemon was observed on entry but never connected to, signalled or
restarted. All test endpoints are explicitly private temporary paths.

The original `/tmp` tmpfs had only 77 MiB free and subsequently returned ENOSPC.
No pre-existing temporary files were removed. Test execution uses a private
user/mount namespace binding a session-owned disk directory onto `/tmp`
(mode 1777). Build/link temporary space is on that filesystem, with roughly
45 GiB initially free. This preserves short Unix socket paths. It is not the
cross-UID privileged environment: user-namespace root has no foreign UID mapping.
Administrative privilege is tested separately in a disposable QEMU guest.
Final aggregate execution retains UID/GID **1000:1000** using
`unshare -U --map-current-user -m --keep-caps`, rather than the earlier erroneous
root mapping. The final normal host/target binaries report
**1.0.3+build.1067**; instrumented binaries are built separately.

BusyBox: Debian **1:1.37.0-6+b9**, ash **1.37.0**, executable copied from the
verified existing fixture into the evidence directory. SHA256:
`7ae95c260622412ceba6eb9f45d68f616cdc091a1d71d6c0a08b5875bb2c31dd`.
No dash/Bash substitution or system installation was used.

## A/B — PTY causal finding and correction

### Original failure

`active builtin survives attach and live output is exact` expected a live
FIFO-read builtin across attach and exactly one
`BOUNDARY_OUTPUT_TOKEN\r\nBOUNDARY_OUTPUT_TOKEN_END\r\n`.
Observed output was `^C\r\n\r\nLMUX_TEST_PROMPT> \x1b[6n`.

Before any production change:

- First ordinary run: PASS; second: FAIL at the following busy-loop builtin
  assertion. Three subsequent attempts failed setup after `/tmp` filled;
  their logs could not all be saved. These are not lifecycle PASSes.
- With isolated disk-backed `/tmp`, ten complete unmodified PTY runs:
  **7 PASS, 3 FAIL**. Runs 1 and 4 failed the exact FIFO assertion; run 9 failed
  target-only restart. `before-disk.json` and individual logs retain all results.
- An unmodified strace run passed. Instrumentation timing does not disprove
  the race.

### Proven causal chain: harness, not a BusyBox defect

The command is:

```sh
: > boundary.started; read UX_BOUNDARY_VALUE < boundary.fifo; printf '%s\n' "$UX_BOUNDARY_VALUE"; printf '%s_END\n' "$UX_BOUNDARY_VALUE"
```

The marker precedes opening the FIFO; it does not prove a read remains active.
The old fixture did `connect(host_endpoint)`, **released the FIFO**, and only
then waited for a changed host `last_stream`. Neither condition proved target
attach: `last_stream` is assigned by host binding when STREAM_OPEN is sent,
before OPEN_OK.

An isolated harness copy stops only the target daemon at this boundary, leaving
its independently scheduled ash child running. A real `waitpid(WUNTRACED)`
confirms the stop. Host connect succeeds; FIFO release lets ash complete read,
print both tokens and re-enter its editor. Only then is the daemon resumed.
`pty-forced-before.strace` records:

1. Harness writes `BOUNDARY_OUTPUT_TOKEN\n` at `1797040674.751828`.
2. Ash writes the two expected lines at `.755202` / `.755338`.
3. Ash TCSETS clears ICANON/ECHO/ISIG and prints its prompt.
4. Resumed daemon sees editor termios and foreground pgrp equal to shell PID
   **2522803** (`TIOCGPGRP` on master).
5. Daemon reads/discards the entire detached transcript at `.756708`, then calls
   `ioctl(master, TIOCSIG, SIGINT)` at `.756863`.
6. Ash receives **SIGINT, SI_KERNEL** at `.756922` and emits the observed prompt.

Thus `^C` is ash's editor reset here, not proof of injected VINTR, dropped live
LMUX bytes, SIGHUP, or an interrupted active builtin. Successful runs merely
scheduled target attach before FIFO completion. The forced old ordering fails
reliably without changing production or increasing a timeout.

### Lifecycle audit

`service_pty.c` owns the nonblocking master through detach/attach; the shell
owns slave fd 0/1/2, is a `setsid()` session leader and acquires its controlling
TTY with TIOCSCTTY. The daemon closes its initial slave descriptor. Spawn/
respawn restores baseline termios; attach does not overwrite active termios.
Detach retires transport/local bindings, not the PTY child or controlling TTY.

The trace distinguishes active builtin lflag **0x8a3b** from idle editor
**0x8a30**: ash clears only ICANON, ECHO and ISIG; ICRNL/IXON, OPOST/ONLCR,
ECHOCTL and control characters remain baseline. Expanded TCGETS traces retain
the flags; the signal is TIOCSIG, not input interpretation through VINTR.
VMIN/VTIME and VINTR are not modified by the attach path.
Final measured snapshots (`termios-final-before.log` / `termios-final-after.log`)
show iflag **0x500**, oflag **0x5**, cflag **0xbf**, VINTR **3**, VMIN **1**,
VTIME **0** in both states; lflag alone changes between **0x8a30** (editor) and
**0x8a3b** (held builtin). The observer's slave-side tcgetpgrp returning ENOTTY
is not a missing foreground group: the daemon's master-side TIOCGPGRP in the
syscall trace confirms the actual shell foreground group.
An external foreground process group fails the shell-group predicate.
No attach/detach kill(), process-group signal or master close was found.
PDEATHSIG SIGHUP/explicit child termination are distinct daemon-death/shutdown
paths. Detached PTY output is intentionally not lossless scrollback.
Host orphan-credit cleanup touches closed unbound LMUX RX, not shell signals.

### Fix and regression

Only the fixture changes for this defect:

- Open the FIFO writer against the actual reader before detach, retaining it
  without data or EOF until attach completes.
- Require the new stream's **OPEN** state, not just a changed stream number.
  OPEN_OK follows the target's attach callback.
- Release FIFO data afterwards; check both exact lines once, final prompt and
  absence of unexpected `^C`. Focused selection uses normal teardown.

This makes early builtin completion impossible; it does not compensate for an
assumed BusyBox race. `pty-forced-after.strace` repeats the stopped-target
experiment: slave termios is canonical/signalling, fd 0 names the boundary FIFO,
and shell pgrp equals its PID while the writer remains held. After resume and
OPEN acknowledgement, exactly both lines reach the client. No TIOCSIG/SIGINT
occurs in this boundary interval. Expected idle-editor resets earlier in setup
remain visible.

Results after correction: **30/30 focused PASS, 3/3 full PTY PASS**, plus the
forced-ordering corrected trace PASS. Full suites retain idle/partial editor
reset, active busy-loop builtin, raw ANSI/no attach input, explicit Ctrl-C,
continuous detached producer/fairness, 100 attach cycles, stable shell PID/state,
per-console winsize, target restart, carrier reconnect, respawn and fd baselines.
Later clean/aggregate results are listed separately below; early failures are
not erased. The earlier busy-loop/restart failures have no independently proven
causal trace and are not labelled resolved solely by three successful repeats.

The second clean gate and a subsequent ten-run verbose campaign found a
different failure at churn iteration 0 (one failure, nine passes). In
`pty-extended-1.log`, the host removes stream 25, sends OPEN 27, and the target
receives OPEN 27 **before CLOSE 25**. It correctly refuses the simultaneous
attachment with BAD_STATE (code 3). The old fixture's immediate connect was
not a completed detach boundary. Sequential churn and idle reattach now wait
for the previous stream's target close ACK before reconnecting; the existing
deadline/retry policy is not enlarged. The OPEN waiter also retains the last
actual status snapshot when OPEN has not completed, rather than losing useful
diagnostics through an early continue.

### Separate production startup defect: read-side EIO

The next ten full repeats were 9 PASS / 1 FAIL at target-only restart, with
OPEN_OK immediately followed by EOF and zero endpoint bytes. Twenty shortened
restart probes under strace passed; those timing-perturbed passes did not
establish correctness.

An isolated daemon linked with a test-only fork wrapper stops its PTY child
**before setsid/open(slave)**. `startup-held.strace` records no open child slave,
master `read() = -1 EIO`, successful STREAM_OPEN acceptance, then premature
STREAM_CLOSE/empty endpoint EOF. Runtime already protects the equivalent
startup POLLHUP by reaping first and closing only after confirmed child exit;
the unconditional read-side error path in `v2_pty_collect_tx()` bypassed that
existing protection. This is a production defect independent of FIFO ordering.
The stopped-child diagnostic run required external timeout teardown because
its intentionally stopped traced descendants outlived the harness; it is
mechanism evidence, not a successful acceptance run.

The minimal correction treats master EIO as no data and leaves terminal
decisions to the existing HUP/reap path. No new fd, readiness channel, timer,
protocol or lifecycle state is added. An active attachment remains polled for
HUP even when the child has been reaped. Real exit/respawn behavior is retained.

`pty_pre_slave_eio_test()` in the existing scheduler executable uses a real
child held behind a pipe before opening the slave. It verifies actual EIO,
preserved OPEN attachment, then releases the child and checks exact
`STARTUP_READY\r\n` delivery; a second pipe acknowledges that slave output is
ready. This deterministic process-barrier regression is also linked against
the initial unmodified PTY source to verify that the old implementation fails.

The old-source regression aborts at the preserved-OPEN assertion (exit -6);
the corrected executable passes. Fresh post-EIO repetitions:
**30/30 focused FIFO, 10/10 full PTY, 20/20 shortened restart probes,
20/20 EIO barrier/scheduler runs**. Three additional complete PTY suites pass
with ASan/UBSan. PTY also passes within both the clean and service aggregates.

## Additional M3.2 production finding — local socket cleanup

The first clean gate exposed
`TestSocketReplacementCleanupPreservesForeignInode`: a foreign regular file was
removed on ext4. `os.SameFile` compares dev/inode, not allocation lifetime or type.
Closing/unlinking the socket permits immediate reuse of that inode number.
An independent filesystem probe observed identical dev/inode with socket type
49152 followed by regular-file type 32768 **50/50** times
(`inode-reuse-proof.log`). The long-path first focused attempt also had Unix
path-length failures; those are not counted as production reproductions.

Production cleanup now holds a close-on-exec O_PATH inode pin until one-shot
removal, checks socket type plus identity, clears the ownership snapshot and
closes the pin. Another filesystem object cannot reuse the pinned inode.
Repeated cleanup cannot act on a stale snapshot. Failed bind still owns nothing.
New tests check owned removal, foreign socket preservation, pin closure and
idempotency; the original regular-file replacement regression remains.
No target cleanup/authority/protocol behavior changes.

## C — administrative authorization

Actual production predicate (`host_admin.c`): Linux SO_PEERCRED on the accepted
live fd, exact credential size, UID 0 **or daemon effective UID**. Group/role/
supplied UID/GID are not authority. Diagnostic socket mode is 0666; mutation
authorization precedes action parsing. HC2 has no force/unpin operation.

The strict selector is `TestAdminStrictAuthorization`, enabled only by
`LMUX_ADMIN_STRICT=1`; it fails rather than falling back without root.
It launches its own production supervisor/worker/host at private paths, not a
test authorization bypass. Negative requests cover safe unlock, force,
acknowledge exact live resource and forged role/UID text under UID/GID
65534:65534, 65533:0 and 65534:1000, checking unchanged generation/FIFO/pin/
resource snapshots. After root force, eight fresh connections alternate force
and acknowledgement denials; root then acknowledges the same fenced resource.
Actual helper UID/eUID/GID/eGID are checked/logged.

CI is statically wired to compile the test after `ci-check.sh` prerequisites
and execute it with sudo on the disposable Ubuntu runner. No CI job was
triggered or claimed PASS merely because this configuration exists.

Actual guest execution uncovered two strict-harness prerequisites that same-UID
testing had not exercised: its EXEC-only daemon was incorrectly awaited with
the shared EXEC+FILE readiness helper, and package TestMain's umask 0077 made
the copied foreign-peer executable mode 0700 despite a 0755 creation argument.
Readiness now names the services this fixture actually requests; explicit chmod
0755 applies only to its copied temporary peer executable. Neither change alters
daemon socket/authentication permissions or substitutes a same-UID probe.
Early guest runs failed; they are retained, not counted as authorization PASS.

Final guest evidence is `privileged-final-console.log`: Linux
**6.12.117+deb13-amd64**, root daemon, actual foreign helper credentials,
`TestAdminStrictAuthorization` PASS and `LMUX_ADMIN_VM_RESULT=PASS test_exit=0`.
The same final-binary guest additionally executes the strict
`LMUX_SUP_IT_ONLY_HC2_PEERCRED=1` selector: wrong credential, UID-only mismatch
and GID-only mismatch are denied attached/detached, with original identity and
attachment preserved; `LMUX_HC2_VM_RESULT=PASS test_exit=0`.
Both markers are required by the external runner, not inferred from QEMU exit.
Normal non-root suites' explicit cross-UID skips are covered by these actual
strict executions, not counted as privileged PASS by themselves.

## D — contract audit

- Production poll bound is **99**; scheduler unit inserts 99 ready real pipe fds
  and aborts on the **100th** insertion. The stale “95th” documentation is fixed.
- HC2 framing remains v1; classified EXEC is capability bit 7, foreground bit 8,
  FOREGROUND_START=90.
- Four active EXEC slots and sixteen immutable recovery records are separate.
- Functional acknowledgement is not force, terminal evidence, target cleanup
  or quarantine resolution. ADMIN_OVERRIDE_UNRESOLVED retains UNKNOWN.
- Foreground authority is connection scoped; carrier continuity is not local
  HC2 reconnect/adoption. Multi-MCP private instance paths remain current.
- Historical M3.4a BLOCKED acknowledgement text is explicitly historical, not the
  current contract. CLI success/error/usage exits remain 0/1/2.
- `start-host.sh` does not exist at repository root; the tracked reference is
  `examples/start-host.sh`. Its syntax was checked, without creating or changing
  a user launcher. `lmux-start-target.sh` and `scripts/gen-version.sh` also pass.

## E — fresh gates

Final coherent gate summary (`logs/gates-uid-final.json`): every executed gate
returned exit **0**. Final clean `verify-release` elapsed **14m 4s** and includes
clean, host, full selftest, Go tests, ARM build and strip in canonical order.
The historical failures below remain recorded and are not substituted by
focused successes.

| Gate | Status | Evidence |
|---|---|---|
| Initial worktree/diff audit | PASS | initial snapshots; diff check |
| PTY root cause | PASS | forced before/after syscall traces |
| Focused PTY 30 repeats | PASS | focused-final-1..30; final before/after causal diagnostic also repeated |
| Full PTY after final EIO fix | PASS | pty-eio-final-1..10; sanitizer-pty-1..3 |
| Restart/EIO process barriers | PASS | restart-eio-final-1..20; unit-eio-final-1..20 |
| Socket cleanup focused repeats | PASS | socket-reuse-after-short.log, 50 iterations |
| Strict privileged admin | PASS | privileged-final-console.log, root/cross-UID/GID, test exit 0 |
| Strict privileged HC2 identity | PASS | privileged-final-console.log, real UID-only/GID-only denials and owner resume |
| CI execution | NOT_RUN | configuration audited; no push |
| Shell syntax / diff check | PASS | tracked reference launcher, target launcher, version generator; canonical shell checks and final diff check |
| Clean host / selftest / Go / verify-release | PASS | verify-release-4.log; full sequential clean gate, exit 0 |
| Unit/scheduler/poll boundary | PASS | test-unit-final.log, including deterministic EIO regression and 99/100 poll boundary |
| Services aggregate | PASS | test-services-final.log; generic streams, PTY, FILE, RPC, EXEC, HC2 transport/multi/session/recovery/fairness/operator and real MCP |
| M3.1–M3.4b process/race regression | PASS | admin-race-process.log: 42 PASS (14 x 3); m3-race-process.log: 18 PASS, zero skips |
| Lifecycle | PASS | test-lifecycle-final.log: first-contact loss, OUTER fault, reconnect, worker replacement, deploy/install simulations |
| DIRTY repeated terminal drain | PASS | dirty-final-repeats.json: 30/30 executables, each original and forced-order scenario |
| Carrier/soak aggregate | PASS | test-soak-final.log: all 5 carrier repetitions, EPIPE, concurrent/multi-session, lifecycle/EXEC/FILE/mixed loops and RSP stress |
| ARM target build/strip/ABI | PASS | target-uid-final, strip-uid-final, arm-file-uid-final, arm-abi-uid-final; all three runtime ELF headers also checked in final-invariants-and-arm.log |
| ASan/UBSan | PASS | scheduler, CLI, 3 full PTY, 15 administrative/ambiguous-START process cases; no skips |
| Go race and real race MCP children | PASS | go-race-uid-final.log; actual race-built child binaries: 42 admin PASS and 18 M3 PASS, no skips |
| Final diff/scope preservation | PASS | preservation.json; final-invariants-and-arm.log; original 58 dirty paths retained |

First `verify-release` failed before C suites: the newly mounted temporary
directory initially lacked sticky mode (environment setup error), and Go debug
cleanup independently deleted a reused foreign inode (production defect above).
Neither failed attempt is counted as a clean gate PASS.

The third clean gate passed PTY and progressed into the default supervisor
suite, but user-namespace **UID 0** incorrectly activated its root-only HC2
cross-UID branch without foreign UID/GID mappings. The service aggregate stopped
at the same prerequisite; neither is an authorization result or a substitute
for isolated guest privilege checks. A corrected mount namespace retains UID
1000 (`unshare --map-current-user --keep-caps`) instead of mapping it to zero.

The soak aggregate independently failed the DIRTY fault-proxy test:
`host=1 target=0`, followed by target child rc=18 after proxy teardown. Its
cause was investigated without changing DIRTY production or protocol code.

### DIRTY harness terminal drain finding

Thirty straced and two hundred low-overhead diagnostic runs all passed. That
did **not** close the issue. The proxy stopped reading its host socket after
`waitpid()` observed host success, conflating process exit with socket drain.
The host can exit successfully after writing its final ACK into the kernel
socket buffer while the proxy has assembled only part of that ASCII record.
The target still owns the unacknowledged final echoed packet.

An isolated harness forces exactly that legal scheduling point: match the
unchanged pattern's last ACK prefix, wait for the real host's successful exit,
then continue. The old guard reproduces failure with **40/71 bytes** of final
ACK assembled, `host=1 target=0`, all six faults exercised. The unread remainder
is stranded by `if (!host_done) proxy_read(...)`; target retransmission/closed
peer errors during teardown are downstream effects, not a DIRTY wire failure.
Evidence: `dirty-forced-before.log`, `dirty-regression-before.log`.

The fix removes only that read suppression: an exited sender is still drained
until its kernel socket data and partial record are consumed. Ten isolated
forced-order runs passed. The permanent process test now runs both its original
fault campaign and this explicit final-ACK boundary. The last sequence is
derived from the unchanged byte/chunk pattern and the real record codec; the
host must actually exit 0 and the forced boundary must actually execute.
Reinstating the old guard with the new regression fails deterministically.
No sleep, retry, timeout, carrier bytes or production DIRTY code changes.
The final thirty executable repetitions and complete carrier/soak aggregate
pass with this regression enabled.

## Remaining limits and acceptance boundary

No newly reproduced stabilization failure remains unaddressed. The finite,
non-evicting memory ledger, UNKNOWN remote outcome after administrative
retirement, trusted local-UID model, lack of lossless detached PTY replay and
lack of foreground HC2 adoption remain intentional documented limits.
No missing privilege assumption was waived: non-root aggregates and real
guest-root cross-UID checks are distinct executed gates.

Older pre-M3 stream/FILE/secondary-debug-diagnostic observations remain labelled
historical in `testing.md`; this work does not claim a causal diagnosis of every
historical observation. They did not recur in the final clean, service, soak
or race campaigns. Current software acceptance is not a hardware guarantee or
permission for automatic remote cleanup/replay.

## Stabilization changes

Changes made in this session, on top of the initial dirty snapshot:

- `tests/integration/test_lmux2_pty_integration.c`: FIFO/OPEN barrier, exact
  assertion, focused selector and release-marker/fd teardown.
- `cmd/lmux-mcp/admin_process_test.go`: actual peer credential evidence and
  post-fencing force/functional-acknowledge denial coverage; strict peer mode.
- `cmd/lmux-mcp/integration_test.go`: parameterized service readiness, retaining
  the old EXEC+FILE predicate for all existing callers.
- `internal/debug/debug.go`, `internal/debug/debug_test.go`: inode-pinned
  local socket cleanup and regressions.
- `src/services/service_pty.c`, `tests/unit/test_host_scheduler.c`: master EIO
  respects the existing child-liveness terminal boundary; deterministic
  pre-slave-open process regression.
- `tests/integration/test_dirty_integration.c`: drain an exited sender's queued
  terminal ACK; deterministic process-exit/partial-record regression.
- `docs/testing.md`, `docs/mcp-runtime.md`, `docs/m3.4b-acceptance.md`,
  `docs/m3-stabilization-acceptance.md`: current contract and evidence.

No target wire, production buffers, timeouts, capacities, VERSION, released tag, user
launcher or hardware was changed for stabilization. The only C production
change is the proven PTY read-side startup EIO correction above.

Final preservation evidence: no initial dirty path disappeared or changed Git
status. Only three additional paths appear in status: this report, the formerly
clean PTY production file and the formerly clean DIRTY integration fixture.
Tracked files outside the stabilization list remain byte-identical to the
reconstructed initial tracked worktree. HEAD remains
`fb0099ef49266094fb42bd76124c5879c7564d0b`; the v1.0.0 tag object remains
`03dbbe5cc20a44a86e05eb4a35a8e132a8511fcb`; VERSION Git blob remains
`21e8796a09d4f26935ffc4879147879a153f0193`. The initially observed hardware
daemon PID 357240 was still running unchanged; it was not used for tests.
No commit, tag, push or next feature milestone was started.
