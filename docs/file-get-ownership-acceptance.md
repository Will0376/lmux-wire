# FILE GET ownership — privileged software acceptance

## Status

**PASS — FILE GET ownership fixup is software-accepted.** All mandatory
privileged scenarios A–E passed against production root `lmuxd`, also with
ASan/UBSan. This is not a claim that every optional stress aggregate passed:
the separate regression observations below remain open.

This continues the uncommitted post-M3 fixup on top of `a6d528b`. No production
defect was found in the ownership fixup. This acceptance stage changes only the
process harness and documentation, not the existing production fixup, VERSION,
target protocols, FILE PUT, operator/recovery semantics or user launch scripts.
There is no commit, amend, tag, push, CI trigger or hardware action.

## Reproducible privileged environment

Evidence and standalone VM scripts:
`/home/minisrv/WC/lmux-file-get-evidence/`.
The existing QEMU executable and kernel from M3 stabilization are reused; the
old M3 evidence is not overwritten. The new `build-vm.py` constructs a root-owned
newc/gzip initramfs from the current host binaries, their dynamic dependencies,
`/bin/sh`, `/bin/cat`, and a small PID 1 program. `logs/guest-manifest.sha256`
records the exact guest files. No host directory, drive, network or production
socket is shared with the guest.

From the repository, after building the normal and separate instrumented binaries:

```sh
LMUX_VM_SANITIZED=1 sh /home/minisrv/WC/lmux-file-get-evidence/run-vm.sh
```

The script compiles PID 1, builds the archive and runs:

```sh
timeout 600 /home/minisrv/WC/lmux-m3-evidence/qemu-system-x86_64 \
  -machine pc -accel tcg -m 1024 -smp 1 -nodefaults -no-user-config \
  -display none -serial stdio -no-reboot \
  -bios /usr/share/seabios/bios-256k.bin \
  -kernel /boot/vmlinuz-6.12.117+deb13-amd64 \
  -initrd /home/minisrv/WC/lmux-file-get-evidence/file-initramfs.cpio.gz \
  -append 'console=ttyS0 panic=-1 reboot=t quiet'
```

The default guest scope is strict FILE ownership/peercred and strict HC2
credentials, plus instrumented strict FILE ownership when requested.
`LMUX_VM_AUX=1` additionally enables the larger FILE integration and HC2 recovery
stress suites. The optional stress attempts and their failures are retained;
they are not relabelled PASS by the default strict-only rerun.

Guest Linux: **6.12.117+deb13-amd64**. PID 1 is real/effective UID/GID **0:0**,
with initial UID and GID maps `0 0 4294967295`, not a partially mapped user
namespace. `/proc/<host-daemon-pid>/status` is checked and logged: real,
effective, saved and filesystem UID/GID are all zero. Production cases execute
the ordinary `build/host/lmuxd`, whose `fchown` is the actual libc syscall, not a
test wrapper. Supervisor and worker are separate processes; all endpoints and
files are in a fresh guest `/tmp/lmux-file-identity-XXXXXX`.

Non-root peers are forked processes that clear supplementary groups and call
`setresgid`/`setresuid` before opening their HC2 sockets. Actual real/effective
UID/GID are checked/logged. Production peers are **1000:1000** and **1001:1001**;
private fault-driver peers additionally cover **65534:65534** and **65533:65533**.
No passwordless host sudo is used.

The strict guest command is:

```sh
LMUX_SUP_IT_ONLY_FILE_GET_PEERCRED=1 build/host/test_supervisor_integration
```

The same selector outside the VM as UID 1000 still returns **BLOCKED, exit 77**.
That is not used as the privileged result. The VM runner requires the explicit
final PASS marker, rather than treating QEMU power-off as acceptance.

## A–E results

All downloaded payloads are **131072 bytes**, with SHA-256:

```text
c0c5b4a78514f6a4aff6991d6d31dd4a2b98447a9320ff5bdc543b52910b575b
```

| Case | Direct stat/result | Actual peer access | Status |
|---|---|---|---|
| A: absent destination, peer 1000 | UID/GID 1000:1000, mode 0600, size 131072, matching SHA | opens, reads and hashes the entire file | PASS |
| A/E: absent destination, peer 1001 | UID/GID 1001:1001, mode 0600, size 131072, matching SHA | opens, reads and hashes the entire file | PASS |
| B: detached GET completion, both peers | original peer UID/GID, mode 0600; same operation ID, DONE after resume | full read/hash by original peer | PASS |
| C: overwrite root-owned regular file | retains 0:0, becomes mode 0600; downloaded content checked by root coordinator | new open by non-root peer returns EACCES | PASS |
| C: overwrite peer-owned regular file | retains 1000:1000 or 1001:1001, mode 0600, matching content/hash | full read/hash by owning peer | PASS |
| D: injected fchown failure | explicit FAILED / I/O error, old inode/content/UID/GID/mode unchanged | temporary output absent before daemon shutdown | PASS |
| D: invalid SHA | explicit FAILED / protocol error, no replacement | old file and cleanup preserved | PASS |
| D: changed destination | explicit pre-rename failure, newly substituted destination retained | temporary output removed | PASS |
| E: forged UID/GID request fields | INVALID_ARGUMENT, no destination created | no request-based ownership override | PASS |

### Detached lifetime and identity isolation

