package main

import (
	"bytes"
	"context"
	"errors"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"syscall"
	"testing"
	"time"

	"golang.org/x/sys/unix"
	"lmux/internal/hc2"
)

func TestAdminProcessForegroundSlowConsumerAndWorker(t *testing.T) {
	root, dir, control, worker, driver := criticalHost(t)
	a := launchMCP(t, root, control, filepath.Join(dir, "runtime"))
	b := launchMCP(t, root, control, filepath.Join(dir, "runtime"))
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
	defer cancel()
	cmd := exec.CommandContext(ctx, filepath.Join(root, "build/host/lmux"), "stream",
		"--control", control, "--", "/bin/sh", "-c", "/bin/dd if=/dev/zero bs=1024 count=2048 2>/dev/null")
	out, err := cmd.StdoutPipe()
	if err != nil {
		t.Fatal(err)
	}
	var stderr bytes.Buffer
	cmd.Stderr = &stderr
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = cmd.Process.Kill() })
	// No stdout reads until the real daemon reports bounded TX saturation.
	tx := regexp.MustCompile(`hc2_client: slot=\d+ serial=\d+ rx=\d+ tx=(\d+)`)
	for {
		status, err := legacyStatus(driver.legacy)
		if err != nil {
			t.Fatal(err)
		}
		full := false
		for _, match := range tx.FindAllStringSubmatch(status, -1) {
			n, _ := strconv.Atoi(match[1])
			if n >= 64000 {
				full = true
			}
		}
		if full {
			break
		}
		if ctx.Err() != nil {
			t.Fatal("foreground never reached measured backpressure", ctx.Err())
		}
	}
	for _, peer := range []*mcpProcess{a, b} {
		waitOperatorFree(t, control)
		command := callTool(t, peer.session, "command_start", map[string]any{"argv": []string{"/bin/true"}})
		waitCommandDone(t, peer.session, command["command_token"].(string))
	}
	data, err := io.ReadAll(out)
	if err != nil || len(data) != 2*1024*1024 || bytes.Count(data, []byte{0}) != len(data) {
		t.Fatal("slow foreground bytes lost", len(data), err)
	}
	if err := cmd.Wait(); err != nil || stderr.Len() != 0 {
		t.Fatal("slow foreground terminal", err, stderr.String())
	}
	live := exec.CommandContext(ctx, filepath.Join(root, "build/host/lmux"), "stream",
		"--control", control, "--", "/bin/cat")
	in, err := live.StdinPipe()
	if err != nil {
		t.Fatal(err)
	}
	output, err := live.StdoutPipe()
	if err != nil {
		t.Fatal(err)
	}
	var lost bytes.Buffer
	live.Stderr = &lost
	if err := live.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = live.Process.Kill() })
	if _, err := in.Write([]byte{123}); err != nil {
		t.Fatal(err)
	}
	var echo [1]byte
	if _, err := io.ReadFull(output, echo[:]); err != nil || echo[0] != 123 {
		t.Fatal("foreground acceptance barrier", echo, err)
	}
	if err := syscall.Kill(worker, syscall.SIGKILL); err != nil {
		t.Fatal(err)
	}
	if err := live.Wait(); err == nil || !strings.Contains(lost.String(), "execution lost") {
		t.Fatal("foreground resurrected after worker replacement", err, lost.String())
	}
}

