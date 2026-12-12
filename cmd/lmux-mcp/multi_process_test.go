package main

import (
	"bytes"
	"context"
	"encoding/binary"
	"fmt"
	"io"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"sync"
	"syscall"
	"testing"
	"time"

	"lmux/internal/hc2"

	"github.com/modelcontextprotocol/go-sdk/mcp"
	"golang.org/x/sys/unix"
)

type mcpProcess struct {
	cmd     *exec.Cmd
	session *mcp.ClientSession
	stdin   io.WriteCloser
	exited  chan error
	dir     string
}

func launchMCP(t *testing.T, root, control, base string, extra ...string) *mcpProcess {
	t.Helper()
	before, _ := os.ReadDir(filepath.Join(base, "instances"))
	known := map[string]bool{}
	for _, e := range before {
		known[e.Name()] = true
	}
	args := append([]string{"--control", control, "--runtime-dir", base}, extra...)
	binary := os.Getenv("LMUX_MCP_IT_BINARY")
	if binary == "" {
		binary = filepath.Join(root, "build/host/lmux-mcp")
	}
	cmd := exec.Command(binary, args...)
	cmd.Stderr = os.Stderr
	stdin, err := cmd.StdinPipe()
	if err != nil {
		t.Fatal(err)
	}
	stdout, err := cmd.StdoutPipe()
	if err != nil {
		t.Fatal(err)
	}
	if err = cmd.Start(); err != nil {
		t.Fatal(err)
	}
	p := &mcpProcess{cmd: cmd, stdin: stdin, exited: make(chan error, 1)}
	go func() { p.exited <- cmd.Wait() }()
	t.Cleanup(func() {
		_ = cmd.Process.Kill()
		_ = stdin.Close()
		if p.session != nil {
			_ = p.session.Close()
		}
	})
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	client := mcp.NewClient(&mcp.Implementation{Name: "multi-process-test", Version: "1"}, nil)
	p.session, err = client.Connect(ctx, &mcp.IOTransport{Reader: stdout, Writer: stdin}, nil)
	if err != nil {
		t.Fatal(err)
	}
	entries, err := os.ReadDir(filepath.Join(base, "instances"))
	if err != nil {
		t.Fatal(err)
	}
	for _, e := range entries {
		if !known[e.Name()] {
			if p.dir != "" {
				t.Fatal("multiple unexpected instances")
			}
			p.dir = filepath.Join(base, "instances", e.Name())
		}
	}
	if p.dir == "" {
		t.Fatal("no private instance")
	}
	info, err := os.Stat(p.dir)
	if err != nil || info.Mode().Perm() != 0700 {
		t.Fatalf("private permissions: %v %v", info, err)
	}
	return p
}

