package main

import (
	"context"
	"fmt"
	"os/exec"
	"strings"
	"sync"
	"testing"
	"time"

	"lmux/internal/hc2"
)

// Private caller-scheduling adapter: the real HC2 reader remains free to drain
// frames while the START caller cannot yet process its response. No wire data
// is reordered, fabricated, dropped or delayed by this adapter.
type startReturnGate struct {
	controlClient
	received chan hc2.Frame
	resume   chan struct{}
}

func (g *startReturnGate) OperatorMutation(ctx context.Context, gen uint64, typ uint16, p []byte) (hc2.Frame, error) {
	fr, err := g.controlClient.OperatorMutation(ctx, gen, typ, p)
	if typ == hc2.TypeExecStartClassified && err == nil {
		g.received <- fr
		<-g.resume
	}
	return fr, err
}

func (g *startReturnGate) OperatorMutationRegistered(ctx context.Context, gen uint64, typ uint16, p []byte, register func(hc2.Frame) error) (hc2.Frame, error) {
	fr, err := g.controlClient.OperatorMutationRegistered(ctx, gen, typ, p, register)
	if typ == hc2.TypeExecStartClassified && err == nil {
		g.received <- fr
		<-g.resume
	}
	return fr, err
}

type startTimeline struct {
	*app
	mu       sync.Mutex
	lines    []string
	done     chan struct{}
	doneOnce sync.Once
}

func (h *startTimeline) record(kind string, ref uint64) {
	h.app.mu.Lock()
	registered := h.execRefs[ref] != ""
	h.app.mu.Unlock()
	h.mu.Lock()
	if len(h.lines) < 32 {
		h.lines = append(h.lines, fmt.Sprintf("%s ref=%d registered=%v", kind, ref, registered))
	}
	h.mu.Unlock()
}

func (h *startTimeline) ExecOutput(stream string, ref uint64, p []byte) {
	h.record(fmt.Sprintf("%s bytes=%d", stream, len(p)), ref)
	h.app.ExecOutput(stream, ref, p)
}

func (h *startTimeline) ExecState(st hc2.ExecState) {
	h.record(fmt.Sprintf("state=%d", st.State), st.Ref)
	h.app.ExecState(st)
	if st.State == 4 {
		h.doneOnce.Do(func() { close(h.done) })
	}
}

func TestMCPStdoutBeforeStartReturn(t *testing.T) {
	_, _, control, _ := multiHost(t)
	a := testApp(t)
	handler := &startTimeline{app: a, done: make(chan struct{})}
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	c, caps, err := hc2.Dial(ctx, control, handler)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	adminWaitExecReady(t, ctx, c)
	gate := &startReturnGate{controlClient: c, received: make(chan hc2.Frame, 1), resume: make(chan struct{})}
	a.hc, a.caps = gate, caps
	type result struct {
		out any
		err error
	}
	completed := make(chan result, 1)
	go func() {
		out, err := a.callTool(ctx, "command_start", []byte(`{"argv":["/bin/uname","-a"]}`))
		completed <- result{out, err}
	}()
	resumed := false
	defer func() {
		if !resumed {
			close(gate.resume)
		}
	}()
	select {
	case fr := <-gate.received:
		st, _ := hc2.DecodeExecState(fr.Payload)
		t.Logf("HC2 START received request=%d ref=%d; caller return held", fr.RequestID, st.Ref)
	case <-ctx.Done():
		t.Fatal("START response boundary", ctx.Err())
	}
	select {
	case <-handler.done:
	case <-ctx.Done():
		t.Fatal("real OUTPUT/DONE did not reach dispatcher", ctx.Err())
	}
	handler.mu.Lock()
	t.Log("reader timeline:\n" + strings.Join(handler.lines, "\n"))
	handler.mu.Unlock()
	close(gate.resume)
	resumed = true
	got := <-completed
	if got.err != nil {
		t.Fatal(got.err)
	}
	if got.out.(map[string]any)["state"] != "DONE" {
		t.Fatal("late START caller overwrote the reader's DONE state", got.out)
	}
	token := got.out.(map[string]any)["command_token"].(string)
	cursor := got.out.(map[string]any)["initial_cursor"].(string)
	items, _, _, err := a.session.Read(token, cursor, 65536, 256)
	if err != nil {
		t.Fatal(err)
	}
	var stdout strings.Builder
	for _, ev := range items {
		if ev["stream"] == "stdout" {
			stdout.WriteString(ev["text"].(string))
		}
	}
	want, err := exec.Command("/bin/uname", "-a").Output()
	if err != nil {
		t.Fatal(err)
	}
	if stdout.String() != string(want) {
		t.Errorf("stdout dropped before START caller return: got %q (%d bytes), want %q (%d bytes)",
			stdout.String(), stdout.Len(), want, len(want))
	}
	if _, err := a.callTool(ctx, "command_release", []byte(fmt.Sprintf(`{"command_token":%q}`, token))); err != nil {
		t.Fatal(err)
	}
}