func TestAdminProcessRetirementLedgerCapacity(t *testing.T) {
	root, dir, control, _, driver := criticalHost(t)
	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
	defer cancel()
	c, _, err := hc2.Dial(ctx, control, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	adminWaitExecReady(t, ctx, c)
	var first string
	for i := 0; i < 17; i++ {
		lease, err := c.AcquireOperator(ctx)
		if err != nil {
			t.Fatal(err)
		}
		marker := filepath.Join(dir, "pid-"+strconv.Itoa(i))
		start, _ := hc2.EncodeExecStart("", []string{"/bin/sh", "-c",
			"echo $$ > " + marker + ".tmp; /bin/mv " + marker + ".tmp " + marker + "; exec /bin/cat"})
		var token [16]byte
		token[0] = byte(i + 1)
		start, _ = hc2.ClassifiedStartPayload(hc2.ExecDebug, token, start)
		if _, err := c.OperatorMutation(ctx, lease.LeaseGeneration, hc2.TypeExecStartClassified, start); err != nil {
			t.Fatal(err)
		}
		// Target acceptance marker; read-only traffic wakes progress, never a
		// timed guess about dispatch. Fixtures are explicitly killed by pidfd
		// AFTER retirement, not by the administrative operation.
		var pid int
		for {
			if data, err := os.ReadFile(marker); err == nil {
				pid, err = strconv.Atoi(strings.TrimSpace(string(data)))
				if err != nil {
					t.Fatal(err)
				}
				break
			}
			if ctx.Err() != nil {
				t.Fatal(ctx.Err())
			}
			adminRequest(t, driver.legacy, "STATUS")
		}
		fd, err := unix.PidfdOpen(pid, 0)
		if err != nil {
			t.Fatal(err)
		}
		snapshot := adminCLI(t, root, driver.legacy, 0, "unlock", "--force")
		id := regexp.MustCompile(`resource=([0-9]+:[0-9]+)[^\n]*state=QUARANTINED`).FindStringSubmatch(snapshot)
		if len(id) != 2 {
			t.Fatal(snapshot)
		}
		driver.command(t, 'T', 't')
		if i == 16 {
			hasAdmin(t, adminCLI(t, root, driver.legacy, 1, "recovery", "acknowledge", id[1], "--force"),
				"RESOURCE_LIMIT", "retired-ledger-full", "changed=no")
			hasAdmin(t, adminCLI(t, root, driver.legacy, 0, "status"),
				"retired_records=16", "critical_pins=1", "state=RECOVERY_REQUIRED")
		} else {
			hasAdmin(t, adminCLI(t, root, driver.legacy, 0, "recovery", "acknowledge", id[1], "--force"),
				"remote_outcome=UNKNOWN")
			if i == 0 {
				first = id[1]
			}
		}
		if err := unix.PidfdSendSignal(fd, unix.SIGTERM, nil, 0); err != nil {
			t.Fatal(err)
		}
		poll := []unix.PollFd{{Fd: int32(fd), Events: unix.POLLIN}}
		if n, err := unix.Poll(poll, 5000); err != nil || n != 1 {
			t.Fatal("fixture death boundary", n, err)
		}
		unix.Close(fd)
	}
	hasAdmin(t, adminCLI(t, root, driver.legacy, 0, "recovery", "show", first),
		"remote_outcome=UNKNOWN", "retained=retired")
}

func TestAdminProcessRetirementPartialControl(t *testing.T) {
	root, _, control, _, driver := criticalHost(t)
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()
	c, _, err := hc2.Dial(ctx, control, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	adminWaitExecReady(t, ctx, c)
	lease, err := c.AcquireOperator(ctx)
	if err != nil {
		t.Fatal(err)
	}
	driver.command(t, 'P', 'a')
	payload, _ := hc2.EncodeExecStart("", []string{"/bin/cat"})
	var token [16]byte
	token[0] = 123
	payload, _ = hc2.ClassifiedStartPayload(hc2.ExecDebug, token, payload)
	completed := make(chan error, 1)
	go func() {
		_, err := c.OperatorMutation(ctx, lease.LeaseGeneration, hc2.TypeExecStartClassified, payload)
		completed <- err
	}()
	driver.conn.SetDeadline(time.Now().Add(5 * time.Second))
	var partial [1]byte
	if _, err := io.ReadFull(driver.conn, partial[:]); err != nil || partial[0] != 'p' {
		t.Fatal("no first-positive-write boundary", partial, err)
	}
	snapshot := adminCLI(t, root, driver.legacy, 0, "unlock", "--force")
	id := regexp.MustCompile(`resource=([0-9]+:[0-9]+)`).FindStringSubmatch(snapshot)
	if len(id) != 2 {
		t.Fatal(snapshot)
	}
	hasAdmin(t, snapshot, "start_dispatched_bytes=1", "exec_id=0")
	hasAdmin(t, adminCLI(t, root, driver.legacy, 1, "recovery", "acknowledge", id[1], "--force"),
		"BUSY", "active-or-queued-or-retiring-control", "changed=no")
	driver.command(t, 'U', 'u')
	if err := <-completed; err != nil {
		t.Fatal("partial original record failed settlement", err)
	}
	driver.command(t, 'T', 't')
	hasAdmin(t, adminCLI(t, root, driver.legacy, 0, "recovery", "acknowledge", id[1], "--force"),
		"ADMIN_OVERRIDE_UNRESOLVED", "remote_outcome=UNKNOWN")
	lease, err = c.AcquireOperator(ctx)
	if err != nil {
		t.Fatal(err)
	}
	_, err = c.OperatorMutation(ctx, lease.LeaseGeneration, hc2.TypeExecStartClassified, payload)
	var fenced *hc2.Error
	if !errors.As(err, &fenced) || fenced.Code != hc2.ErrFenced {
		t.Fatal("retired debug correlation identity reused", err)
	}
	c.Close()
	driver.command(t, 'J', 'j') // age detached sessions, then run production GC
	for i := 0; i < 16; i++ {
		fresh, _, err := hc2.Dial(ctx, control, nil)
		if err != nil {
			t.Fatalf("retired owner retained registry slot at %d: %v", i, err)
		}
		fresh.Close()
	}
	if fresh, _, err := hc2.Dial(ctx, control, nil); err == nil {
		fresh.Close()
		t.Fatal("logical session bound unexpectedly changed")
	}
	hasAdmin(t, adminCLI(t, root, driver.legacy, 0, "recovery", "show", id[1]),
		"retained=retired", "remote_outcome=UNKNOWN")
}

func TestAdminProcessForegroundOwnershipCapacity(t *testing.T) {
	_, _, control, _, driver := criticalHost(t)
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()
	observer, _, err := hc2.Dial(ctx, control, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer observer.Close()
	adminWaitExecReady(t, ctx, observer)
	lease, err := observer.AcquireOperator(ctx)
	if err != nil {
		t.Fatal(err)
	}
	start, _ := hc2.EncodeExecStart("", []string{"/bin/cat"})
	var clients []*hc2.Client
	var refs []uint64
	for i := 0; i < 5; i++ {
		c, _, err := hc2.DialSession(ctx, control, nil, nil) // deliberately no logical session
		if err != nil {
			t.Fatal(err)
		}
		defer c.Close()
		fr, err := c.Request(ctx, 90, start) // FOREGROUND_START, host-local only
		if i == 4 {
			var full *hc2.Error
			if !errors.As(err, &full) || full.Code != hc2.ErrResourceLimit {
				t.Fatal("foreground exceeded shared four-EXEC capacity", err)
			}
			break
		}
		if err != nil {
			t.Fatal(err)
		}
		state, ok := hc2.DecodeExecState(fr.Payload)
		if !ok {
			t.Fatal("bad foreground START state")
		}
		clients = append(clients, c)
		refs = append(refs, state.Ref)
	}
	for _, typ := range []uint16{hc2.TypeExecStdinData, hc2.TypeExecStdinClose,
		hc2.TypeExecSignal, hc2.TypeExecRelease, hc2.TypeExecAttach, hc2.TypeExecStatus} {
		p := append(hc2.U64Payload(refs[0]), 1)
		if _, err := clients[1].Request(ctx, typ, p); err == nil {
			t.Fatalf("numeric ref granted foreign foreground operation %d", typ)
		}
	}
	if _, err := clients[0].Request(ctx, hc2.TypeOperatorAcquire, nil); err == nil {
		t.Fatal("foreground gained MCP lease")
	}
	state, err := observer.OperatorStatus(ctx)
	if err != nil || state.LeaseGeneration != lease.LeaseGeneration {
		t.Fatal("foreground changed ordinary MCP authority", state, err)
	}
	if _, err := observer.ReleaseOperator(ctx, lease.LeaseGeneration); err != nil {
		t.Fatal("foreground retained MCP lease", err)
	}
	hasAdmin(t, adminRequest(t, driver.legacy, "STATUS"), "operator=0", "ordinary_exec=4")
}

func TestAdminProcessForegroundUnclassifiedGate(t *testing.T) {
	root, _, control, _, driver := criticalHost(t)
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	owner, _, err := hc2.Dial(ctx, control, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer owner.Close()
	adminWaitExecReady(t, ctx, owner)
	lease, err := owner.AcquireOperator(ctx)
	if err != nil {
		t.Fatal(err)
	}
	start, _ := hc2.EncodeExecStart("", []string{"/bin/cat"})
	if _, err := owner.OperatorMutation(ctx, lease.LeaseGeneration, hc2.TypeExecStart, start); err != nil {
		t.Fatal(err)
	}
	foreground, _, err := hc2.DialSession(ctx, control, nil, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer foreground.Close()
	if _, err := foreground.Request(ctx, 90, start); err == nil {
		t.Fatal("foreground bypassed live unclassified resource")
	}
	snapshot := adminCLI(t, root, driver.legacy, 0, "unlock", "--force")
	id := regexp.MustCompile(`resource=([0-9]+:[0-9]+)`).FindStringSubmatch(snapshot)
	if len(id) != 2 {
		t.Fatal(snapshot)
	}
	if _, err := foreground.Request(ctx, 90, start); err == nil {
		t.Fatal("foreground bypassed unclassified recovery")
	}
	driver.command(t, 'T', 't')
	hasAdmin(t, adminCLI(t, root, driver.legacy, 0, "recovery", "acknowledge", id[1], "--force"),
		"remote_outcome=UNKNOWN", "class=0")
	if _, err := foreground.Request(ctx, 90, start); err != nil {
		t.Fatal("acknowledged unclassified resource still blocked foreground", err)
	}
}

// Real foreground CLI: pipe boundaries, not timing, prove that START and the
// binary data path are admitted before the next administrative transition.
func TestAdminProcessCombinedForegroundRetirement(t *testing.T) {
	a, b, _, driver, control, _ := realDebugPair(t)
	root, legacy := repoRoot(t), driver.legacy
	ordinary := callTool(t, a.session, "command_start", map[string]any{"argv": []string{"/bin/cat"}})
	ordinaryToken := ordinary["command_token"].(string)
	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
	defer cancel()
	cmd := exec.CommandContext(ctx, filepath.Join(root, "build/host/lmux"), "stream",
		"--control", control, "--", "/bin/sh", "-c", "cat; printf '\\000\\377ERR' >&2; exit 7")
	in, err := cmd.StdinPipe()
	if err != nil {
		t.Fatal(err)
	}
	out, err := cmd.StdoutPipe()
	if err != nil {
		t.Fatal(err)
	}
	var stderr bytes.Buffer
	cmd.Stderr = &stderr
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = cmd.Process.Kill() })
	echo := func(data []byte) {
		t.Helper()
		if _, err := in.Write(data); err != nil {
			t.Fatal(err)
		}
		got := make([]byte, len(data))
		if _, err := io.ReadFull(out, got); err != nil {
			t.Fatal(err)
		}
		if !bytes.Equal(data, got) {
			t.Fatal("foreground binary mismatch")
		}
	}
	echo([]byte{0, 255, 13, 10, 128, 1})
	before := adminCLI(t, root, legacy, 0, "status")
	hasAdmin(t, before, "foreground=1", "ordinary_exec=2")
	// Two real MCPs continue taking FIFO admissions while foreground owns no
	// operator generation. Neither may adopt the other's command.
	waitOperatorFree(t, control)
	peer := callTool(t, b.session, "command_start", map[string]any{"argv": []string{"/bin/true"}})
	waitCommandDone(t, b.session, peer["command_token"].(string))
	expectToolError(t, b.session, "command_status", map[string]any{"command_token": ordinaryToken}, "NOT_FOUND")
	waitOperatorFree(t, control)
	debug := startRealDebug(t, a)
	debugToken := debug["debug_token"].(string)
	snapshot := adminCLI(t, root, legacy, 0, "status")
	id := regexp.MustCompile(`resource=([0-9]+:[0-9]+)[^\n]*class=2`).FindStringSubmatch(snapshot)
	if len(id) != 2 {
		t.Fatal(snapshot)
	}
	// Acknowledgement cannot secretly revoke a live operator.
	hasAdmin(t, adminCLI(t, root, legacy, 1, "recovery", "acknowledge", id[1], "--force"),
		"BUSY", "authority-still-valid")
	blocked := exec.CommandContext(ctx, filepath.Join(root, "build/host/lmux"), "stream",
		"--control", control, "--", "/bin/true")
	if output, err := blocked.CombinedOutput(); err == nil || !strings.Contains(string(output), "start failed") {
		t.Fatalf("foreground bypassed live GDB: %s %v", output, err)
	}
	adminCLI(t, root, legacy, 0, "unlock", "--force")
	echo([]byte("foreground survives MCP force\x00\xff"))
	blocked = exec.CommandContext(ctx, filepath.Join(root, "build/host/lmux"), "stream",
		"--control", control, "--", "/bin/true")
	if output, err := blocked.CombinedOutput(); err == nil || !strings.Contains(string(output), "start failed") {
		t.Fatalf("foreground bypassed recovery: %s %v", output, err)
	}
	driver.command(t, 'T', 't')
	hasAdmin(t, adminCLI(t, root, legacy, 0, "recovery", "acknowledge", id[1], "--force"),
		"ADMIN_OVERRIDE_UNRESOLVED", "remote_outcome=UNKNOWN")
	driver.command(t, 'K', 'k') // freeze the actual original START reply + stream ID
	if result := callToolRaw(t, a.session, 5*time.Second, "debug_interrupt",
		map[string]any{"debug_token": debugToken}); !result.IsError {
		t.Fatal("retired debugger regained authority")
	}
	newCommand := callTool(t, b.session, "command_start", map[string]any{"argv": []string{"/bin/true"}})
	driver.command(t, 'L', 'l') // delayed duplicate original reply on retired stream
	waitCommandDone(t, b.session, newCommand["command_token"].(string))
	fresh := exec.CommandContext(ctx, filepath.Join(root, "build/host/lmux"), "stream",
		"--control", control, "--", "/bin/cat")
	fresh.Stdin = bytes.NewReader([]byte{0, 1, 255, 128})
	if output, err := fresh.CombinedOutput(); err != nil || !bytes.Equal(output, []byte{0, 1, 255, 128}) {
		t.Fatalf("post-retirement foreground: %x %v", output, err)
	}
	echo(bytes.Repeat([]byte{0, 255, 128, 10}, 16384))
	if err := in.Close(); err != nil {
		t.Fatal(err)
	}
	if remainder, err := io.ReadAll(out); err != nil || len(remainder) != 0 {
		t.Fatal("unexpected output after EOF", remainder, err)
	}
	if err := cmd.Wait(); err == nil || cmd.ProcessState.ExitCode() != 7 {
		t.Fatal("foreground exit status", err)
	}
	if !bytes.Equal(stderr.Bytes(), []byte{0, 255, 'E', 'R', 'R'}) {
		t.Fatalf("stderr not binary clean: %x", stderr.Bytes())
	}
	hasAdmin(t, adminCLI(t, root, legacy, 0, "recovery", "show", id[1]),
		"retained=retired", "remote_outcome=UNKNOWN")
}