func (p *mcpProcess) stop(t *testing.T, sig syscall.Signal) {
	t.Helper()
	if sig == 0 {
		_ = p.stdin.Close()
	} else {
		_ = p.cmd.Process.Signal(sig)
	}
	select {
	case err := <-p.exited:
		if sig == 0 && err != nil {
			t.Fatal(err)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("MCP did not exit after EOF/signal")
	}
	_ = p.session.Close()
}

// The proxy only injects transport loss, never implements daemon semantics.
// Drop a STATUS at a precise request boundary; the resulting MCP error proves
// its HC2 read loop saw EOF before the next request attempts SESSION_RESUME.
type hcProxy struct {
	ln             net.Listener
	target         string
	mu             sync.Mutex
	drop           bool
	counts         map[uint16]int
	identities     [][16]byte
	generations    map[uint16][]uint64
	debugStarts    int
	dropStartReply bool
	conns          []net.Conn
}

func newHCProxy(t *testing.T, path, target string) *hcProxy {
	t.Helper()
	ln, err := net.Listen("unix", path)
	if err != nil {
		t.Fatal(err)
	}
	p := &hcProxy{ln: ln, target: target, counts: map[uint16]int{}, generations: map[uint16][]uint64{}}
	t.Cleanup(func() {
		_ = ln.Close()
		p.mu.Lock()
		defer p.mu.Unlock()
		for _, c := range p.conns {
			_ = c.Close()
		}
	})
	go func() {
		for {
			client, err := ln.Accept()
			if err != nil {
				return
			}
			server, err := net.Dial("unix", target)
			if err != nil {
				_ = client.Close()
				continue
			}
			p.mu.Lock()
			p.conns = append(p.conns, client, server)
			p.mu.Unlock()
			go p.relay(client, server, true)
			go p.relay(server, client, false)
		}
	}()
	return p
}

func (p *hcProxy) relay(src, dst net.Conn, request bool) {
	defer src.Close()
	defer dst.Close()
	for {
		var hdr [hc2.HeaderLen]byte
		if _, err := io.ReadFull(src, hdr[:]); err != nil {
			return
		}
		n := binary.LittleEndian.Uint32(hdr[20:])
		if n > hc2.MaxPayload {
			return
		}
		body := make([]byte, n)
		if _, err := io.ReadFull(src, body); err != nil {
			return
		}
		typ := binary.LittleEndian.Uint16(hdr[6:])
		p.mu.Lock()
		drop := request && p.drop && typ == hc2.TypeStatusRequest
		if !request && p.dropStartReply && typ == hc2.TypeExecStarted {
			drop = true
			p.dropStartReply = false
		}
		if request {
			p.counts[typ]++
			if typ == hc2.TypeOperatorMutation && len(body) >= 16 {
				inner := binary.LittleEndian.Uint16(body[8:])
				p.counts[inner]++
				p.generations[inner] = append(p.generations[inner], binary.LittleEndian.Uint64(body))
				if inner == hc2.TypeExecStartClassified && len(body) >= 40 && body[18] == hc2.ExecDebug {
					p.debugStarts++
				}
			}
		} else if typ == hc2.TypeSessionReady && len(body) == 56 {
			var id [16]byte
			copy(id[:], body[8:24])
			p.identities = append(p.identities, id)
		}
		if drop {
			p.drop = false
		}
		p.mu.Unlock()
		if drop {
			return
		}
		if _, err := dst.Write(append(hdr[:], body...)); err != nil {
			return
		}
	}
}

func (p *hcProxy) count(typ uint16) int {
	p.mu.Lock()
	defer p.mu.Unlock()
	return p.counts[typ]
}
func (p *hcProxy) countDebugStarts() int { p.mu.Lock(); defer p.mu.Unlock(); return p.debugStarts }

func multiHost(t *testing.T) (root, dir, control string, worker int) {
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
	host := startCmd(t, root, "build/host/lmuxd", "--role", "host", "--carrier-connect", carrier,
		"--control", legacy, "--structured-control", control,
		"--file", "files:"+filepath.Join(dir, "files"))
	t.Cleanup(func() { stopCmd(host) })
	waitLegacyReady(t, legacy)
	return
}

func waitCommandDone(t *testing.T, s *mcp.ClientSession, token string) {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	for {
		result := callTool(t, s, "command_status", map[string]any{"command_token": token})
		if result["state"] == "DONE" {
			return
		}
		if ctx.Err() != nil {
			t.Fatalf("command did not finish: %v", result)
		}
		// Observation, not a mutation retry. Each status round trip is a barrier.
	}
}

func expectToolError(t *testing.T, s *mcp.ClientSession, name string, args any, text string) {
	t.Helper()
	r := callToolRaw(t, s, 5*time.Second, name, args)
	if !r.IsError || !strings.Contains(toolText(r), text) {
		t.Fatalf("%s: expected %q, got %s", name, text, toolText(r))
	}
}

func TestMCPMultiProcessIsolation(t *testing.T) {
	root, dir, control, worker := multiHost(t)
	base := filepath.Join(dir, "runtime")
	proxyA := newHCProxy(t, filepath.Join(dir, "a"), control)
	proxyB := newHCProxy(t, filepath.Join(dir, "b"), control)
	a := launchMCP(t, root, proxyA.ln.Addr().String(), base)
	b := launchMCP(t, root, proxyB.ln.Addr().String(), base)
	if a.dir == b.dir {
		t.Fatal("shared instance")
	}
	for _, p := range []*mcpProcess{a, b} {
		callTool(t, p.session, "lmux_status", map[string]any{})
		callTool(t, p.session, "command_list", map[string]any{})
	}
	if proxyA.count(hc2.TypeOperatorAcquire) != 0 || proxyB.count(hc2.TypeOperatorAcquire) != 0 {
		t.Fatal("startup/read-only acquired operator")
	}
	proxyA.mu.Lock()
	idA := proxyA.identities[0]
	proxyA.mu.Unlock()
	proxyB.mu.Lock()
	idB := proxyB.identities[0]
	proxyB.mu.Unlock()
	if idA == idB {
		t.Fatal("shared logical HC2 identity")
	}

	start := callTool(t, a.session, "command_start", map[string]any{"argv": []string{"/bin/cat"}})
	token := start["command_token"].(string)
	// M3.3 ordinary EXEC remains live without a critical pin.
	waitOperatorFree(t, control)
	// Truly concurrent stdio calls while A owns its ordinary EXEC.
	done := make(chan error, 1)
	go func() {
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		_, err := b.session.CallTool(ctx, &mcp.CallToolParams{Name: "lmux_status", Arguments: map[string]any{}})
		done <- err
	}()
	callTool(t, a.session, "command_write_stdin", map[string]any{"command_token": token, "text": "private-A\n"})
	if err := <-done; err != nil {
		t.Fatal(err)
	}
	waitOperatorFree(t, control)
	expectToolError(t, b.session, "command_status", map[string]any{"command_token": token}, "NOT_FOUND")
	startB := callTool(t, b.session, "command_start", map[string]any{"argv": []string{"/bin/true"}})
	tokenB := startB["command_token"].(string)
	waitCommandDone(t, b.session, tokenB)
	callTool(t, b.session, "command_release", map[string]any{"command_token": tokenB})
	waitOperatorFree(t, control)
	liveA := callTool(t, a.session, "command_status", map[string]any{"command_token": token})
	if liveA["state"] != "RUNNING" {
		t.Fatal("ordinary EXEC stopped during handoff", liveA)
	}
	callTool(t, a.session, "command_close_stdin", map[string]any{"command_token": token})
	waitCommandDone(t, a.session, token)
	waitOperatorFree(t, control)
	listA := callTool(t, a.session, "command_list", map[string]any{"include_terminal": true})
	listB := callTool(t, b.session, "command_list", map[string]any{"include_terminal": true})
	if !strings.Contains(mustJSON(listA), token) || strings.Contains(mustJSON(listB), token) {
		t.Fatal("command scope mixed")
	}
	journalA, _ := os.ReadFile(filepath.Join(a.dir, "current", "session.log"))
	journalB, _ := os.ReadFile(filepath.Join(b.dir, "current", "session.log"))
	if !bytes.Contains(journalA, []byte(token)) || bytes.Contains(journalB, []byte(token)) ||
		!bytes.Contains(journalB, []byte(tokenB)) || bytes.Contains(journalA, []byte(tokenB)) {
		t.Fatal("journals mixed")
	}

	src, target := filepath.Join(dir, "source"), filepath.Join(dir, "destination")
	data := bytes.Repeat([]byte("private-file-A\n"), 16384)
	if err := os.WriteFile(src, data, 0600); err != nil {
		t.Fatal(err)
	}
	if err := syscall.Kill(worker, syscall.SIGSTOP); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = syscall.Kill(worker, syscall.SIGCONT) })
	file := callTool(t, a.session, "file_put_start", map[string]any{"local_source": src, "target_destination": target, "request_token": "same-token"})
	op := file["operation_id"].(string)
	expectToolError(t, b.session, "file_operation_status", map[string]any{"operation_id": op}, "not found")
	unknown := callTool(t, b.session, "file_operation_status", map[string]any{"request_token": "same-token"})
	if unknown["state"] != "UNKNOWN" {
		t.Fatal("foreign FILE token adopted")
	}
	proxyA.mu.Lock()
	proxyA.drop = true
	proxyA.mu.Unlock()
	r := callToolRaw(t, a.session, 5*time.Second, "lmux_status", map[string]any{})
	if !r.IsError {
		t.Fatal("disconnect boundary did not fail pending read")
	}
	resumed := callTool(t, a.session, "file_operation_status", map[string]any{"request_token": "same-token"})
	if resumed["operation_id"] != op || proxyA.count(hc2.TypeSessionResume) != 1 ||
		proxyA.count(hc2.TypeFilePutStartIdempotent) != 1 {
		t.Fatal("FILE resume/replay contract broken")
	}
	proxyA.mu.Lock()
	if len(proxyA.identities) != 2 || proxyA.identities[1] != idA {
		t.Fatal("resume changed identity")
	}
	proxyA.mu.Unlock()
	a.stop(t, 0)
	callTool(t, b.session, "lmux_status", map[string]any{})
	if _, err := os.Stat(filepath.Join(b.dir, "current", "session.log")); err != nil {
		t.Fatal(err)
	}
	aprime := launchMCP(t, root, control, base)
	if aprime.dir == a.dir {
		t.Fatal("restart reused instance")
	}
	expectToolError(t, aprime.session, "file_operation_status", map[string]any{"operation_id": op}, "not found")
	unknown = callTool(t, aprime.session, "file_operation_status", map[string]any{"request_token": "same-token"})
	if unknown["state"] != "UNKNOWN" {
		t.Fatal("restart adopted credential")
	}
	if err := syscall.Kill(worker, syscall.SIGCONT); err != nil {
		t.Fatal(err)
	}
	deadline := time.Now().Add(10 * time.Second)
	for {
		got, err := os.ReadFile(target)
		if err == nil && bytes.Equal(got, data) {
			break
		}
		if time.Now().After(deadline) {
			t.Fatalf("FILE did not survive EOF: %v", err)
		}
		callTool(t, b.session, "lmux_status", map[string]any{})
	}
	// SIGTERM is bounded local cleanup too.
	aprime.stop(t, syscall.SIGTERM)
	callTool(t, b.session, "lmux_status", map[string]any{})
	crash := launchMCP(t, root, control, base)
	live := callTool(t, crash.session, "command_start", map[string]any{"argv": []string{"/bin/cat"}})
	crashToken := live["command_token"].(string)
	crash.stop(t, syscall.SIGKILL)
	callTool(t, b.session, "lmux_status", map[string]any{})
	bJournal, err := os.ReadFile(filepath.Join(b.dir, "current", "session.log"))
	if err != nil || !bytes.Equal(bJournal, journalB) {
		t.Fatal("peer lifecycle damaged B journal")
	}
	restart := launchMCP(t, root, control, base)
	if restart.dir == crash.dir {
		t.Fatal("SIGKILL restart adopted instance")
	}
	expectToolError(t, restart.session, "command_status", map[string]any{"command_token": crashToken}, "NOT_FOUND")
	callTool(t, restart.session, "command_start", map[string]any{"argv": []string{"/bin/true"}})
	if _, err := os.Stat(filepath.Join(crash.dir, "current", "session.log")); err != nil {
		t.Fatal("crash diagnostic history lost")
	}
	t.Log("real MCP: standby, FIFO handoff, EXEC blockers, FILE ownership/resume, EOF/SIGTERM/SIGKILL/restart and journal isolation passed")
}

