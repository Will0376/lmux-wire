package main

import (
	"bytes"
	"context"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"net"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/modelcontextprotocol/go-sdk/mcp"
	"lmux/internal/hc2"
)

// Unlike the older token-list test, check daemon diagnostics and then fill all
// four real worker slots. A retained terminal host record is not a live EXEC.
func TestMCPExecReleaseCapacity(t *testing.T) {
	root, dir, control, _ := multiHost(t)
	proxyA := newHCProxy(t, filepath.Join(dir, "proxy-a"), control)
	proxyB := newHCProxy(t, filepath.Join(dir, "proxy-b"), control)
	a := launchMCP(t, root, proxyA.ln.Addr().String(), filepath.Join(dir, "runtime"))
	b := launchMCP(t, root, proxyB.ln.Addr().String(), filepath.Join(dir, "runtime"))
	legacy := filepath.Join(dir, "legacy")
	wantStdout, err := exec.Command("/bin/uname", "-a").Output()
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 10; i++ {
		p := a
		if i >= 2 && i%2 != 0 {
			p = b
		}
		st := callTool(t, p.session, "command_start", map[string]any{"argv": []string{"/bin/uname", "-a"}})
		token := st["command_token"].(string)
		waitCommandDone(t, p.session, token)
		stdout, stderr := commandBytes(t, p.session, token, st["initial_cursor"].(string))
		if !bytes.Equal(stdout, wantStdout) || len(stderr) != 0 {
			// Keep qualifying release/capacity even if the independent fast-START
			// transcript path fails. The suite still fails; never hide lost output.
			t.Errorf("uname transcript: stdout=%q (%d bytes), stderr=%q; want=%q (%d bytes)", stdout, len(stdout), stderr, wantStdout, len(wantStdout))
		}
		final := callTool(t, p.session, "command_status", map[string]any{"command_token": token})
		if final["exit_code"] != float64(0) {
			t.Fatal(final)
		}
		out := callTool(t, p.session, "command_release", map[string]any{"command_token": token})
		if out["released"] != true {
			t.Fatal(out)
		}
		waitReleaseFree(t, legacy)
	}
	t.Log("post-release snapshot:\n" + adminRequest(t, legacy, "STATUS"))
	if proxyA.count(hc2.TypeExecRelease) != 6 || proxyB.count(hc2.TypeExecRelease) != 4 {
		t.Fatalf("RELEASE requests A=%d B=%d", proxyA.count(hc2.TypeExecRelease), proxyB.count(hc2.TypeExecRelease))
	}
	// No terminal host history or released target object may starve a new live
	// execution. Keep four cats alive simultaneously, not just ten terminal ones.
	tokens := make([]string, 4)
	for i := range tokens {
		tokens[i] = callTool(t, a.session, "command_start", map[string]any{"argv": []string{"/bin/cat"}})["command_token"].(string)
		waitReleaseFree(t, legacy)
	}
	expectToolError(t, b.session, "command_start", map[string]any{"argv": []string{"/bin/cat"}}, "exec capacity")
	if listed := callTool(t, b.session, "command_list", map[string]any{"include_terminal": true}); listed["total_matching"] != float64(0) {
		t.Fatal("rejected START created a command", listed)
	}
	expectToolError(t, b.session, "command_signal", map[string]any{"command_token": tokens[0], "signal": "TERM"}, "NOT_FOUND")
	// Releasing one concrete resource must leave its neighbours alive.
	releaseCommand(t, a.session, tokens[0])
	waitReleaseFree(t, legacy)
	for _, token := range tokens[1:] {
		st := callTool(t, a.session, "command_status", map[string]any{"command_token": token})
		if st["state"] != "RUNNING" {
			t.Fatal("neighbour changed", st)
		}
	}
	replacement := callTool(t, a.session, "command_start", map[string]any{"argv": []string{"/bin/cat"}})["command_token"].(string)
	waitReleaseFree(t, legacy)
	for _, token := range append(tokens[1:], replacement) {
		releaseCommand(t, a.session, token)
		waitReleaseFree(t, legacy)
	}
}

