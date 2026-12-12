package main

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"strings"
	"time"

	"lmux/internal/hc2"
)

type controlClient interface {
	Request(context.Context, uint16, []byte) (hc2.Frame, error)
	AcquireOperator(context.Context) (hc2.OperatorState, error)
	ReleaseOperator(context.Context, uint64) (hc2.OperatorState, error)
	OperatorStatus(context.Context) (hc2.OperatorState, error)
	OperatorMutation(context.Context, uint64, uint16, []byte) (hc2.Frame, error)
	Closed() (bool, error)
	Close() error
}

func mutationTool(name string) bool {
	switch name {
	case "command_start", "command_write_stdin", "command_close_stdin",
		"command_signal", "command_release", "file_put", "file_get",
		"file_put_start", "file_get_start", "file_operation_cancel":
		return true
	case "debug_capabilities", "debug_list", "debug_status", "debug_diagnostics_read", "debug_wait":
		return false // These only read local state, never issue GDB/MI.
	default:
		// Even evaluate/memory/threads can execute expressions or change GDB
		// context. No arbitrary MI operation is considered standby-safe.
		return len(name) >= 6 && name[:6] == "debug_"
	}
}

func mutationType(typ uint16) bool {
	switch typ {
	case hc2.TypeExecStart, hc2.TypeExecStartClassified, hc2.TypeDebugCleanup, hc2.TypeExecStdinData, hc2.TypeExecStdinClose,
		hc2.TypeExecSignal, hc2.TypeExecRelease, hc2.TypeFilePutStart,
		hc2.TypeFileGetStart, hc2.TypeFilePutStartIdempotent,
		hc2.TypeFileGetStartIdempotent, hc2.TypeFileCancel:
		return true
	}
	return false
}

// The debug bridge may send stdin asynchronously. It uses only the generation
// admitted by the tool, never acquires on its own and never falls back to legacy.
type operatorTransport struct {
	a *app
	c controlClient
}

func (t operatorTransport) Request(ctx context.Context, typ uint16, p []byte) (hc2.Frame, error) {
	if !mutationType(typ) {
		return t.c.Request(ctx, typ, p)
	}
	return t.a.mutationRequest(ctx, t.c, typ, p)
}

func (a *app) mutationRequest(ctx context.Context, c controlClient, typ uint16, p []byte) (hc2.Frame, error) {
	a.mu.Lock()
	gen := a.leaseGeneration
	valid := a.hc == c && !a.closing
	a.mu.Unlock()
	if !valid || gen == 0 {
		return hc2.Frame{}, fmt.Errorf("FENCED: explicit operator admission required")
	}
	return c.OperatorMutation(ctx, gen, typ, p)
}

func (a *app) callTool(ctx context.Context, name string, args []byte) (any, error) {
	if name == "command_release" {
		var p struct {
			CommandToken string `json:"command_token"`
		}
		if json.Unmarshal(args, &p) == nil {
			if _, exists := a.session.Command(p.CommandToken); !exists {
				return map[string]any{"released": true}, nil
			}
		}
	}
	if !mutationTool(name) {
		return a.dispatchTool(ctx, name, args)
	}
	// Serialize only this process's tool admissions. The daemon owns the FIFO.
	if !a.operatorMu.TryLock() {
		return nil, fmt.Errorf("BUSY: another mutating tool is in flight in this MCP instance; no mutation sent")
	}
	defer a.operatorMu.Unlock()
	if strings.HasPrefix(name, "debug_") && name != "debug_start" {
		var p struct {
			DebugToken string `json:"debug_token"`
		}
		if err := json.Unmarshal(args, &p); err != nil {
			return nil, err
		}
		d, err := a.debugManager()
		if err != nil {
			return nil, err
		}
		s, ok := d.Get(p.DebugToken)
		if !ok {
			return nil, fmt.Errorf("NOT_FOUND")
		}
		if err := s.Admit(ctx, name == "debug_detach" || name == "debug_stop"); err != nil {
			return nil, err
		}
		a.mu.Lock()
		a.leaseGeneration = s.AuthorityGeneration()
		a.mu.Unlock()
		out, err := a.dispatchTool(ctx, name, args)
		a.mu.Lock()
		c := a.hc
		a.mu.Unlock()
		if c != nil {
			_ = a.releaseOperator(c)
		}
		return out, err
	}
	c, _, err := a.client()
	if err != nil {
		return nil, err
	}
	admitCtx, cancel := context.WithTimeout(ctx, 3*time.Second)
	st, err := c.AcquireOperator(admitCtx)
	cancel()
	if err != nil {
		return nil, err
	}
	if st.SessionState != hc2.OperatorOwner || st.LeaseGeneration == 0 {
		a.mu.Lock()
		a.operatorWaiting = st.SessionState == hc2.OperatorWaiting
		a.mu.Unlock()
		return nil, fmt.Errorf("WAITING/BUSY: operator state=%d position=%d blockers=0x%x; no mutation sent; retry this tool after handoff", st.State, st.Position, st.Blockers)
	}
	a.mu.Lock()
	a.leaseGeneration = st.LeaseGeneration
	a.operatorWaiting = false
	a.mu.Unlock()
	if st.State == hc2.OperatorRecoveryRequired {
		_ = a.releaseOperator(c)
		return nil, fmt.Errorf("RECOVERY_REQUIRED: operator blockers=0x%x; no mutation sent", st.Blockers)
	}
	out, toolErr := a.dispatchTool(ctx, name, args)
	releaseErr := a.releaseOperator(c)
	if releaseErr != nil {
		if result, ok := out.(map[string]any); ok {
			result["operator_release"] = releaseErr.Error()
		}
	}
	return out, toolErr
}