func TestMCPMultiProcessCapacity(t *testing.T) {
	root, dir, control, _ := multiHost(t)
	base := filepath.Join(dir, "runtime")
	var peers []*mcpProcess
	for i := 0; i < 8; i++ {
		p := launchMCP(t, root, control, base)
		callTool(t, p.session, "lmux_status", map[string]any{})
		peers = append(peers, p)
	}
	ninth := launchMCP(t, root, control, base)
	r := callToolRaw(t, ninth.session, 5*time.Second, "lmux_status", map[string]any{})
	if !r.IsError {
		t.Fatal("ninth HC2 connection accepted")
	}
	// Transport rejection is not MCP process death.
	callTool(t, ninth.session, "command_list", map[string]any{})
	for _, p := range peers {
		callTool(t, p.session, "lmux_status", map[string]any{})
	}
	peers[0].stop(t, 0)
	callTool(t, ninth.session, "lmux_status", map[string]any{})
	t.Log(fmt.Sprintf("eight real HC2/MCP peers; ninth denied then connected after EOF"))
}

func TestMCPMultiProcessGDBLocalLifetime(t *testing.T) {
	// Two isolated targets avoid pretending local endpoint isolation grants
	// parallel target-GDB authority. Both MCP processes share one runtime base.
	root, dir, controlA, _ := multiHost(t)
	_, _, controlB, _ := multiHost(t)
	t.Setenv("LMUX_MCP_FAKE_GDB", "1")
	server := filepath.Join(dir, "fake-gdbserver")
	if err := os.WriteFile(server, []byte("#!/bin/sh\nexec /bin/cat\n"), 0700); err != nil {
		t.Fatal(err)
	}
	symbols := filepath.Join(dir, "symbols")
	if err := os.WriteFile(symbols, []byte("fixture"), 0600); err != nil {
		t.Fatal(err)
	}
	base := filepath.Join(dir, "runtime")
	proxyA := newHCProxy(t, filepath.Join(dir, "proxy-a"), controlA)
	proxyB := newHCProxy(t, filepath.Join(dir, "proxy-b"), controlB)
	args := []string{"--gdb", os.Args[0], "--target-gdbserver", server}
	a := launchMCP(t, root, proxyA.ln.Addr().String(), base, args...)
	b := launchMCP(t, root, proxyB.ln.Addr().String(), base, args...)
	request := map[string]any{"mode": "launch", "symbols": symbols, "program": "/bin/fixture"}
	startA := callTool(t, a.session, "debug_start", request)
	startB := callTool(t, b.session, "debug_start", request)
	socketsA, _ := filepath.Glob(filepath.Join(a.dir, "debug", "*.sock"))
	socketsB, _ := filepath.Glob(filepath.Join(b.dir, "debug", "*.sock"))
	if len(socketsA) != 1 || len(socketsB) != 1 || socketsA[0] == socketsB[0] {
		t.Fatalf("socket collision: %v %v", socketsA, socketsB)
	}
	for _, path := range []string{socketsA[0], socketsB[0]} {
		st, err := os.Stat(path)
		if err != nil || st.Mode()&os.ModeSocket == 0 || st.Mode().Perm() != 0600 {
			t.Fatalf("socket privacy: %v %v", st, err)
		}
	}
	gdbA := int(startA["gdb_pid"].(float64))
	gdbB := int(startB["gdb_pid"].(float64))
	fdA, err := unix.PidfdOpen(gdbA, 0)
	if err != nil {
		t.Fatal(err)
	}
	defer unix.Close(fdA)
	fdB, err := unix.PidfdOpen(gdbB, 0)
	if err != nil {
		t.Fatal(err)
	}
	defer unix.Close(fdB)
	a.stop(t, 0)
	if _, err := os.Lstat(socketsA[0]); !os.IsNotExist(err) {
		t.Fatalf("normal exit retained private listener: %v", err)
	}
	if _, err := os.Stat(socketsB[0]); err != nil {
		t.Fatal("A removed B endpoint")
	}
	callTool(t, b.session, "debug_status", map[string]any{"debug_token": startB["debug_token"]})
	for _, typ := range []uint16{hc2.TypeExecSignal, hc2.TypeExecRelease, hc2.TypeExecStdinClose} {
		if proxyA.count(typ) != 0 {
			t.Fatalf("shutdown mutated target (%d)", typ)
		}
	}
	if n, err := unix.Poll([]unix.PollFd{{Fd: int32(fdA), Events: unix.POLLIN}}, 3000); err != nil || n != 1 {
		t.Fatalf("local GDB A survived EOF: %v", err)
	}
	b.stop(t, syscall.SIGKILL)
	if n, err := unix.Poll([]unix.PollFd{{Fd: int32(fdB), Events: unix.POLLIN}}, 3000); err != nil || n != 1 {
		t.Fatalf("local GDB B survived parent SIGKILL: %v", err)
	}
	if _, err := os.Lstat(socketsB[0]); err != nil {
		t.Fatal("SIGKILL history/listener path unexpectedly removed")
	}
	t.Log("real MCP/private GDB subprocesses: distinct sockets, EOF local-only cleanup, SIGKILL parent-death containment")
}

