package debug

import (
	"context"
	"errors"
	"fmt"

	"lmux/internal/gdbmi"
	"lmux/internal/hc2"
)

// Bound at START admission, immutable for this resource and every queued byte.
// Implementations MUST NOT substitute a later operator generation.
type CriticalAuthority interface {
	Request(context.Context, uint16, []byte) (hc2.Frame, error)
	Check(context.Context, bool) (hc2.DebugResource, error)
	Quarantine(context.Context, uint32) error
	Generation() uint64
}

func (s *Session) miCommand(ctx context.Context, command string) (gdbmi.Record, error) {
	if err := ctx.Err(); err != nil {
		return gdbmi.Record{}, err
	}
	record, err := s.gdb.Command(ctx, command)
	if err != nil && record.Kind != gdbmi.Result && s.authority != nil {
		// An expired tool context is not a cancellation/rollback of GDB's RSP.
		s.fail("ERROR", fmt.Errorf("MI operation outcome uncertain: %w", err))
	}
	return record, err
}

type CriticalBinder interface {
	BindDebug(context.Context, [16]byte) (CriticalAuthority, error)
}

func (s *Session) execRequest(ctx context.Context, typ uint16, p []byte) (hc2.Frame, error) {
	if s.authority != nil {
		return s.authority.Request(ctx, typ, p)
	}
	return s.mgr.hcClient().Request(ctx, typ, p)
}

func (s *Session) AuthorityGeneration() uint64 {
	if s.authority == nil {
		return 0
	}
	return s.authority.Generation()
}

func (s *Session) Admit(ctx context.Context, cleanup bool) error {
	if s.authority == nil {
		return nil
	} // legacy embedded adapters stay conservative
	s.mu.Lock()
	quarantined := s.State == "QUARANTINED"
	s.mu.Unlock()
	if quarantined {
		return fmt.Errorf("RECOVERY_REQUIRED: debug context quarantined")
	}
	r, err := s.authority.Check(ctx, cleanup)
	s.observeResource(r)
	if err != nil {
		if definitiveAuthorityFailure(err) {
			s.quarantine(err)
		}
		return err
	}
	if r.State == hc2.DebugResolved {
		return fmt.Errorf("debug resource resolved; no further target mutations")
	}
	if !cleanup && r.YieldPending {
		return fmt.Errorf("BUSY: yield pending; only owned debug cleanup permitted")
	}
	if !cleanup && r.RecoveryRequired {
		return fmt.Errorf("RECOVERY_REQUIRED: only proven owned debug cleanup permitted")
	}
	return nil
}

func (s *Session) RefreshAuthority(ctx context.Context) {
	if s.authority == nil {
		return
	}
	s.mu.Lock()
	quarantined := s.State == "QUARANTINED"
	s.mu.Unlock()
	if quarantined {
		_ = s.authority.Quarantine(ctx, hc2.DebugReasonBridge)
	}
	r, err := s.authority.Check(ctx, false)
	s.observeResource(r)
	if err == nil && r.State == hc2.DebugResolved {
		s.mu.Lock()
		s.remoteResolved = true
		s.State = "EXITED"
		s.mu.Unlock()
		s.closeLocal()
		return
	}
	if err != nil {
		if definitiveAuthorityFailure(err) {
			s.quarantine(err)
		}
	}
}

func (s *Session) observeResource(r hc2.DebugResource) {
	if r.Token == s.resourceToken && r.Token != [16]byte{} && r.Generation == s.AuthorityGeneration() {
		s.mu.Lock()
		s.resourceObservation = r
		s.mu.Unlock()
	}
}

func definitiveAuthorityFailure(err error) bool {
	var lost *hc2.SessionLostError
	if errors.As(err, &lost) {
		return true
	}
	var hcErr *hc2.Error
	if errors.As(err, &hcErr) {
		switch hcErr.Code {
		case hc2.ErrFenced, hc2.ErrSessionLost, hc2.ErrNotFound, hc2.ErrProtocol, hc2.ErrUnauthorized:
			return true
		}
	}
	return false
}

func (m *Manager) PollAuthority(ctx context.Context) {
	m.mu.Lock()
	var sessions []*Session
	for _, s := range m.sessions {
		s.mu.Lock()
		pending := !s.remoteResolved
		s.mu.Unlock()
		if s.authority != nil && pending && !m.localClosed {
			sessions = append(sessions, s)
		}
	}
	m.mu.Unlock()
	for _, s := range sessions {
		s.RefreshAuthority(ctx)
	}
}

func (s *Session) quarantine(err error) {
	s.mu.Lock()
	if s.remoteResolved || s.cleanupRequested {
		s.mu.Unlock()
		return
	}
	s.State = "QUARANTINED"
	s.LastError = "RECOVERY_REQUIRED: " + err.Error()
	ch := s.wait
	s.wait = make(chan struct{})
	s.mu.Unlock()
	close(ch)
	s.closeLocal()
}

// Closing local plumbing can itself affect a debugger's remote behavior. It is
// not evidence of remote exit, and sends no intentional detach/kill/EOF.
func (s *Session) closeLocal() {
	s.cleanupMu.Lock()
	defer s.cleanupMu.Unlock()
	s.mu.Lock()
	s.cleaned = true
	cancel, ln, conn, gdb := s.connectCancel, s.ln, s.conn, s.gdb
	s.connectCancel = nil
	s.mu.Unlock()
	closeOnce(s.done)
	s.signalRSPData()
	s.signalRSPSpace()
	s.signal(s.stdinReady)
	if cancel != nil {
		cancel()
	}
	if ln != nil {
		_ = ln.Close()
	}
	if conn != nil {
		_ = conn.Close()
	}
	if gdb != nil {
		_ = gdb.Close()
	}
	s.removeOwnedSocket()
}