// BUSY keeps both authority and blockers intact. No EXEC_RELEASE, FILE_CANCEL,
// detach or forced revoke is part of voluntary lease release.
func (a *app) releaseOperator(c controlClient) error {
	a.mu.Lock()
	gen := a.leaseGeneration
	a.mu.Unlock()
	if gen == 0 {
		return nil
	}
	ctx, cancel := context.WithTimeout(context.Background(), time.Second)
	defer cancel()
	st, err := c.OperatorStatus(ctx)
	if err != nil {
		return err
	}
	if st.SessionState != hc2.OperatorOwner || st.LeaseGeneration != gen {
		a.mu.Lock()
		a.leaseGeneration = 0
		a.mu.Unlock()
		return nil
	}
	_, err = c.ReleaseOperator(ctx, gen)
	if err == nil {
		a.mu.Lock()
		a.leaseGeneration = 0
		a.mu.Unlock()
	} else {
		var hcErr *hc2.Error
		if errors.As(err, &hcErr) && hcErr.Code == hc2.ErrBusy {
			err = fmt.Errorf("BUSY: safe operator release blocked (blockers=0x%x): %w", st.Blockers, err)
		}
		a.session.Journal("OPERATOR_RELEASE_BLOCKED", map[string]any{"blockers": st.Blockers, "message": err.Error()})
	}
	return err
}

func (a *app) maintainOperator(ctx context.Context) {
	tick := time.NewTicker(250 * time.Millisecond)
	defer tick.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-tick.C:
			if !a.operatorMu.TryLock() {
				continue
			}
			a.mu.Lock()
			c, gen, waiting := a.hc, a.leaseGeneration, a.operatorWaiting
			a.mu.Unlock()
			if c != nil && waiting && gen == 0 {
				// A completed WAITING call has no pending mutation to dispatch.
				// Relinquish an unused FIFO grant instead of holding it merely
				// because this MCP process remains alive.
				check, cancel := context.WithTimeout(ctx, time.Second)
				st, err := c.OperatorStatus(check)
				cancel()
				if err == nil && st.SessionState == hc2.OperatorOwner {
					a.mu.Lock()
					a.leaseGeneration = st.LeaseGeneration
					a.operatorWaiting = false
					a.mu.Unlock()
					gen = st.LeaseGeneration
				}
			}
			if c != nil {
				a.mu.Lock()
				debug := a.debug
				a.mu.Unlock()
				if debug != nil {
					check, cancel := context.WithTimeout(ctx, time.Second)
					debug.PollAuthority(check)
					cancel()
				}
			}
			if c != nil && gen != 0 {
				_ = a.releaseOperator(c)
			}
			a.operatorMu.Unlock()
		}
	}
}