// START success is also independent of voluntary lease retirement.
func TestMCPExecReleaseStartRetiring(t *testing.T) {
	root, dir, control, _, d := criticalHost(t)
	a := launchMCP(t, root, control, filepath.Join(dir, "runtime"))
	// Complete INFO before arming the boundary; no startup timing assumption.
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	observer, _, err := hc2.Dial(ctx, control, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer observer.Close()
	adminWaitExecReady(t, ctx, observer)
	d.command(t, 'T', 't')
	d.command(t, 'Y', 'y')
	st := callTool(t, a.session, "command_start", map[string]any{"argv": []string{"/bin/uname", "-a"}})
	if st["operator_release"] != "deferred" || st["operator_release_reason"] != "RETIRING" || st["command_token"] == "" {
		t.Fatal("successful START confused with lease failure", st)
	}
	d.command(t, 'Z', 'z')
	token := st["command_token"].(string)
	waitCommandDone(t, a.session, token)
	callTool(t, a.session, "command_release", map[string]any{"command_token": token})
	waitReleaseFree(t, d.legacy)
}

type settledReleaseClient struct {
	controlClient
	settle func()
}

func (c *settledReleaseClient) ReleaseOperator(ctx context.Context, generation uint64) (hc2.OperatorState, error) {
	c.settle()
	return c.controlClient.ReleaseOperator(ctx, generation)
}

func TestMCPExecReleaseNormal(t *testing.T) {
	_, _, control, _, d := criticalHost(t)
	a := testApp(t)
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	c, caps, err := hc2.Dial(ctx, control, a)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	adminWaitExecReady(t, ctx, c)
	a.hc = &settledReleaseClient{controlClient: c, settle: func() { d.command(t, 'T', 't') }}
	a.caps = caps
	out, err := a.callTool(ctx, "command_start", []byte(`{"argv":["/bin/uname","-a"]}`))
	if err != nil || out.(map[string]any)["operator_release"] != "released" {
		t.Fatal(out, err)
	}
	token := out.(map[string]any)["command_token"].(string)
	cmd, ok := a.session.Command(token)
	if !ok {
		t.Fatal("START command missing")
	}
	waitRawDone(t, ctx, c, cmd.ExecRef)
	out, err = a.callTool(ctx, "command_release", []byte(fmt.Sprintf(`{"command_token":%q}`, token)))
	if err != nil || out.(map[string]any)["released"] != true || out.(map[string]any)["operator_release"] != "released" {
		t.Fatal(out, err)
	}
	waitReleaseFree(t, d.legacy)
}

type releaseEntry struct {
	ref, owner, id, active, done, terminal, recovery, debug uint64
}

func releaseEntries(t *testing.T, d *operatorDriver) []releaseEntry {
	t.Helper()
	d.command(t, 'D', 'd')
	var p [4 * 64]byte
	if _, err := io.ReadFull(d.conn, p[:]); err != nil {
		t.Fatal(err)
	}
	var entries []releaseEntry
	for i := 0; i < 4; i++ {
		q := p[i*64:]
		if binary.LittleEndian.Uint64(q) == 0 {
			continue
		}
		var values [8]uint64
		for j := range values {
			values[j] = binary.LittleEndian.Uint64(q[j*8:])
		}
		entries = append(entries, releaseEntry{values[0], values[1], values[2], values[3], values[4], values[5], values[6], values[7]})
	}
	return entries
}

// Hold the actual post-RELEASE retiring stream, not a timed approximation.
// The target ACK must precede released:true, even while lease release is BUSY.
func TestMCPExecReleaseRetiring(t *testing.T) {
	root, dir, control, _, d := criticalHost(t)
	proxy := newHCProxy(t, filepath.Join(dir, "proxy"), control)
	a := launchMCP(t, root, proxy.ln.Addr().String(), filepath.Join(dir, "runtime"))
	st := callTool(t, a.session, "command_start", map[string]any{"argv": []string{"/bin/uname", "-a"}})
	token := st["command_token"].(string)
	waitCommandDone(t, a.session, token)
	waitReleaseFree(t, d.legacy)
	before := releaseEntries(t, d)
	if len(before) != 1 || before[0].active != 1 || before[0].done != 1 {
		t.Fatal("terminal but not yet released", before)
	}
	d.command(t, 'Y', 'y')
	out := callTool(t, a.session, "command_release", map[string]any{"command_token": token})
	if out["released"] != true || out["operator_release"] != "deferred" || out["operator_release_reason"] != "RETIRING" {
		t.Fatal("missing deterministic RETIRING BUSY", out)
	}
	observed := callTool(t, a.session, "lmux_status", map[string]any{})["operator_lease"].(map[string]any)
	if observed["last_release"] != "deferred" || observed["safe_retry_scheduled"] != true ||
		!strings.Contains(fmt.Sprint(observed["raw_diagnostic"]), "blockers=0x4") {
		t.Fatal("pending/raw lease state hidden", observed)
	}
	after := releaseEntries(t, d)
	if len(after) != 1 || after[0].ref != before[0].ref || after[0].active != 0 ||
		after[0].terminal != 1 || after[0].recovery != 0 {
		t.Fatal("RELEASE did not make terminal history reusable", after)
	}
	d.command(t, 'Z', 'z')
	waitReleaseFree(t, d.legacy) // existing bounded MCP lease maintenance, not force
	observed = callTool(t, a.session, "lmux_status", map[string]any{})["operator_lease"].(map[string]any)
	if observed["state"] != "FREE" || observed["last_release"] != "released" || observed["safe_retry_scheduled"] != false {
		t.Fatal("release never confirmed", observed)
	}
	if proxy.count(hc2.TypeExecRelease) != 1 {
		t.Fatal("EXEC_RELEASE was replayed", proxy.count(hc2.TypeExecRelease))
	}
	// Bypass cached HC2 terminal history only for this read-only target probe.
	// A real target STATUS must report absence, proving RELEASE reset its object.
	conn, err := net.DialTimeout("unix", d.legacy, time.Second)
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	conn.SetDeadline(time.Now().Add(5 * time.Second))
	fmt.Fprintf(conn, "EXEC STATUS %d\n", after[0].id)
	reply, err := io.ReadAll(conn)
	if err != nil || !strings.Contains(string(reply), "ERR EXEC remote status=2 ") {
		t.Fatalf("released target object still exists: %q %v", reply, err)
	}
	t.Logf("target STATUS after RELEASE: %s", reply)
}

func TestMCPExecReleaseDisconnect(t *testing.T) {
	for _, terminalBeforeDisconnect := range []bool{false, true} {
		t.Run(fmt.Sprint("terminal=", terminalBeforeDisconnect), func(t *testing.T) {
			_, _, control, _, d := criticalHost(t)
			ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
			defer cancel()
			identity := new(hc2.Session)
			a, _, err := hc2.DialSession(ctx, control, nil, identity)
			if err != nil {
				t.Fatal(err)
			}
			defer a.Close()
			adminWaitExecReady(t, ctx, a)
			lease, err := a.AcquireOperator(ctx)
			if err != nil {
				t.Fatal(err)
			}
			argv := []string{"/bin/cat"}
			if terminalBeforeDisconnect {
				argv = []string{"/bin/uname", "-a"}
			}
			start, _ := hc2.EncodeExecStart("", argv)
			payload, _ := hc2.ClassifiedStartPayload(hc2.ExecOrdinary, [16]byte{}, start)
			fr, err := a.OperatorMutation(ctx, lease.LeaseGeneration, hc2.TypeExecStartClassified, payload)
			if err != nil {
				t.Fatal(err)
			}
			st, ok := hc2.DecodeExecState(fr.Payload)
			if !ok {
				t.Fatal("bad START")
			}
			if terminalBeforeDisconnect {
				waitRawDone(t, ctx, a, st.Ref)
			}
			d.command(t, 'T', 't')
			if _, err := a.ReleaseOperator(ctx, lease.LeaseGeneration); err != nil {
				t.Fatal(err)
			}
			a.Close()
			b, _, err := hc2.Dial(ctx, control, nil)
			if err != nil {
				t.Fatal(err)
			}
			defer b.Close()
			other, err := b.AcquireOperator(ctx)
			if err != nil || other.LeaseGeneration == 0 {
				t.Fatal("foreign admission", other, err)
			}
			_, err = b.OperatorMutation(ctx, other.LeaseGeneration, hc2.TypeExecRelease, hc2.U64Payload(st.Ref))
			var denied *hc2.Error
			if !errors.As(err, &denied) || denied.Code != hc2.ErrNotFound {
				t.Fatal("foreign lease acquired EXEC ownership", err)
			}
			d.command(t, 'T', 't')
			if _, err := b.ReleaseOperator(ctx, other.LeaseGeneration); err != nil {
				t.Fatal(err)
			}
			entries := releaseEntries(t, d)
			if len(entries) != 1 || entries[0].active != 1 ||
				(!terminalBeforeDisconnect && entries[0].terminal != 0) {
				t.Fatal("disconnect released/killed EXEC", entries)
			}
			a, _, err = hc2.DialSession(ctx, control, nil, identity)
			if err != nil {
				t.Fatal("authenticated resume", err)
			}
			defer a.Close()
			lease, err = a.AcquireOperator(ctx)
			if err != nil || lease.LeaseGeneration == 0 {
				t.Fatal(lease, err)
			}
			if !terminalBeforeDisconnect {
				if _, err := a.OperatorMutation(ctx, lease.LeaseGeneration, hc2.TypeExecStdinClose, hc2.U64Payload(st.Ref)); err != nil {
					t.Fatal(err)
				}
				waitRawDone(t, ctx, a, st.Ref)
			}
			if _, err := a.OperatorMutation(ctx, lease.LeaseGeneration, hc2.TypeExecRelease, hc2.U64Payload(st.Ref)); err != nil {
				t.Fatal(err)
			}
			d.command(t, 'T', 't')
			if _, err := a.ReleaseOperator(ctx, lease.LeaseGeneration); err != nil {
				t.Fatal(err)
			}
			entries = releaseEntries(t, d)
			if len(entries) != 1 || entries[0].active != 0 {
				t.Fatal("resumed release", entries)
			}
			if _, err := a.Request(ctx, hc2.TypeSessionClose, nil); err != nil {
				t.Fatal("idle owner CLOSE", err)
			}
			if entries := releaseEntries(t, d); len(entries) != 0 {
				t.Fatal("session CLOSE retained metadata", entries)
			}
		})
	}
}

func TestMCPExecReleaseBehindRetiring(t *testing.T) {
	root, dir, control, _, d := criticalHost(t)
	a := launchMCP(t, root, control, filepath.Join(dir, "runtime"))
	st := callTool(t, a.session, "command_start", map[string]any{"argv": []string{"/bin/uname", "-a"}})
	token := st["command_token"].(string)
	waitCommandDone(t, a.session, token)
	waitReleaseFree(t, d.legacy)
	entries := releaseEntries(t, d)
	if len(entries) != 1 {
		t.Fatal(entries)
	}
	d.command(t, 'Y', 'y')
	conn, err := net.DialTimeout("unix", d.legacy, time.Second)
	if err != nil {
		t.Fatal(err)
	}
	conn.SetDeadline(time.Now().Add(5 * time.Second))
	fmt.Fprintf(conn, "EXEC STATUS %d\n", entries[0].id)
	reply, err := io.ReadAll(conn)
	conn.Close()
	if err != nil || !strings.Contains(string(reply), "STATUS state=4 ") {
		t.Fatalf("real terminal control reply: %q %v", reply, err)
	}
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	type result struct {
		reply *mcp.CallToolResult
		err   error
	}
	completed := make(chan result, 1)
	go func() {
		reply, err := a.session.CallTool(ctx, &mcp.CallToolParams{
			Name: "command_release", Arguments: map[string]any{"command_token": token},
		})
		completed <- result{reply, err}
	}()
	for {
		status := adminRequest(t, d.legacy, "STATUS")
		if strings.Contains(status, "active_control=1") {
			break // RELEASE admitted but target dispatch blocked by retirement
		}
		if ctx.Err() != nil {
			t.Fatal("RELEASE never reached retirement barrier", status)
		}
	}
	select {
	case out := <-completed:
		t.Fatalf("release returned before remote RELEASE: %+v", out)
	default:
	}
	d.command(t, 'Z', 'z')
	out := <-completed
	if out.err != nil || out.reply == nil || out.reply.IsError {
		t.Fatalf("release failed after retirement: %+v", out)
	}
	content, ok := out.reply.StructuredContent.(map[string]any)
	if !ok || content["released"] != true {
		t.Fatal("release acknowledgement missing", out.reply)
	}
	waitReleaseFree(t, d.legacy)
	entries = releaseEntries(t, d)
	if len(entries) != 1 || entries[0].active != 0 {
		t.Fatal("pending cleanup intention lost", entries)
	}
}

func waitRawDone(t *testing.T, ctx context.Context, c *hc2.Client, ref uint64) {
	t.Helper()
	for {
		fr, err := c.Request(ctx, hc2.TypeExecStatus, hc2.U64Payload(ref))
		if err == nil {
			if st, ok := hc2.DecodeExecState(fr.Payload); ok && st.State == 4 {
				return
			}
		} else {
			var busy *hc2.Error
			if !errors.As(err, &busy) || busy.Code != hc2.ErrBusy {
				t.Fatal(err)
			}
		}
		if ctx.Err() != nil {
			t.Fatal(ctx.Err())
		}
	}
}

func releaseCommand(t *testing.T, s *mcp.ClientSession, token string) {
	t.Helper()
	callTool(t, s, "command_close_stdin", map[string]any{"command_token": token})
	waitCommandDone(t, s, token)
	callTool(t, s, "command_release", map[string]any{"command_token": token})
}

func waitReleaseFree(t *testing.T, legacy string) {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	for {
		st := adminRequest(t, legacy, "STATUS")
		if strings.Contains(st, "state=FREE") && strings.Contains(st, "blockers: mask=0\n") &&
			strings.Contains(st, "active_control=0 retiring_stream=0") {
			return
		}
		if ctx.Err() != nil {
			t.Fatal("safe lease release never settled:\n", st)
		}
	}
}