func TestMCPMultiProcessReconnectAuthority(t *testing.T) {
	root, dir, control, _ := multiHost(t)
	base := filepath.Join(dir, "runtime")
	proxyA := newHCProxy(t, filepath.Join(dir, "proxy-a"), control)
	a := launchMCP(t, root, proxyA.ln.Addr().String(), base)
	b := launchMCP(t, root, control, base)
	src, target := filepath.Join(dir, "source"), filepath.Join(dir, "destination")
	if err := os.WriteFile(src, []byte("owned-A"), 0600); err != nil {
		t.Fatal(err)
	}
	owned := callTool(t, a.session, "file_put_start", map[string]any{"local_source": src, "target_destination": target, "request_token": "owned"})
	// FILE authority is independent of the lease. B can own an EXEC while A
	// retains its operation, without classifying or killing any live EXEC.
	live := callTool(t, b.session, "command_start", map[string]any{"argv": []string{"/bin/cat"}})
	waitOperatorFree(t, control)
	proxyA.mu.Lock()
	proxyA.drop = true
	proxyA.mu.Unlock()
	if r := callToolRaw(t, a.session, 5*time.Second, "lmux_status", map[string]any{}); !r.IsError {
		t.Fatal("missing disconnect barrier")
	}
	resumed := callTool(t, a.session, "file_operation_status", map[string]any{"request_token": "owned"})
	if resumed["operation_id"] != owned["operation_id"] {
		t.Fatal("owner lost FILE after resume")
	}
	next := callTool(t, a.session, "command_start", map[string]any{"argv": []string{"/bin/true"}})
	waitCommandDone(t, a.session, next["command_token"].(string))
	waitOperatorFree(t, control)
	if proxyA.count(hc2.TypeExecStart) != 0 || proxyA.count(hc2.TypeSessionResume) != 1 {
		t.Fatal("reconnect reused mutation authority")
	}
	token := live["command_token"].(string)
	callTool(t, b.session, "command_close_stdin", map[string]any{"command_token": token})
	waitCommandDone(t, b.session, token)
	waitOperatorFree(t, control)
	proxyA.mu.Lock()
	before := proxyA.generations[hc2.TypeFilePutStartIdempotent][0]
	after := proxyA.generations[hc2.TypeExecStartClassified][0]
	proxyA.mu.Unlock()
	if after <= before {
		t.Fatal("stale generation survived reconnect/handoff")
	}
}

