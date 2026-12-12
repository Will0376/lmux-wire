package main

import (
	"bytes"
	"context"
	"encoding/binary"
	"encoding/hex"
	"errors"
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

type operatorDriver struct {
	conn          net.Conn
	legacy        string
	partialBefore uint64
	idleMarker    string
	pidMarker     string
}

func criticalHost(t *testing.T) (root, dir, control string, worker int, driver *operatorDriver) {
	t.Helper()
	if os.Getenv("LMUX_MCP_IT") == "" {
		t.Skip("set LMUX_MCP_IT=1")
	}
	root, dir = repoRoot(t), t.TempDir()
	carrier, legacy := filepath.Join(dir, "carrier"), filepath.Join(dir, "legacy")
	control = filepath.Join(dir, "hc2")
	sup := startCmd(t, root, "build/host/lmuxd", "--supervisor", "--carrier-listen", carrier)
	t.Cleanup(func() { stopCmd(sup) })
	worker = waitChildPID(t, sup.Process.Pid, 10*time.Second)
	pair, err := unix.Socketpair(unix.AF_UNIX, unix.SOCK_STREAM|unix.SOCK_CLOEXEC, 0)
	if err != nil {
		t.Fatal(err)
	}
	parent, child := os.NewFile(uintptr(pair[0]), "driver-parent"), os.NewFile(uintptr(pair[1]), "driver-child")
	conn, err := net.FileConn(parent)
	parent.Close()
	if err != nil {
		t.Fatal(err)
	}
	cmd := exec.Command(filepath.Join(root, "build/host/lmuxd-operator-test"), "--role", "host", "--carrier-connect", carrier,
		"--control", legacy, "--structured-control", control, "--file", "files:"+filepath.Join(dir, "files"))
	cmd.ExtraFiles = []*os.File{child}
	cmd.Env = append(os.Environ(), "LMUX_TEST_OPERATOR_FD=3")
	cmd.Stderr = os.Stderr
	cmd.SysProcAttr = &syscall.SysProcAttr{Setpgid: true}
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	child.Close()
	t.Cleanup(func() { conn.Close(); stopCmd(cmd) })
	waitLegacyReady(t, legacy)
	driver = &operatorDriver{conn: conn, legacy: legacy}
	return
}
func (d *operatorDriver) command(t *testing.T, c, ack byte) {
	t.Helper()
	d.conn.SetDeadline(time.Now().Add(5 * time.Second))
	if _, err := d.conn.Write([]byte{c}); err != nil {
		t.Fatal(err)
	}
	_, _ = legacyStatus(d.legacy) // wake the poll loop, never time an assumed boundary
	var b [1]byte
	if _, err := io.ReadFull(d.conn, b[:]); err != nil || b[0] != ack {
		t.Fatalf("driver %c: %q %v", c, b, err)
	}
}
func (d *operatorDriver) snapshot(t *testing.T) (bytes, pins, quarantined uint64) {
	d.command(t, 'Q', 'q')
	var p [32]byte
	if _, err := io.ReadFull(d.conn, p[:]); err != nil {
		t.Fatal(err)
	}
	d.partialBefore = binary.LittleEndian.Uint64(p[24:])
	return binary.LittleEndian.Uint64(p[:]), binary.LittleEndian.Uint64(p[8:]), binary.LittleEndian.Uint64(p[16:])
}
func realDebugPair(t *testing.T) (*mcpProcess, *mcpProcess, *hcProxy, *operatorDriver, string, int) {
	t.Helper()
	gdb, err := exec.LookPath("gdb-multiarch")
	if err != nil {
		t.Skip("real gdb-multiarch required")
	}
	t.Setenv("LMUX_MCP_RSP_FIXTURE", "1")
	marker := filepath.Join(t.TempDir(), "rsp-idle")
	t.Setenv("LMUX_MCP_RSP_IDLE_MARKER", marker)
	pidMarker := filepath.Join(t.TempDir(), "remote-pid")
	t.Setenv("LMUX_MCP_RSP_PID_MARKER", pidMarker)
	root, dir, control, worker, driver := criticalHost(t)
	driver.idleMarker = marker
	driver.pidMarker = pidMarker
	proxy := newHCProxy(t, filepath.Join(dir, "proxy-a"), control)
	base := filepath.Join(dir, "runtime")
	a := launchMCP(t, root, proxy.ln.Addr().String(), base, "--gdb", gdb, "--target-gdbserver", os.Args[0])
	b := launchMCP(t, root, control, base, "--gdb", gdb, "--target-gdbserver", os.Args[0])
	return a, b, proxy, driver, control, worker
}
func startRealDebug(t *testing.T, a *mcpProcess) map[string]any {
	t.Helper()
	st := callTool(t, a.session, "debug_start", map[string]any{"mode": "launch", "symbols": "/bin/true", "program": "/bin/fixture"})
	token := st["debug_token"].(string)
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	for {
		st = callTool(t, a.session, "debug_status", map[string]any{"debug_token": token})
		if st["state"] == "STOPPED" {
			return st
		}
		if st["state"] == "QUARANTINED" || ctx.Err() != nil {
			t.Fatalf("real GDB handshake failed: %v", st)
		}
	}
}

func TestMCPGDBCriticalSafeHandoff(t *testing.T) {
	a, b, proxy, driver, control, _ := realDebugPair(t)
	st := startRealDebug(t, a)
	token := st["debug_token"].(string)
	_, pins, _ := driver.snapshot(t)
	if pins != 1 {
		t.Fatal("debug EXEC missing atomic pin", pins)
	}
	for i := 0; i < 2; i++ {
		expectToolError(t, b.session, "command_start", map[string]any{"argv": []string{"/bin/true"}}, "WAITING/BUSY")
	}
	callTool(t, b.session, "lmux_status", map[string]any{})
	expectToolError(t, b.session, "debug_interrupt", map[string]any{"debug_token": token}, "NOT_FOUND")
	expectToolError(t, a.session, "command_start", map[string]any{"argv": []string{"/bin/true"}}, "operator authority")
	// MI operations do not masquerade as cleanup while a peer waits.
	expectToolError(t, a.session, "debug_continue", map[string]any{"debug_token": token}, "BUSY")
	detached := callTool(t, a.session, "debug_detach", map[string]any{"debug_token": token})
	if detached["remote_resolved"] != true {
		t.Fatal("detach lacked authoritative terminal proof")
	}
	if _, pins, _ := driver.snapshot(t); pins != 0 {
		t.Fatal("pin retained after authoritative terminal", pins)
	}
	next := callTool(t, b.session, "command_start", map[string]any{"argv": []string{"/bin/true"}})
	waitCommandDone(t, b.session, next["command_token"].(string))
	if proxy.countDebugStarts() != 1 {
		t.Fatal("duplicate debug START")
	}
	_ = control
}

func TestMCPGDBCriticalForcePartialRSP(t *testing.T) {
	a, b, proxy, driver, _, _ := realDebugPair(t)
	st := startRealDebug(t, a)
	token := st["debug_token"].(string)
	before, _, _ := driver.snapshot(t)
	driver.command(t, 'S', 'a')
	continued := make(chan error, 1)
	go func() {
		ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
		defer cancel()
		_, err := a.session.CallTool(ctx, &mcp.CallToolParams{Name: "debug_continue", Arguments: map[string]any{"debug_token": token}})
		continued <- err
	}()
	// Exactly one positive LMUX transport byte, not an arbitrary sleep.
	driver.conn.SetDeadline(time.Now().Add(5 * time.Second))
	var partial [1]byte
	if _, err := io.ReadFull(driver.conn, partial[:]); err != nil || partial[0] != 's' {
		t.Fatalf("no partial RSP boundary: %q %v", partial, err)
	}
	driver.command(t, 'F', 'f')
	bytes, pins, quarantined := driver.snapshot(t)
	if bytes != driver.partialBefore+1 || driver.partialBefore < before || pins != 1 || quarantined != 1 {
		t.Fatalf("partial force accounting: %d %d %d before=%d", bytes, pins, quarantined, before)
	}
	driver.command(t, 'U', 'u')
	for i := 0; i < 8; i++ {
		callTool(t, b.session, "lmux_status", map[string]any{})
	}
	after, _, _ := driver.snapshot(t)
	if after != bytes {
		t.Fatal("old RSP bytes replayed after force", after, bytes)
	}
	st = callTool(t, a.session, "debug_status", map[string]any{"debug_token": token})
	if st["state"] != "QUARANTINED" {
		t.Fatal("fenced debug did not quarantine", st)
	}
	if err := <-continued; err != nil {
		t.Fatal(err)
	}
	expectToolError(t, a.session, "debug_interrupt", map[string]any{"debug_token": token}, "RECOVERY_REQUIRED")
	expectToolError(t, a.session, "debug_stop", map[string]any{"debug_token": token}, "RECOVERY_REQUIRED")
	acquires := proxy.count(hc2.TypeOperatorAcquire)
	proxy.mu.Lock()
	proxy.drop = true
	proxy.mu.Unlock()
	if r := callToolRaw(t, a.session, 5*time.Second, "lmux_status", map[string]any{}); !r.IsError {
		t.Fatal("missing fenced reconnect barrier")
	}
	st = callTool(t, a.session, "debug_status", map[string]any{"debug_token": token})
	if st["state"] != "QUARANTINED" || proxy.count(hc2.TypeOperatorAcquire) != acquires {
		t.Fatal("fenced resume reacquired debug authority", st)
	}
	r := callToolRaw(t, b.session, 5*time.Second, "command_start", map[string]any{"argv": []string{"/bin/true"}})
	if !r.IsError || (!strings.Contains(toolText(r), "RECOVERY_REQUIRED") && !strings.Contains(toolText(r), "WAITING")) {
		t.Fatal("peer bypassed quarantine", toolText(r))
	}
	for _, typ := range []uint16{hc2.TypeExecSignal, hc2.TypeExecRelease, hc2.TypeExecStdinClose} {
		if proxy.count(typ) != 0 {
			t.Fatal("fencing caused automatic target cleanup", typ)
		}
	}
	// Public numeric identities/known correlation token do not transfer ownership.
	tokenBytes, err := hex.DecodeString(st["critical_resource_token"].(string))
	if err != nil {
		t.Fatal(err)
	}
	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer cancel()
	foreign, _, err := hc2.Dial(ctx, driverControl(t, b), nil)
	if err != nil {
		t.Fatal(err)
	}
	{
		defer foreign.Close()
		if _, err := foreign.Request(ctx, hc2.TypeDebugStatus, tokenBytes); err == nil {
			t.Fatal("foreign critical token became authority")
		}
		var id [16]byte
		copy(id[:], tokenBytes)
		generation, err := strconv.ParseUint(st["operator_generation"].(string), 10, 64)
		if err != nil {
			t.Fatal(err)
		}
		if _, err := foreign.Request(ctx, hc2.TypeDebugQuarantine, hc2.DebugQuarantinePayload(id, generation, hc2.DebugReasonBridge)); err == nil {
			t.Fatal("foreign owner changed critical state")
		}
	}
}

func driverControl(t *testing.T, p *mcpProcess) string {
	t.Helper()
	for i, arg := range p.cmd.Args {
		if arg == "--control" && i+1 < len(p.cmd.Args) {
			return p.cmd.Args[i+1]
		}
	}
	t.Fatal("no MCP control argument")
	return ""
}

func TestMCPGDBCriticalLostStartReply(t *testing.T) {
	a, b, proxy, driver, _, _ := realDebugPair(t)
	proxy.mu.Lock()
	proxy.dropStartReply = true
	proxy.mu.Unlock()
	result := callToolRaw(t, a.session, 10*time.Second, "debug_start", map[string]any{"mode": "launch", "symbols": "/bin/true", "program": "/bin/fixture"})
	if !result.IsError {
		t.Fatal("lost START reply reported success")
	}
	list := callTool(t, a.session, "debug_list", map[string]any{})
	sessions := list["sessions"].([]any)
	if len(sessions) != 1 {
		t.Fatal("ambiguous debug diagnostic lost", list)
	}
	token := sessions[0].(map[string]any)["debug_token"].(string)
	st := callTool(t, a.session, "debug_status", map[string]any{"debug_token": token})
	if st["state"] != "QUARANTINED" {
		t.Fatal("lost START did not quarantine", st)
	}
	if proxy.countDebugStarts() != 1 {
		t.Fatal("ambiguous START replayed")
	}
	_, pins, _ := driver.snapshot(t)
	if pins != 1 {
		t.Fatal("accepted START reply loss removed critical pin")
	}
	result = callToolRaw(t, b.session, 5*time.Second, "command_start", map[string]any{"argv": []string{"/bin/true"}})
	if !result.IsError {
		t.Fatal("unpinned gdbserver after reply loss")
	}
}

func TestMCPGDBCriticalWorkerReplacement(t *testing.T) {
	a, b, proxy, driver, _, worker := realDebugPair(t)
	st := startRealDebug(t, a)
	token := st["debug_token"].(string)
	if err := syscall.Kill(worker, syscall.SIGKILL); err != nil {
		t.Fatal(err)
	}
	deadline := time.Now().Add(10 * time.Second)
	for {
		st = callTool(t, a.session, "debug_status", map[string]any{"debug_token": token})
		if st["state"] == "QUARANTINED" {
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("worker loss not quarantined", st)
		}
	}
	for i := 0; i < 8; i++ {
		callTool(t, b.session, "lmux_status", map[string]any{})
	}
	_, pins, quarantined := driver.snapshot(t)
	if pins != 1 || quarantined != 1 {
		t.Fatal("worker replacement erased uncertain resource", pins, quarantined)
	}
	for _, typ := range []uint16{hc2.TypeExecSignal, hc2.TypeExecRelease, hc2.TypeExecStdinClose} {
		if proxy.count(typ) != 0 {
			t.Fatal("worker loss triggered destructive cleanup")
		}
	}
}

func TestMCPGDBCriticalCapacityAndLegacy(t *testing.T) {
	t.Setenv("LMUX_MCP_RSP_FIXTURE", "1")
	_, _, control, _, driver := criticalHost(t)
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()
	c, _, err := hc2.Dial(ctx, control, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	// INFO is on the one target control lane. An invalid read-only STATUS
	// queued behind it is the readiness barrier, not a START retry.
	_, err = c.Request(ctx, hc2.TypeExecStatus, hc2.U64Payload(^uint64(0)))
	var readyErr *hc2.Error
	if !errors.As(err, &readyErr) || readyErr.Code != hc2.ErrNotFound {
		t.Fatal("INFO readiness barrier", err)
	}
	lease, err := c.AcquireOperator(ctx)
	if err != nil {
		t.Fatal(err)
	}
	driver.command(t, 'E', 'e')
	start, _ := hc2.EncodeExecStart("", []string{os.Args[0], "stdio", "fixture"})
	var token [16]byte
	token[0] = 1
	payload, _ := hc2.ClassifiedStartPayload(hc2.ExecDebug, token, start)
	_, err = c.OperatorMutation(ctx, lease.LeaseGeneration, hc2.TypeExecStartClassified, payload)
	var hcErr *hc2.Error
	if !errors.As(err, &hcErr) || hcErr.Code != hc2.ErrResourceLimit {
		t.Fatal("pin exhaustion not rejected", err)
	}
	driver.command(t, 'X', 'x')
	for i := 0; i < 4; i++ {
		token[0] = byte(i + 2)
		payload, _ = hc2.ClassifiedStartPayload(hc2.ExecDebug, token, start)
		if _, err := c.OperatorMutation(ctx, lease.LeaseGeneration, hc2.TypeExecStartClassified, payload); err != nil {
			t.Fatal(err)
		}
	}
	token[0] = 99
	payload, _ = hc2.ClassifiedStartPayload(hc2.ExecDebug, token, start)
	_, err = c.OperatorMutation(ctx, lease.LeaseGeneration, hc2.TypeExecStartClassified, payload)
	if !errors.As(err, &hcErr) || hcErr.Code != hc2.ErrResourceLimit {
		t.Fatal("EXEC capacity exceeded", err)
	}
	_, pins, _ := driver.snapshot(t)
	if pins != 4 {
		t.Fatal("critical capacity/pins", pins)
	}
}

func TestMCPGDBCriticalPinBeforeDispatch(t *testing.T) {
	a, b, proxy, driver, _, _ := realDebugPair(t)
	driver.command(t, 'G', 'g')
	completed := make(chan *mcp.CallToolResult, 1)
	errors := make(chan error, 1)
	go func() {
		ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
		defer cancel()
		r, err := a.session.CallTool(ctx, &mcp.CallToolParams{Name: "debug_start", Arguments: map[string]any{"mode": "launch", "symbols": "/bin/true", "program": "/bin/fixture"}})
		if err != nil {
			errors <- err
			return
		}
		completed <- r
	}()
	deadline := time.Now().Add(5 * time.Second)
	for {
		bytes, pins, _ := driver.snapshot(t)
		if pins == 1 {
			if bytes != 0 {
				t.Fatal("START gate leaked data")
			}
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("no atomic pin before dispatch")
		}
	}
	callTool(t, b.session, "lmux_status", map[string]any{})
	expectToolError(t, b.session, "command_start", map[string]any{"argv": []string{"/bin/true"}}, "WAITING/BUSY")
	driver.command(t, 'F', 'f') // proves undispatched START can discard only its temporary pin
	select {
	case err := <-errors:
		t.Fatal(err)
	case r := <-completed:
		if !r.IsError {
			t.Fatal("fenced predispatch START succeeded")
		}
	case <-time.After(5 * time.Second):
		t.Fatal("predispatch START did not finish")
	}
	for {
		_, pins, _ := driver.snapshot(t)
		if pins == 0 {
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("undispatched temporary pin leaked")
		}
	}
	if proxy.countDebugStarts() != 1 {
		t.Fatal("START replay")
	}
}

func TestHC2LegacyEXECRemainsConservative(t *testing.T) {
	_, _, control, _, driver := criticalHost(t)
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	c, _, err := hc2.Dial(ctx, control, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	// Read-only queue barrier behind startup INFO, not START retries.
	_, _ = c.Request(ctx, hc2.TypeExecStatus, hc2.U64Payload(^uint64(0)))
	p, _ := hc2.EncodeExecStart("", []string{"/bin/cat"})
	fr, err := c.Request(ctx, hc2.TypeExecStart, p)
	if err != nil {
		t.Fatal(err)
	}
	state, ok := hc2.DecodeExecState(fr.Payload)
	if !ok {
		t.Fatal("legacy START reply")
	}
	st, err := c.OperatorStatus(ctx)
	if err != nil {
		t.Fatal(err)
	}
	if st.Blockers&hc2.BlockUnclassifiedExec == 0 {
		t.Fatal("legacy EXEC silently classified", st)
	}
	if _, err := c.ReleaseOperator(ctx, st.LeaseGeneration); err == nil {
		t.Fatal("legacy live EXEC allowed unsafe release")
	}
	_, pins, _ := driver.snapshot(t)
	if pins != 0 {
		t.Fatal("legacy unknown EXEC became explicit debug")
	}
	if _, err := c.Request(ctx, hc2.TypeExecStdinClose, hc2.U64Payload(state.Ref)); err != nil {
		t.Fatal(err)
	}
}

func TestMCPGDBCriticalAmbiguousTargetSTART(t *testing.T) {
	a, b, proxy, driver, _, worker := realDebugPair(t)
	driver.command(t, 'R', 'r') // withhold the target control START response
	completed := make(chan *mcp.CallToolResult, 1)
	failed := make(chan error, 1)
	go func() {
		ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
		defer cancel()
		r, err := a.session.CallTool(ctx, &mcp.CallToolParams{Name: "debug_start", Arguments: map[string]any{"mode": "launch", "symbols": "/bin/true", "program": "/bin/fixture"}})
		if err != nil {
			failed <- err
			return
		}
		completed <- r
	}()
	deadline := time.Now().Add(5 * time.Second)
	for {
		if _, err := os.Stat(driver.pidMarker); err == nil {
			break
		}
		callTool(t, b.session, "lmux_status", map[string]any{})
		if time.Now().After(deadline) {
			t.Fatal("target did not accept critical START")
		}
	}
	if _, pins, _ := driver.snapshot(t); pins != 1 {
		t.Fatal("accepted target START had no pin")
	}
	// Target acceptance is proven, but daemon has not read its exec_id reply.
	if err := syscall.Kill(worker, syscall.SIGKILL); err != nil {
		t.Fatal(err)
	}
	select {
	case err := <-failed:
		t.Fatal(err)
	case r := <-completed:
		if !r.IsError {
			t.Fatal("ambiguous target reset reported START success")
		}
	case <-time.After(5 * time.Second):
		t.Fatal("ambiguous START did not report outcome")
	}
	driver.command(t, 'U', 'u')
	list := callTool(t, a.session, "debug_list", map[string]any{})
	items := list["sessions"].([]any)
	if len(items) != 1 {
		t.Fatal("ambiguous debug history absent", list)
	}
	token := items[0].(map[string]any)["debug_token"].(string)
	st := callTool(t, a.session, "debug_status", map[string]any{"debug_token": token})
	if st["state"] != "QUARANTINED" {
		t.Fatal("ambiguous critical record not quarantined", st)
	}
	for i := 0; i < 8; i++ {
		callTool(t, b.session, "lmux_status", map[string]any{})
	}
	if _, pins, q := driver.snapshot(t); pins != 1 || q != 1 {
		t.Fatal("replacement worker cleared ambiguous critical state", pins, q)
	}
	if proxy.countDebugStarts() != 1 {
		t.Fatal("ambiguous target START replayed")
	}
	// M3.4b preserves uncertainty without pinning the active allocator forever.
	root, legacy := repoRoot(t), driver.legacy
	snapshot := adminCLI(t, root, legacy, 0, "recovery", "list")
	identity := regexp.MustCompile(`resource=([0-9]+:[0-9]+)`).FindStringSubmatch(snapshot)
	if len(identity) != 2 {
		t.Fatal(snapshot)
	}
	hasAdmin(t, adminCLI(t, root, legacy, 0, "recovery", "show", identity[1]),
		"exec_id=0", "control_ambiguous=1")
	adminCLI(t, root, legacy, 0, "unlock", "--force")
	driver.command(t, 'T', 't')
	hasAdmin(t, adminCLI(t, root, legacy, 0, "recovery", "acknowledge", identity[1], "--force"),
		"remote_outcome=UNKNOWN", "exec_id=0", "control_ambiguous=1")
	if proxy.countDebugStarts() != 1 {
		t.Fatal("administrative retirement replayed ambiguous START")
	}
}

func TestMCPGDBCriticalReconnectAndSIGKILL(t *testing.T) {
	a, b, proxy, driver, _, _ := realDebugPair(t)
	st := startRealDebug(t, a)
	token := st["debug_token"].(string)
	waitRSPIdle(t, a, driver, token)
	proxy.mu.Lock()
	proxy.drop = true
	proxy.mu.Unlock()
	if r := callToolRaw(t, a.session, 5*time.Second, "lmux_status", map[string]any{}); !r.IsError {
		t.Fatal("missing disconnect barrier")
	}
	st = callTool(t, a.session, "debug_status", map[string]any{"debug_token": token})
	if st["state"] == "QUARANTINED" {
		t.Fatal("idle authenticated same-lease resume quarantined", st)
	}
	callTool(t, a.session, "debug_continue", map[string]any{"debug_token": token})
	callTool(t, a.session, "debug_interrupt", map[string]any{"debug_token": token})
	waitForMCPDebugStopped(t, a.session, token, "signal-received", 5*time.Second)
	if proxy.countDebugStarts() != 1 || proxy.count(hc2.TypeSessionResume) != 1 {
		t.Fatal("debug reconnect replayed START")
	}
	if proxy.count(hc2.TypeOperatorAcquire) != 1 {
		t.Fatal("existing debug tool implicitly reacquired authority")
	}
	a.stop(t, syscall.SIGKILL)
	callTool(t, b.session, "lmux_status", map[string]any{})
	_, pins, _ := driver.snapshot(t)
	if pins != 1 {
		t.Fatal("SIGKILL treated as remote cleanup")
	}
	r := callToolRaw(t, b.session, 5*time.Second, "command_start", map[string]any{"argv": []string{"/bin/true"}})
	if !r.IsError {
		t.Fatal("SIGKILL silently granted peer target control")
	}
}

func waitRSPIdle(t *testing.T, a *mcpProcess, driver *operatorDriver, token string) {
	t.Helper()
	callTool(t, a.session, "debug_memory_read", map[string]any{"debug_token": token, "address": "0x100000", "length": 1})
	deadline := time.Now().Add(5 * time.Second)
	for {
		st := callTool(t, a.session, "debug_status", map[string]any{"debug_token": token})
		_, err := os.Stat(driver.idleMarker)
		if err == nil && st["rsp_gdb_rx_bytes"] == st["rsp_target_tx_bytes"] && st["rsp_pending_to_target_bytes"] == float64(0) {
			return
		}
		if time.Now().After(deadline) {
			t.Fatalf("RSP idle ACK barrier missing: %v %v", st, err)
		}
	}
}

func TestMCPGDBCriticalStopUnderYield(t *testing.T) {
	a, b, proxy, driver, _, _ := realDebugPair(t)
	st := startRealDebug(t, a)
	token := st["debug_token"].(string)
	expectToolError(t, b.session, "command_start", map[string]any{"argv": []string{"/bin/true"}}, "WAITING/BUSY")
	callTool(t, a.session, "debug_stop", map[string]any{"debug_token": token})
	if _, pins, _ := driver.snapshot(t); pins != 0 {
		t.Fatal("explicit stop did not resolve pin")
	}
	if proxy.count(hc2.TypeExecSignal) == 0 || proxy.count(hc2.TypeExecStdinClose) != 0 {
		t.Fatal("stop cleanup contract", proxy.count(hc2.TypeExecSignal))
	}
	next := callTool(t, b.session, "command_start", map[string]any{"argv": []string{"/bin/true"}})
	waitCommandDone(t, b.session, next["command_token"].(string))
}

func TestMCPGDBCriticalMIDeathAndAuthoritativeResolution(t *testing.T) {
	a, b, proxy, driver, _, _ := realDebugPair(t)
	st := startRealDebug(t, a)
	token := st["debug_token"].(string)
	raw, err := os.ReadFile(driver.pidMarker)
	if err != nil {
		t.Fatal(err)
	}
	pid, err := strconv.Atoi(string(raw))
	if err != nil {
		t.Fatal(err)
	}
	remote, err := unix.PidfdOpen(pid, 0)
	if err != nil {
		t.Fatal(err)
	}
	defer unix.Close(remote)
	if err := syscall.Kill(int(st["gdb_pid"].(float64)), syscall.SIGKILL); err != nil {
		t.Fatal(err)
	}
	deadline := time.Now().Add(5 * time.Second)
	for {
		st = callTool(t, a.session, "debug_status", map[string]any{"debug_token": token})
		if st["state"] == "QUARANTINED" {
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("MI death did not quarantine", st)
		}
	}
	if _, pins, _ := driver.snapshot(t); pins != 1 {
		t.Fatal("MI death released remote pin")
	}
	for _, typ := range []uint16{hc2.TypeExecSignal, hc2.TypeExecRelease, hc2.TypeExecStdinClose} {
		if proxy.count(typ) != 0 {
			t.Fatal("MI death triggered automatic remote cleanup", typ)
		}
	}
	// Isolated harness intervention, not an HC2 unpin/admin API. Host still
	// must observe authoritative terminal EXEC over its unchanged target wire.
	if err := unix.PidfdSendSignal(remote, syscall.SIGTERM, nil, 0); err != nil {
		t.Fatal(err)
	}
	if n, err := unix.Poll([]unix.PollFd{{Fd: int32(remote), Events: unix.POLLIN}}, 3000); err != nil || n != 1 {
		t.Fatal("fixture did not exit", err)
	}
	for {
		st = callTool(t, a.session, "debug_status", map[string]any{"debug_token": token})
		if st["remote_resolved"] == true {
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("authoritative terminal did not resolve resource", st)
		}
	}
	if _, pins, _ := driver.snapshot(t); pins != 0 {
		t.Fatal("terminal quarantine pin leaked")
	}
	waitOperatorFree(t, driverControl(t, b))
	next := callTool(t, b.session, "command_start", map[string]any{"argv": []string{"/bin/true"}})
	waitCommandDone(t, b.session, next["command_token"].(string))
}

func TestMCPOrdinaryEXECAndFILECoexist(t *testing.T) {
	root, dir, control, worker := multiHost(t)
	a := launchMCP(t, root, control, filepath.Join(dir, "runtime"))
	b := launchMCP(t, root, control, filepath.Join(dir, "runtime"))
	start := callTool(t, a.session, "command_start", map[string]any{"argv": []string{"/bin/cat"}})
	token := start["command_token"].(string)
	waitOperatorFree(t, control)
	initial := callTool(t, a.session, "command_status", map[string]any{"command_token": token})
	if initial["state"] != "RUNNING" {
		t.Fatal("stdin fixture not running", initial)
	}
	source, target := filepath.Join(dir, "source"), filepath.Join(dir, "target")
	data := bytes.Repeat([]byte("ordinary/file coexist\n"), 16384)
	if err := os.WriteFile(source, data, 0600); err != nil {
		t.Fatal(err)
	}
	if err := syscall.Kill(worker, syscall.SIGSTOP); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = syscall.Kill(worker, syscall.SIGCONT) })
	file := callTool(t, b.session, "file_put_start", map[string]any{"local_source": source, "target_destination": target, "request_token": "coexist"})
	waitOperatorFree(t, control) // FILE delegates lifetime to the daemon, not lease.
	st := callTool(t, a.session, "command_read", map[string]any{"command_token": token})
	if st["status"].(map[string]any)["state"] != "RUNNING" {
		t.Fatal("ordinary EXEC lost while FILE admitted", st)
	}
	unknown := callTool(t, a.session, "file_operation_status", map[string]any{"request_token": "coexist"})
	if unknown["state"] != "UNKNOWN" {
		t.Fatal("FILE token became foreign authority")
	}
	if err := syscall.Kill(worker, syscall.SIGCONT); err != nil {
		t.Fatal(err)
	}
	done := callTool(t, b.session, "file_operation_wait", map[string]any{"operation_id": file["operation_id"], "timeout_ms": 5000})
	if done["state"] != "DONE" {
		t.Fatal("FILE coexistence failed", done)
	}
	got, err := os.ReadFile(target)
	if err != nil || !bytes.Equal(got, data) {
		t.Fatal("FILE bytes mismatch", err)
	}
	callTool(t, a.session, "command_write_stdin", map[string]any{"command_token": token, "text": "still-owned\n"})
	waitOperatorFree(t, control)
	callTool(t, a.session, "command_close_stdin", map[string]any{"command_token": token})
	waitCommandDone(t, a.session, token)
	read := callTool(t, a.session, "command_read", map[string]any{"command_token": token})
	if !strings.Contains(mustJSON(read), "still-owned") {
		t.Fatal("ordinary stdout lost", read)
	}
}
