package main

import (
	"context"
	"strings"
	"testing"
	"time"

	"lmux/internal/hc2"
)

func TestEveryToolHasExplicitAdmissionClassification(t *testing.T) {
	readOnly := map[string]bool{
		"lmux_status": true, "command_list": true, "command_status": true,
		"command_read": true, "file_operation_status": true, "file_operation_wait": true,
		"debug_capabilities": true, "debug_list": true, "debug_status": true,
		"debug_diagnostics_read": true, "debug_wait": true,
	}
	for _, spec := range tools() {
		if mutationTool(spec.Name) == readOnly[spec.Name] {
			t.Errorf("tool %s lacks correct explicit admission classification", spec.Name)
		}
	}
}

func TestConcurrentMutationReturnsBoundedLocalBusy(t *testing.T) {
	a := testApp(t)
	a.operatorMu.Lock()
	defer a.operatorMu.Unlock()
	_, err := a.callTool(context.Background(), "command_start", []byte(`{"argv":["/bin/true"]}`))
	if err == nil || !strings.Contains(err.Error(), "BUSY") {
		t.Fatal("concurrent tool did not return local BUSY", err)
	}
}

type idleGrantClient struct {
	mcpFakeHC2
	released chan struct{}
}

func (c *idleGrantClient) ReleaseOperator(context.Context, uint64) (hc2.OperatorState, error) {
	select {
	case c.released <- struct{}{}:
	default:
	}
	return hc2.OperatorState{}, nil
}

func TestCompletedWaitingCallDoesNotHoldUnusedGrant(t *testing.T) {
	a := testApp(t)
	c := &idleGrantClient{released: make(chan struct{}, 1)}
	a.hc = c
	a.operatorWaiting = true
	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan struct{})
	go func() { defer close(done); a.maintainOperator(ctx) }()
	defer func() { cancel(); <-done }()
	select {
	case <-c.released:
	case <-time.After(2 * time.Second):
		t.Fatal("unused FIFO grant retained by idle MCP")
	}
}