func waitOperatorFree(t *testing.T, control string) {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	c, _, err := hc2.Dial(ctx, control, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	for {
		st, err := c.OperatorStatus(ctx)
		if err != nil {
			t.Fatal(err)
		}
		if st.State == hc2.OperatorFree {
			return
		}
		if ctx.Err() != nil {
			t.Fatal("operator did not reach free safe boundary", st)
		}
	}
}

func TestMCPProcessHostileRuntime(t *testing.T) {
	if os.Getenv("LMUX_MCP_IT") == "" {
		t.Skip("set LMUX_MCP_IT=1")
	}
	root, dir := repoRoot(t), t.TempDir()
	outside := filepath.Join(dir, "outside")
	if err := os.Mkdir(outside, 0700); err != nil {
		t.Fatal(err)
	}
	marker := filepath.Join(outside, "keep")
	if err := os.WriteFile(marker, []byte("foreign"), 0600); err != nil {
		t.Fatal(err)
	}
	hostile := filepath.Join(dir, "hostile")
	if err := os.Symlink(outside, hostile); err != nil {
		t.Fatal(err)
	}
	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer cancel()
	cmd := exec.CommandContext(ctx, filepath.Join(root, "build/host/lmux-mcp"), "--runtime-dir", hostile)
	var stdout, stderr bytes.Buffer
	cmd.Stdout, cmd.Stderr = &stdout, &stderr
	if err := cmd.Run(); err == nil || ctx.Err() != nil {
		t.Fatalf("unsafe startup outcome: %v %v", err, ctx.Err())
	}
	if stdout.Len() != 0 || !strings.Contains(stderr.String(), "unsafe runtime") {
		t.Fatalf("unexpected diagnostics: %q %q", stdout.String(), stderr.String())
	}
	got, err := os.ReadFile(marker)
	if err != nil || string(got) != "foreign" {
		t.Fatal("hostile path damaged foreign state")
	}
}
