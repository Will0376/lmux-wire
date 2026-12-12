package main

import (
	"context"
	"errors"
	"fmt"
	"io"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"syscall"
	"testing"
	"time"

	"github.com/modelcontextprotocol/go-sdk/mcp"
	"golang.org/x/sys/unix"
	"lmux/internal/hc2"
)

func adminRequest(t *testing.T, legacy, request string) string {
	t.Helper()
	c, err := net.DialTimeout("unix", legacy+".mcp", time.Second)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	c.SetDeadline(time.Now().Add(5 * time.Second))
	if _, err := io.WriteString(c, request+"\n"); err != nil {
		t.Fatal(err)
	}
	b, err := io.ReadAll(c)
	if err != nil {
		t.Fatal(err)
	}
	return string(b)
}

func adminCLI(t *testing.T, root, legacy string, want int, args ...string) string {
	t.Helper()
	argv := append([]string{"mcp"}, args...)
	argv = append(argv, "--control", legacy)
	cmd := exec.Command(filepath.Join(root, "build/host/lmux"), argv...)
	b, err := cmd.CombinedOutput()
	code := 0
	if err != nil {
		var exit *exec.ExitError
		if !errors.As(err, &exit) {
			t.Fatal(err)
		}
		code = exit.ExitCode()
	}
	if code != want {
		t.Fatalf("%v: exit=%d want=%d: %s", args, code, want, b)
	}
	return string(b)
}

func hasAdmin(t *testing.T, text string, fields ...string) {
	t.Helper()
	for _, field := range fields {
		if !strings.Contains(text, field) {
			t.Fatalf("missing %q:\n%s", field, text)
		}
	}
	for _, forbidden := range []string{"resume_secret", "debug_token", "credential", "RSP packet"} {
		if strings.Contains(text, forbidden) {
			t.Fatalf("secret in snapshot: %s", text)
		}
	}
}

func adminWaitExecReady(t *testing.T, ctx context.Context, c *hc2.Client) {
	t.Helper()
	for {
		_, err := c.Request(ctx, hc2.TypeExecStatus, hc2.U64Payload(^uint64(0)))
		var reply *hc2.Error
		if errors.As(err, &reply) && reply.Code == hc2.ErrNotFound {
			return // queued read-only STATUS after authoritative INFO
		}
		if ctx.Err() != nil {
			t.Fatal("EXEC INFO readiness", ctx.Err(), err)
		}
		if !errors.As(err, &reply) || reply.Code != hc2.ErrNotConnected {
			t.Fatal("unexpected EXEC readiness error", err)
		}
		select {
		case <-ctx.Done():
			t.Fatal("EXEC INFO readiness", ctx.Err())
		case <-time.After(10 * time.Millisecond):
		}
	}
}

