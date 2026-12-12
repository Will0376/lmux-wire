package debug

import (
	"context"
	"fmt"
	"time"

	"lmux/internal/hc2"
)

func (s *Session) awaitCriticalTerminal(ctx context.Context) error {
	for {
		r, err := s.authority.Check(ctx, false)
		if err != nil {
			return err
		}
		if r.State == hc2.DebugResolved && r.Terminal {
			s.mu.Lock()
			s.remoteResolved = true
			s.State = "EXITED"
			s.mu.Unlock()
			s.closeLocal()
			return nil
		}
		if ctx.Err() != nil {
			return ctx.Err()
		}
		// Target STATUS is authoritative; merely completing MI detach is not.
		_, _ = s.execRequest(ctx, hc2.TypeExecStatus, hc2.U64Payload(s.ExecRef))
	}
}

func (s *Session) detachCritical(ctx context.Context) (map[string]any, error) {
	if err := s.Admit(ctx, true); err != nil {
		return nil, err
	}
	s.mu.Lock()
	s.cleanupRequested = true
	gdb := s.gdb
	s.mu.Unlock()
	if gdb == nil {
		return nil, s.cleanupUncertain(fmt.Errorf("GDB unavailable for controlled detach"))
	}
	if _, err := gdb.Command(ctx, "-target-detach"); err != nil {
		return nil, s.cleanupUncertain(err)
	}
	wait, cancel := context.WithTimeout(ctx, 2*time.Second)
	defer cancel()
	if err := s.awaitCriticalTerminal(wait); err != nil {
		return nil, s.cleanupUncertain(err)
	}
	s.setInferiorCleanup("detached")
	return map[string]any{"detached": true, "debug_token": s.Token, "remote_resolved": true}, nil
}

func (s *Session) stopCritical(ctx context.Context) error {
	if err := s.Admit(ctx, true); err != nil {
		return err
	}
	s.mu.Lock()
	s.cleanupRequested = true
	s.mu.Unlock()
	for _, sig := range []byte{hc2.SigTERM, hc2.SigKILL} {
		if _, err := s.execRequest(ctx, hc2.TypeExecSignal, hc2.SignalPayload(s.ExecRef, sig)); err != nil {
			return s.cleanupUncertain(err)
		}
		wait, cancel := context.WithTimeout(ctx, 2*time.Second)
		err := s.awaitCriticalTerminal(wait)
		cancel()
		if err == nil {
			return nil
		}
		if ctx.Err() != nil {
			return s.cleanupUncertain(err)
		}
	}
	return s.cleanupUncertain(fmt.Errorf("debug EXEC terminal state not proven"))
}

func (s *Session) cleanupUncertain(err error) error {
	ctx, cancel := context.WithTimeout(context.Background(), time.Second)
	defer cancel()
	_ = s.authority.Quarantine(ctx, hc2.DebugReasonAmbiguous)
	s.mu.Lock()
	s.cleanupRequested = false
	s.mu.Unlock()
	s.quarantine(err)
	return fmt.Errorf("RECOVERY_REQUIRED: cleanup outcome uncertain: %w", err)
}
