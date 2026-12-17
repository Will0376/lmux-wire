package hc2

import (
	"bufio"
	"context"
	"errors"
	"net"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

func registrationPipe(t *testing.T) (*Client, net.Conn, <-chan struct{}) {
	t.Helper()
	a, b := net.Pipe()
	b.SetDeadline(time.Now().Add(5 * time.Second))
	c := &Client{conn: a, br: bufio.NewReader(a), bw: bufio.NewWriter(a),
		pending: make(map[uint64]*pendingRequest)}
	done := make(chan struct{})
	go func() { defer close(done); c.readLoop() }()
	t.Cleanup(func() { c.Close(); b.Close(); <-done })
	return c, b, done
}

func TestRegistrationPrecedesCallerReturnAndNextFrame(t *testing.T) {
	c, server, _ := registrationPipe(t)
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	entered, resume := make(chan struct{}), make(chan struct{})
	var resumeOnce sync.Once
	unblock := func() { resumeOnce.Do(func() { close(resume) }) }
	defer unblock()
	completed := make(chan error, 1)
	var registered atomic.Bool
	observed := make(chan bool, 1)
	c.handler = &registrationHandler{registered: &registered, observed: observed}
	go func() {
		_, err := c.request(ctx, TypeExecStart, nil, func(Frame) error {
			// Closed takes Client.mu: prove the registrar does not hold it.
			c.Closed()
			close(entered)
			<-resume
			registered.Store(true)
			return nil
		})
		completed <- err
	}()
	req, err := readFrame(bufio.NewReader(server))
	if err != nil {
		t.Fatal(err)
	}
	written := make(chan error, 1)
	go func() {
		_, err := server.Write(append(buildFrame(t, TypeExecStarted, req.RequestID, nil),
			buildFrame(t, TypeExecStdout, 0, U64Payload(1))...))
		written <- err
	}()
	<-entered
	select {
	case err := <-completed:
		t.Fatal("request returned before registration", err)
	default:
	}
	if registered.Load() {
		t.Fatal("registration gate bypassed")
	}
	select {
	case <-observed:
		t.Fatal("event dispatched before registration")
	default:
	}
	unblock()
	if err := <-completed; err != nil || !registered.Load() {
		t.Fatal(err, registered.Load())
	}
	if err := <-written; err != nil {
		t.Fatal(err)
	}
	if !<-observed {
		t.Fatal("event observed unregistered state")
	}
}

type registrationHandler struct {
	captureHandler
	registered *atomic.Bool
	observed   chan bool
}

func (h *registrationHandler) ExecOutput(string, uint64, []byte) {
	h.observed <- h.registered.Load()
}

func TestRegistrationFailureClosesTransport(t *testing.T) {
	c, server, done := registrationPipe(t)
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	failure := errors.New("transcript creation failed")
	completed := make(chan error, 1)
	go func() {
		_, err := c.request(ctx, TypeExecStart, nil, func(Frame) error { return failure })
		completed <- err
	}()
	req, err := readFrame(bufio.NewReader(server))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := server.Write(buildFrame(t, TypeExecStarted, req.RequestID, nil)); err != nil {
		t.Fatal(err)
	}
	if err := <-completed; !errors.Is(err, failure) {
		t.Fatal("registration error hidden", err)
	}
	<-done
	if closed, err := c.Closed(); !closed || !errors.Is(err, failure) {
		t.Fatal(closed, err)
	}
}

func TestCancelledRequestCannotRegisterLateReply(t *testing.T) {
	c, server, done := registrationPipe(t)
	ctx, cancel := context.WithCancel(context.Background())
	var called atomic.Bool
	completed := make(chan error, 1)
	go func() {
		_, err := c.request(ctx, TypeExecStart, nil, func(Frame) error { called.Store(true); return nil })
		completed <- err
	}()
	req, err := readFrame(bufio.NewReader(server))
	if err != nil {
		t.Fatal(err)
	}
	cancel()
	if err := <-completed; !errors.Is(err, context.Canceled) {
		t.Fatal(err)
	}
	if _, err := server.Write(buildFrame(t, TypeExecStarted, req.RequestID, nil)); err != nil {
		t.Fatal(err)
	}
	server.Close()
	<-done
	if called.Load() {
		t.Fatal("late reply mutated a cancelled registration")
	}
}

func TestRejectedStartDoesNotRegister(t *testing.T) {
	c, server, _ := registrationPipe(t)
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	var called atomic.Bool
	completed := make(chan error, 1)
	go func() {
		_, err := c.request(ctx, TypeExecStart, nil, func(Frame) error { called.Store(true); return nil })
		completed <- err
	}()
	req, err := readFrame(bufio.NewReader(server))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := server.Write(buildFrame(t, TypeError, req.RequestID, []byte{7, 0, 0, 0})); err != nil {
		t.Fatal(err)
	}
	var rejected *Error
	if err := <-completed; !errors.As(err, &rejected) || rejected.Code != ErrResourceLimit || called.Load() {
		t.Fatal("rejected START registered state", err, called.Load())
	}
}