func TestAdminProcessStatusUnlockFIFO(t *testing.T) {
	root, dir, control, _, driver := criticalHost(t)
	legacy := filepath.Join(dir, "legacy")
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()
	a, _, err := hc2.Dial(ctx, control, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer a.Close()
	for i := 0; i < 2; i++ {
		hasAdmin(t, adminCLI(t, root, legacy, 0, "unlock"), "changed=no", "state=FREE")
	}
	lease, err := a.AcquireOperator(ctx)
	if err != nil {
		t.Fatal(err)
	}
	hasAdmin(t, adminCLI(t, root, legacy, 0, "status"), "state=OWNED",
		fmt.Sprintf("generation=%d", lease.Generation), "owner=attached", "truncated=no")
	now, err := a.OperatorStatus(ctx)
	if err != nil || now.Generation != lease.Generation {
		t.Fatal("status changed generation", now, err)
	}
	adminCLI(t, root, legacy, 0, "unlock")
	start, _ := hc2.EncodeExecStart("", []string{"/bin/true"})
	_, mutationErr := a.OperatorMutation(ctx, lease.LeaseGeneration, hc2.TypeExecStart, start)
	var fenced *hc2.Error
	if !errors.As(mutationErr, &fenced) || fenced.Code != hc2.ErrFenced {
		t.Fatal("administrative safe unlock did not fence mutation", mutationErr)
	}
	if _, err := a.ReleaseOperator(ctx, lease.LeaseGeneration); err == nil {
		t.Fatal("old generation valid")
	}
	b, _, err := hc2.Dial(ctx, control, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer b.Close()
	c, _, err := hc2.Dial(ctx, control, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	lease, err = a.AcquireOperator(ctx)
	if err != nil {
		t.Fatal(err)
	}
	// Hold A at a real pin boundary so both waiters enter before handoff.
	driver.command(t, 'E', 'e')
	b.AcquireOperator(ctx)
	c.AcquireOperator(ctx)
	driver.command(t, 'X', 'x')
	bs, err := b.OperatorStatus(ctx)
	if err != nil || bs.SessionState != hc2.OperatorOwner {
		t.Fatal(bs, err)
	}
	hasAdmin(t, adminCLI(t, root, legacy, 1, "unlock"), "ERR BUSY", "admission_guard")
	if _, err = b.ReleaseOperator(ctx, bs.LeaseGeneration); err != nil {
		t.Fatal(err)
	}
	cs, err := c.OperatorStatus(ctx)
	if err != nil || cs.SessionState != hc2.OperatorOwner {
		t.Fatal("FIFO C", cs, err)
	}
	// HC2 has no force/unpin message or arbitrary inner mutation.
	before, _ := c.OperatorStatus(ctx)
	if _, err := a.Request(ctx, 91, []byte("UNLOCK FORCE")); err == nil {
		t.Fatal("HC2 force accepted")
	}
	after, _ := c.OperatorStatus(ctx)
	if before.Generation != after.Generation {
		t.Fatal("unknown HC2 changed authority")
	}
	hasAdmin(t, adminCLI(t, root, legacy, 1, "recovery", "show", "0:0"), "NOT_FOUND")
	hasAdmin(t, adminRequest(t, legacy, "RECOVERY ACKNOWLEDGE 0:0"), "NOT_FOUND")
}

func TestAdminProcessDebugForce(t *testing.T) {
	a, b, _, driver, _, _ := realDebugPair(t)
	root, legacy := repoRoot(t), driver.legacy
	st := startRealDebug(t, a)
	token := st["debug_token"].(string)
	before := adminCLI(t, root, legacy, 0, "status")
	hasAdmin(t, before, "critical_pins=1", "state=OWNED", "terminal_evidence=0")
	hasAdmin(t, adminCLI(t, root, legacy, 1, "unlock"), "ERR BUSY", "critical_pin")
	if before != adminCLI(t, root, legacy, 0, "status") {
		t.Fatal("BUSY changed snapshot")
	}
	forced := adminCLI(t, root, legacy, 0, "unlock", "--force")
	hasAdmin(t, forced, "authority-revoked", "recovery_complete=no",
		"state=RECOVERY_REQUIRED", "state=QUARANTINED", "critical_pins=1", "target_cleanup=none")
	identity := regexp.MustCompile(`resource=([0-9]+:[0-9]+)`).FindStringSubmatch(forced)
	if len(identity) != 2 {
		t.Fatal(forced)
	}
	hasAdmin(t, adminCLI(t, root, legacy, 0, "recovery", "show", identity[1]),
		"remote_outcome=UNRESOLVED", "manual_override=requires-revoked-authority-and-local-settlement")
	hasAdmin(t, adminCLI(t, root, legacy, 0, "unlock", "--force"), "changed=no", "critical_pins=1")
	expectToolError(t, a.session, "debug_interrupt", map[string]any{"debug_token": token}, "RECOVERY_REQUIRED")
	callTool(t, b.session, "lmux_status", map[string]any{})
	expectToolError(t, b.session, "command_start", map[string]any{"argv": []string{"/bin/true"}}, "RECOVERY_REQUIRED")
	hasAdmin(t, adminCLI(t, root, legacy, 0, "recovery", "list"), "state=QUARANTINED", "remote_outcome=UNRESOLVED")
	driver.command(t, 'T', 't')
	hasAdmin(t, adminCLI(t, root, legacy, 0, "recovery", "acknowledge", identity[1], "--force"),
		"ADMIN_OVERRIDE_UNRESOLVED", "remote_outcome=UNKNOWN", "admission_effect=none")
	hasAdmin(t, adminCLI(t, root, legacy, 0, "recovery", "show", identity[1]),
		"retained=retired", "authority=permanently-fenced", "remote_outcome=UNKNOWN")
	hasAdmin(t, adminCLI(t, root, legacy, 0, "recovery", "acknowledge", identity[1], "--force"),
		"already-acknowledged", "changed=no")
	if _, pins, _ := driver.snapshot(t); pins != 0 {
		t.Fatal("retirement retained managed pin")
	}
	next := callTool(t, b.session, "command_start", map[string]any{"argv": []string{"/bin/true"}})
	waitCommandDone(t, b.session, next["command_token"].(string))
	expectToolError(t, a.session, "debug_interrupt", map[string]any{"debug_token": token}, "RECOVERY_REQUIRED")
}

func TestAdminProcessOrdinaryOwnership(t *testing.T) {
	root, dir, control, _ := multiHost(t) // unmodified production host binary
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()
	a, _, err := hc2.Dial(ctx, control, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer a.Close()
	adminWaitExecReady(t, ctx, a)
	lease, err := a.AcquireOperator(ctx)
	if err != nil {
		t.Fatal(err)
	}
	start, _ := hc2.EncodeExecStart("", []string{"/bin/cat"})
	payload, _ := hc2.ClassifiedStartPayload(hc2.ExecOrdinary, [16]byte{}, start)
	fr, err := a.OperatorMutation(ctx, lease.LeaseGeneration, hc2.TypeExecStartClassified, payload)
	if err != nil {
		t.Fatal(err)
	}
	execution, ok := hc2.DecodeExecState(fr.Payload)
	if !ok {
		t.Fatal("bad START reply")
	}
	adminCLI(t, root, filepath.Join(dir, "legacy"), 0, "unlock")
	b, _, err := hc2.Dial(ctx, control, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer b.Close()
	successor, err := b.AcquireOperator(ctx)
	if err != nil {
		t.Fatal(err)
	}
	_, err = b.OperatorMutation(ctx, successor.LeaseGeneration, hc2.TypeExecSignal, hc2.SignalPayload(execution.Ref, 1))
	var denied *hc2.Error
	if !errors.As(err, &denied) || denied.Code != hc2.ErrNotFound {
		t.Fatal("ownership transferred", err)
	}
	for _, action := range [][]string{{"status"}, {"unlock", "--force"}} {
		adminCLI(t, root, filepath.Join(dir, "legacy"), 0, action...)
		fr, err = a.Request(ctx, hc2.TypeExecStatus, hc2.U64Payload(execution.Ref))
		if err != nil {
			t.Fatal(err)
		}
		current, ok := hc2.DecodeExecState(fr.Payload)
		if !ok || current.TargetExecID != execution.TargetExecID || current.State != execution.State ||
			current.Flags&hc2.ExecFlagRecoveryRequired != 0 {
			t.Fatal("administrative action destroyed ordinary EXEC", current)
		}
	}
}

func TestAdminProcessPartialTransport(t *testing.T) {
	a, b, proxy, driver, _, _ := realDebugPair(t)
	st := startRealDebug(t, a)
	token := st["debug_token"].(string)
	driver.command(t, 'S', 'a')
	done := make(chan error, 1)
	go func() {
		ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
		defer cancel()
		_, err := a.session.CallTool(ctx, &mcp.CallToolParams{
			Name: "debug_continue", Arguments: map[string]any{"debug_token": token}})
		done <- err
	}()
	driver.conn.SetDeadline(time.Now().Add(5 * time.Second))
	var partial [1]byte
	if _, err := io.ReadFull(driver.conn, partial[:]); err != nil || partial[0] != 's' {
		t.Fatal("missing first-byte transport boundary", partial, err)
	}
	hasAdmin(t, adminCLI(t, repoRoot(t), driver.legacy, 0, "unlock", "--force"),
		"state=QUARANTINED", "terminal_evidence=0", "target_cleanup=none")
	bytes, pins, quarantine := driver.snapshot(t)
	if bytes != driver.partialBefore+1 || pins != 1 || quarantine != 1 {
		t.Fatal("lost partial transport evidence", bytes, pins, quarantine)
	}
	driver.command(t, 'U', 'u')
	for i := 0; i < 8; i++ {
		callTool(t, b.session, "lmux_status", map[string]any{})
	}
	after, _, _ := driver.snapshot(t)
	if after != bytes {
		t.Fatal("old RSP bytes replayed", after, bytes)
	}
	if err := <-done; err != nil {
		t.Fatal(err)
	}
	for _, typ := range []uint16{hc2.TypeExecSignal, hc2.TypeExecRelease, hc2.TypeExecStdinClose} {
		if proxy.count(typ) != 0 {
			t.Fatal("administrative force issued target cleanup", typ)
		}
	}
}

func TestAdminProcessOfflineAvailability(t *testing.T) {
	if os.Getenv("LMUX_MCP_IT") == "" {
		t.Skip("set LMUX_MCP_IT=1")
	}
	root, dir := repoRoot(t), t.TempDir()
	legacy := filepath.Join(dir, "legacy")
	host := startCmd(t, root, "build/host/lmuxd", "--role", "host", "--carrier-connect",
		filepath.Join(dir, "offline"), "--control", legacy, "--structured-control", filepath.Join(dir, "hc2"))
	t.Cleanup(func() { stopCmd(host) })
	deadline := time.Now().Add(5 * time.Second)
	for {
		if _, err := os.Stat(legacy + ".mcp"); err == nil {
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("offline administrative socket not created")
		}
		time.Sleep(10 * time.Millisecond)
	}
	hasAdmin(t, adminCLI(t, root, legacy, 0, "status"), "state=FREE", "owner=none")
	hasAdmin(t, adminCLI(t, root, legacy, 0, "unlock"), "changed=no")
	hasAdmin(t, adminCLI(t, root, legacy, 0, "recovery", "list"), "truncated=no")
	hasAdmin(t, adminRequest(t, legacy, "STATUS\x00\nUNLOCK FORCE"), "BAD_REQUEST")
	// Bounded pending admin connections do not displace legacy/HC2 or stall poll.
	var idle []net.Conn
	for i := 0; i < 4; i++ {
		c, err := net.Dial("unix", legacy+".mcp")
		if err != nil {
			t.Fatal(err)
		}
		defer c.Close()
		idle = append(idle, c)
		io.WriteString(c, "STA") // incomplete; no snapshot or side effects
	}
	if _, err := legacyStatus(legacy); err != nil {
		t.Fatal("admin stalled legacy", err)
	}
	excess, err := net.Dial("unix", legacy+".mcp")
	if err != nil {
		t.Fatal(err)
	}
	defer excess.Close()
	excess.SetDeadline(time.Now().Add(5 * time.Second))
	full, err := io.ReadAll(excess)
	if err != nil {
		t.Fatal(err)
	}
	hasAdmin(t, string(full), "RESOURCE_LIMIT")
	for _, c := range idle {
		c.Close()
	}
}

func TestAdminProcessCLIFraming(t *testing.T) {
	if os.Getenv("LMUX_MCP_IT") == "" {
		t.Skip("set LMUX_MCP_IT=1")
	}
	root, legacy := repoRoot(t), filepath.Join(t.TempDir(), "legacy")
	hasAdmin(t, adminCLI(t, root, legacy, 1, "status"), "NOT_CONNECTED")
	ln, err := net.Listen("unix", legacy+".mcp")
	if err != nil {
		t.Fatal(err)
	}
	defer ln.Close()
	done := make(chan error, 1)
	go func() {
		c, err := ln.Accept()
		if err != nil {
			done <- err
			return
		}
		defer c.Close()
		c.SetDeadline(time.Now().Add(5 * time.Second))
		var line [7]byte
		if _, err := io.ReadFull(c, line[:]); err != nil {
			done <- err
			return
		}
		if string(line[:]) != "STATUS\n" {
			done <- fmt.Errorf("unexpected CLI request %q", line)
			return
		}
		_, err = io.WriteString(c, "OK MCP snapshot\nstate=FREE\n") // interrupted before END marker
		done <- err
	}()
	hasAdmin(t, adminCLI(t, root, legacy, 1, "status"), "IO_ERROR", "incomplete administrative reply")
	if err := <-done; err != nil {
		t.Fatal(err)
	}
}

func TestAdminProcessMCPDeath(t *testing.T) {
	a, b, _, driver, _, _ := realDebugPair(t)
	startRealDebug(t, a)
	a.stop(t, syscall.SIGKILL)
	callTool(t, b.session, "lmux_status", map[string]any{})
	status := adminCLI(t, repoRoot(t), driver.legacy, 0, "status")
	hasAdmin(t, status, "owner=detached", "critical_pins=1", "OWNER_GONE", "remote_outcome=UNRESOLVED")
	hasAdmin(t, adminCLI(t, repoRoot(t), driver.legacy, 1, "unlock"), "BUSY", "critical_pins=1")
	hasAdmin(t, adminCLI(t, repoRoot(t), driver.legacy, 0, "unlock", "--force"),
		"state=QUARANTINED", "critical_pins=1", "RECOVERY_REQUIRED")
	callTool(t, b.session, "lmux_status", map[string]any{})
}

func TestAdminProcessRecoveryEvidenceAndWorker(t *testing.T) {
	a, b, _, driver, _, worker := realDebugPair(t)
	st := startRealDebug(t, a)
	legacy, root := driver.legacy, repoRoot(t)
	before := adminCLI(t, root, legacy, 0, "recovery", "list")
	identity := regexp.MustCompile(`resource=([0-9]+:[0-9]+)`).FindStringSubmatch(before)
	if len(identity) != 2 {
		t.Fatal(before)
	}
	remotePID, err := os.ReadFile(driver.pidMarker)
	if err != nil {
		t.Fatal(err)
	}
	pid, err := strconv.Atoi(string(remotePID))
	if err != nil {
		t.Fatal(err)
	}
	remote, err := unix.PidfdOpen(pid, 0)
	if err != nil {
		t.Fatal(err)
	}
	defer unix.Close(remote)
	adminCLI(t, root, legacy, 0, "unlock", "--force")
	// Out-of-band isolated test fixture intervention. Admin sends no remote signal.
	if err := unix.PidfdSendSignal(remote, syscall.SIGTERM, nil, 0); err != nil {
		t.Fatal(err)
	}
	deadline := time.Now().Add(5 * time.Second)
	for {
		status := adminCLI(t, root, legacy, 0, "recovery", "show", identity[1])
		if strings.Contains(status, "state=RESOLVED") {
			hasAdmin(t, status, "terminal_evidence=1", "remote_outcome=TERMINAL")
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("terminal evidence not reconciled", status)
		}
		callTool(t, b.session, "lmux_status", map[string]any{})
	}
	hasAdmin(t, adminCLI(t, root, legacy, 0, "status"), "critical_pins=0")
	// A fresh debug resource has a different identity. Unknown old-worker state
	// must survive simple unlock and worker replacement.
	st = startRealDebug(t, b)
	_ = st
	if err := syscall.Kill(worker, syscall.SIGKILL); err != nil {
		t.Fatal(err)
	}
	deadline = time.Now().Add(10 * time.Second)
	for {
		status := adminCLI(t, root, legacy, 0, "status")
		if strings.Contains(status, "state=QUARANTINED") {
			hasAdmin(t, status, "critical_pins=1", "REMOTE_LOST", "remote_outcome=UNRESOLVED")
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("worker loss not quarantined", status)
		}
	}
	hasAdmin(t, adminCLI(t, root, legacy, 1, "unlock"), "ERR BUSY", "critical_pins=1")
	hasAdmin(t, adminCLI(t, root, legacy, 0, "unlock", "--force"), "critical_pins=1", "RECOVERY_REQUIRED")
}

// Strict selector: never substitutes same-UID testing for cross-UID acceptance.
// The helper's kernel credentials, not request text, choose authorization.
func TestAdminPeerHelper(t *testing.T) {
	if os.Getenv("LMUX_ADMIN_PEER_HELPER") == "" {
		return
	}
	if os.Getuid() != os.Geteuid() || os.Getgid() != os.Getegid() {
		fmt.Fprintln(os.Stdout, "credential transition incomplete")
		os.Exit(5)
	}
	fmt.Fprintf(os.Stdout, "peer uid=%d euid=%d gid=%d egid=%d\n",
		os.Getuid(), os.Geteuid(), os.Getgid(), os.Getegid())
	c, err := net.DialTimeout("unix", os.Getenv("LMUX_ADMIN_PEER_PATH"), time.Second)
	if err != nil {
		fmt.Fprintln(os.Stdout, err)
		os.Exit(3)
	}
	defer c.Close()
	c.SetDeadline(time.Now().Add(5 * time.Second))
	io.WriteString(c, os.Getenv("LMUX_ADMIN_PEER_REQUEST")+"\n")
	b, err := io.ReadAll(c)
	if err != nil {
		fmt.Fprintln(os.Stdout, err)
		os.Exit(4)
	}
	os.Stdout.Write(b)
	os.Exit(0)
}

func TestAdminStrictAuthorization(t *testing.T) {
	if os.Getenv("LMUX_ADMIN_STRICT") == "" {
		t.Skip("strict cross-UID selector: LMUX_ADMIN_STRICT=1")
	}
	if os.Geteuid() != 0 {
		t.Fatal("BLOCKED: strict administrative acceptance requires root with setuid/setgid")
	}
	root := repoRoot(t)
	dir, err := os.MkdirTemp("/tmp/opencode", "lmux-admin-strict-")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { os.RemoveAll(dir) })
	if err = os.Chmod(dir, 0755); err != nil {
		t.Fatal(err)
	}
	exe, err := os.ReadFile(os.Args[0])
	if err != nil {
		t.Fatal(err)
	}
	helper := filepath.Join(dir, "peer")
	if err = os.WriteFile(helper, exe, 0755); err != nil {
		t.Fatal(err)
	}
	// Package TestMain deliberately uses umask 0077. This isolated copied
	// executable must actually be executable by the foreign credential probes.
	if err = os.Chmod(helper, 0755); err != nil {
		t.Fatal(err)
	}
	legacy := filepath.Join(dir, "legacy")
	sup := startCmd(t, root, "build/host/lmuxd", "--supervisor", "--carrier-listen", filepath.Join(dir, "carrier"))
	t.Cleanup(func() { stopCmd(sup) })
	waitChildPID(t, sup.Process.Pid, 10*time.Second)
	host := startCmd(t, root, "build/host/lmuxd", "--role", "host", "--carrier-connect",
		filepath.Join(dir, "carrier"), "--control", legacy, "--structured-control", filepath.Join(dir, "hc2"))
	t.Cleanup(func() { stopCmd(host) })
	// This fixture intentionally configures EXEC only, not a FILE endpoint.
	waitLegacyServices(t, legacy, "__exec", "LMUX/2")
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()
	a, _, err := hc2.Dial(ctx, filepath.Join(dir, "hc2"), nil)
	if err != nil {
		t.Fatal(err)
	}
	defer a.Close()
	// Read-only INFO barrier before first and only START.
	adminWaitExecReady(t, ctx, a)
	lease, err := a.AcquireOperator(ctx)
	if err != nil {
		t.Fatal(err)
	}
	var token [16]byte
	token[0] = 77
	start, _ := hc2.EncodeExecStart("", []string{"/bin/cat"})
	payload, _ := hc2.ClassifiedStartPayload(hc2.ExecDebug, token, start)
	if _, err = a.OperatorMutation(ctx, lease.LeaseGeneration, hc2.TypeExecStartClassified, payload); err != nil {
		t.Fatal(err)
	}
	b, _, err := hc2.Dial(ctx, filepath.Join(dir, "hc2"), nil)
	if err != nil {
		t.Fatal(err)
	}
	defer b.Close()
	if _, err = b.AcquireOperator(ctx); err != nil {
		t.Fatal(err)
	}
	stable := func(text string) string {
		var lines []string
		for _, line := range strings.Split(text, "\n") {
			if strings.HasPrefix(line, "state=") || strings.HasPrefix(line, "pin ") ||
				strings.HasPrefix(line, "resource=") || strings.HasPrefix(line, "waiter ") {
				lines = append(lines, line)
			}
		}
		return strings.Join(lines, "\n")
	}
	baseline := stable(adminRequest(t, legacy, "STATUS"))
	hasAdmin(t, baseline, "waiters=1", "critical_ref=", "terminal_evidence=0")
	criticalID := regexp.MustCompile(`resource=([0-9]+:[0-9]+)`).FindStringSubmatch(baseline)
	if len(criticalID) != 2 {
		t.Fatal("strict fixture lacks exact critical identity", baseline)
	}
	hasAdmin(t, adminRequest(t, legacy, "UNLOCK"), "ERR BUSY", "critical_pins=1")
	for _, ids := range [][2]uint32{{65534, 65534}, {65533, 0}, {65534, 1000}} {
		for _, request := range []string{"UNLOCK", "UNLOCK FORCE", "RECOVERY ACKNOWLEDGE " + criticalID[1], "UNLOCK FORCE uid=0 gid=0 role=admin"} {
			cmd := exec.Command(helper, "-test.run=^TestAdminPeerHelper$")
			cmd.Env = append(os.Environ(), "LMUX_ADMIN_PEER_HELPER=1",
				"LMUX_ADMIN_PEER_PATH="+legacy+".mcp", "LMUX_ADMIN_PEER_REQUEST="+request)
			cmd.SysProcAttr = &syscall.SysProcAttr{Credential: &syscall.Credential{Uid: ids[0], Gid: ids[1], NoSetGroups: false}}
			out, err := cmd.CombinedOutput()
			if err != nil {
				t.Fatalf("cross-UID helper failed, not PASS: %v: %s", err, out)
			}
			hasAdmin(t, string(out), "ERR UNAUTHORIZED")
			hasAdmin(t, string(out), fmt.Sprintf("peer uid=%d euid=%d gid=%d egid=%d",
				ids[0], ids[0], ids[1], ids[1]))
			t.Logf("kernel credential probe %s: %s", request, out)
			if got := stable(adminRequest(t, legacy, "STATUS")); got != baseline {
				t.Fatal("unauthorized side effect", got, baseline)
			}
		}
	}
	// Fresh accepted sockets/fd reuse do not inherit an earlier peer's privilege.
	hasAdmin(t, adminRequest(t, legacy, "UNLOCK FORCE"), "OK MCP", "changed=yes", "critical_pins=1", "RECOVERY_REQUIRED")
	fencedSnapshot := stable(adminRequest(t, legacy, "STATUS"))
	for i := 0; i < 8; i++ {
		request := "UNLOCK FORCE"
		if i%2 == 0 {
			// This resource is now fenced: acknowledgement is functional,
			// not merely denied by the old still-valid authority barrier.
			request = "RECOVERY ACKNOWLEDGE " + criticalID[1]
		}
		cmd := exec.Command(helper, "-test.run=^TestAdminPeerHelper$")
		cmd.Env = append(os.Environ(), "LMUX_ADMIN_PEER_HELPER=1", "LMUX_ADMIN_PEER_PATH="+legacy+".mcp", "LMUX_ADMIN_PEER_REQUEST="+request)
		cmd.SysProcAttr = &syscall.SysProcAttr{Credential: &syscall.Credential{Uid: 65534, Gid: 65534}}
		out, err := cmd.CombinedOutput()
		if err != nil {
			t.Fatal(err, string(out))
		}
		hasAdmin(t, string(out), "UNAUTHORIZED")
		t.Logf("fresh fenced-resource probe %s: %s", request, out)
		if got := stable(adminRequest(t, legacy, "STATUS")); got != fencedSnapshot {
			t.Fatal("fd reuse inherited authority", got, fencedSnapshot)
		}
	}
	cmd := exec.Command(helper, "-test.run=^TestAdminPeerHelper$")
	cmd.Env = append(os.Environ(), "LMUX_ADMIN_PEER_HELPER=1", "LMUX_ADMIN_PEER_PATH="+legacy+".mcp", "LMUX_ADMIN_PEER_REQUEST=STATUS")
	cmd.SysProcAttr = &syscall.SysProcAttr{Credential: &syscall.Credential{Uid: 65534, Gid: 65534}}
	out, err := cmd.CombinedOutput()
	if err != nil {
		t.Fatal(err, string(out))
	}
	hasAdmin(t, string(out), "OK MCP snapshot", "critical_pins=1", "RECOVERY_REQUIRED")
	// Prove the same exact request can now retire the resource as root.
	// Read-only STATUS settles behind the previous transaction/retirement lane.
	adminWaitExecReady(t, ctx, a)
	hasAdmin(t, adminRequest(t, legacy, "RECOVERY ACKNOWLEDGE "+criticalID[1]),
		"ADMIN_OVERRIDE_UNRESOLVED", "acknowledged=yes", "remote_outcome=UNKNOWN")
	hasAdmin(t, adminRequest(t, legacy, "RECOVERY SHOW "+criticalID[1]),
		"ADMIN_OVERRIDE_UNRESOLVED", "admission_effect=none")
}
