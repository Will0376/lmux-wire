package debug

import (
	"context"
	"errors"
	"sync"
	"testing"
	"time"

	"lmux/internal/hc2"
)

type fencedAuthority struct {
	mu          sync.Mutex
	fenced      bool
	started     chan struct{}
	proceed     chan struct{}
	quarantined chan struct{}
	accepted    int
	observation hc2.DebugResource
}

func (f *fencedAuthority) Generation() uint64 { return 7 }
func (f *fencedAuthority) Request(ctx context.Context, typ uint16, p []byte) (hc2.Frame, error) {
	f.started <- struct{}{}
	<-f.proceed
	f.mu.Lock()
	defer f.mu.Unlock()
	if f.fenced {
		return hc2.Frame{}, &hc2.Error{Code: hc2.ErrFenced, Message: "old generation"}
	}
	f.accepted++
	return hc2.Frame{}, nil
}
func (f *fencedAuthority) Check(context.Context, bool) (hc2.DebugResource, error) {
	return f.observation, nil
}

func TestGlobalRecoveryGatesNewMIButAllowsProvenOwnerCleanup(t *testing.T) {
	f := &fencedAuthority{observation: hc2.DebugResource{State: hc2.DebugActive, Generation: 7, RecoveryRequired: true}}
	s := &Session{authority: f, State: "STOPPED"}
	if err := s.Admit(context.Background(), false); err == nil {
		t.Fatal("new MI bypassed global recovery")
	}
	if s.State != "STOPPED" {
		t.Fatal("global recovery alone destroyed known local context")
	}
	if err := s.Admit(context.Background(), true); err != nil {
		t.Fatal("owned cleanup deadlocked on unrelated recovery", err)
	}
}
func (f *fencedAuthority) Quarantine(context.Context, uint32) error {
	select {
	case f.quarantined <- struct{}{}:
	default:
	}
	return nil
}

func TestCriticalAsyncQueueFencedWithoutCleanupOrGenerationSubstitution(t *testing.T) {
	f := &fencedAuthority{started: make(chan struct{}, 1), proceed: make(chan struct{}), quarantined: make(chan struct{}, 1)}
	legacy := &fakeHC2{}
	m := NewManager(Config{}, legacy, nil)
	s := &Session{mgr: m, authority: f, ExecRef: 1, State: "STOPPED", done: make(chan struct{}), wait: make(chan struct{}),
		rspData: make(chan struct{}, 1), rspSpace: make(chan struct{}, 1), stdinReady: make(chan struct{}, 1)}
	s.rspPending = []byte("$c#63$another#00")
	done := make(chan struct{})
	go func() { defer close(done); s.writeTargetStdin() }()
	select {
	case <-f.started:
	case <-time.After(time.Second):
		t.Fatal("no async RSP write")
	}
	f.mu.Lock()
	f.fenced = true
	f.mu.Unlock()
	close(f.proceed)
	select {
	case <-done:
	case <-time.After(time.Second):
		t.Fatal("fenced RSP writer did not terminate")
	}
	if s.Status()["state"] != "QUARANTINED" || f.accepted != 0 {
		t.Fatal("old queued bytes accepted", s.Status())
	}
	if s.AuthorityGeneration() != 7 {
		t.Fatal("generation substituted")
	}
	if len(legacy.signals) != 0 || len(legacy.releases) != 0 || len(legacy.stdinCloses) != 0 {
		t.Fatal("quarantine sent target cleanup")
	}
	if _, ok := s.nextRSPChunk(); ok {
		t.Fatal("quarantined queue replayed")
	}
}

func TestReadOnlyTransportFailureDoesNotBecomeAuthorityLoss(t *testing.T) {
	if definitiveAuthorityFailure(context.DeadlineExceeded) || definitiveAuthorityFailure(errors.New("temporary EOF")) {
		t.Fatal("transport observation failure treated as revoke")
	}
	if !definitiveAuthorityFailure(&hc2.Error{Code: hc2.ErrFenced, Message: "stale"}) {
		t.Fatal("fence not recognized")
	}
}

type mismatchedResolvedAuthority struct{ fencedAuthority }

func (f *mismatchedResolvedAuthority) Check(context.Context, bool) (hc2.DebugResource, error) {
	return hc2.DebugResource{State: hc2.DebugResolved, Generation: 8, Token: [16]byte{1}, Terminal: true},
		&hc2.Error{Code: hc2.ErrFenced, Message: "resource generation mismatch"}
}
func TestMismatchedResolvedSnapshotIsNotRecoveryEvidence(t *testing.T) {
	f := &mismatchedResolvedAuthority{}
	s := &Session{authority: f, resourceToken: [16]byte{1}, State: "STOPPED", done: make(chan struct{}), wait: make(chan struct{})}
	s.RefreshAuthority(context.Background())
	if s.remoteResolved || s.State != "QUARANTINED" || s.resourceObservation.Generation != 0 {
		t.Fatal("mismatched diagnostic state became terminal evidence")
	}
}