The production fixture stops only the target worker before START, accepts the
GET, receives RUNNING, then closes the initiating HC2 connection. An event-loop
barrier precedes a new root observer occupying the first free connection slot.
The worker is resumed and GET completes with **no owner attachment**, while that
different-identity connection stays open. Root's FILE_STATUS for the foreign
operation is denied. Valid resume credentials under UID-only and GID-only
mismatches are also denied.

Only after publication does the original non-root peer authenticate/resume,
look up the token and recover the same operation ID in DONE state. The fixture
sends one GET START for this operation and does not retry it on resume. UID/GID,
size, SHA and real read access are checked again; the temporary path is absent.
The subsequent peer uses the same daemon and fresh connections; its new files
belong to it, not to the previous peer or the root observer.

The separate strict HC2 peercred selector also passes wrong-credential,
UID-only and GID-only denials both attached and detached, preserving the
original attachment and authenticated resume.

### Pre-publication errors

`fchown` and digest faults are injected only through the inherited private
socketpair of `lmuxd-operator-test`; positive production cases use the unmodified
production executable. The ownership-failure hook acknowledges that the actual
failure site was reached. Checks retain an open descriptor to the old inode and
compare its content/metadata, inspect the final path, require FAILED rather
than DONE, and check temporary cleanup before teardown. Temp-path collision and
symlink-destination rejection remain covered.

## Regressions and historical attempts

Host `git diff --check`, `make host`, `make test-unit`, and `go test ./...` pass.
The host build has no compiler warnings. Fresh same-UID GET, FILE integration,
structured-control, HC2 reconnect and HC2 recovery selectors all pass.

Guest production strict FILE GET and strict HC2 peercred selectors pass.
Guest **ASan/UBSan strict FILE GET also passes**, including actual production
root daemon, peers 1000/1001, detached completion, both overwrite cases, forged
argument rejection and separate private fault-driver cases. Instruments use
`-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie -no-pie`,
with ASan leak detection/abort-on-error and UBSan halt-on-error enabled.

Native ASan/UBSan FILE integration, same-UID GET, reconnect and HC2 recovery
all pass (`logs/sanitizer-native-*.log`). No sanitizer diagnostic was reported.
The native sanitizer structured-control run failed once at the concurrent
EXEC/FILE phase with last frame `FILE_DONE`, request 0, length 48, error 0.
Its cause is not established; separate focused repeats are recorded below.
All three native sanitizer structured-control repeats pass
(`logs/sanitizer-native-structured-repeat-1.log` through `-3.log`). This does not
erase or causally explain the initial failure.

Earlier attempts are retained, not counted as aggregate PASS:

- `logs/boot-smp2-failed.log`: experimental two-vCPU TCG guest stalled during
  kernel boot, before PID 1/tests. The final launcher restores the proven M3
  single-vCPU configuration.
- `logs/guest-strict-pass-devpts-missing.log`: production A–E, private failure
  cases and strict HC2 credentials passed, but auxiliary FILE integration failed
  its PTY CWD prerequisite. Mounting devtmpfs hid the archive's `/dev/pts`; PID 1
  now creates that directory after mounting `/dev` and checks devpts mount.
  No production PTY/FILE change was made.
- `logs/guest-auxiliary-fail.log`: strict FILE, strict HC2 and sanitizer strict
  FILE all passed. Both ordinary and instrumented auxiliary 10 MiB FILE PUT
  stress cases reported `monitored_put: child timed out`; instrumented HC2
  recovery also failed at `FILE terminal state and notification belong to
  resumed owner` (a ten-second wait). The same native FILE integration and
  sanitizer FILE/recovery runs pass. No timeout was enlarged and no production
  FILE PUT/EXEC code changed. These emulated stress failures are not called
  resolved, nor asserted to be ownership defects without causal evidence.

Final strict-only guest rerun: **PASS**, recorded in `logs/guest-console.log`:

```text
LMUX_FILE_VM_CASE=strict-file-peercred result=PASS exit=0
LMUX_FILE_VM_CASE=strict-hc2-peercred result=PASS exit=0
LMUX_FILE_VM_CASE=sanitizer-strict-file-peercred result=PASS exit=0
LMUX_FILE_VM_REQUIRED_RESULT=PASS
LMUX_FILE_VM_RESULT=PASS
```

The guest powers off normally after these checks. All native structured-control
repeats pass, but the original failure and optional guest stress failures remain
separate open observations, not part of this strict-only PASS claim.

The previously observed EXEC `not connected` / incomplete stdout failures are
not declared fixed. They were not reproduced by this stage's executed focused
checks; unrelated EXEC production code is unchanged.

## Changed files and remaining boundaries

This acceptance stage changes:

- `tests/integration/test_supervisor_integration.c` — production cross-UID
  scenarios, root coordinator, real read/denial/stat/hash evidence, immediate
  cleanup assertions and request-spoofing rejection.
- `docs/host-control.md` — current strict-selector coverage.
- `docs/file-get-ownership-acceptance.md` — this report.

The pre-existing fixup diff remains intact, including README and test-driver
changes. Production-file/VERSION preservation hashes are in
`logs/production-preservation.sha256`; HEAD remains `a6d528b`.

This is software acceptance, not hardware acceptance or a release. The existing
trusted-local daemon-authority filesystem policy remains. New destinations use
the initiating peer UID/GID; existing regular destinations retain their old
UID/GID. Size/SHA verification precedes `fchown -> fchmod -> fsync -> rename`.
The destination check is **not atomic CAS** with rename and does not eliminate
adversarial check–rename or parent-path races. No parent-directory fsync is added;
power-loss durability of the directory entry is not promised.
