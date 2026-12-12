package hc2

import (
	"bufio"
	"bytes"
	"context"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"net"
	"path/filepath"
	"testing"
	"time"
)

func TestSessionResumeDoesNotReplayAmbiguousStart(t *testing.T) {
	path := filepath.Join(t.TempDir(), "hc2.sock")
	ln, err := net.Listen("unix", path)
	if err != nil {
		t.Fatal(err)
	}
	defer ln.Close()
	var credential [56]byte
	for i := range credential {
		credential[i] = byte(i + 1)
	}
	done := make(chan error, 1)
	go func() {
		for attempt := 0; attempt < 3; attempt++ {
			conn, err := ln.Accept()
			if err != nil {
				done <- err
				return
			}
			_ = conn.SetDeadline(time.Now().Add(5 * time.Second))
			r := bufio.NewReader(conn)
			fr, err := readFrame(r)
			if err != nil || fr.Type != TypeClientHello {
				conn.Close()
				done <- fmt.Errorf("hello: %v", err)
				return
			}
			hello := make([]byte, 14)
			binary.LittleEndian.PutUint32(hello, CapSessions|CapExec|CapStatus)
			_, _ = conn.Write(buildFrame(t, TypeServerHello, fr.RequestID, hello))
			fr, err = readFrame(r)
			want := TypeSessionOpen
			if attempt > 0 {
				want = TypeSessionResume
			}
			if err != nil || fr.Type != want ||
				(attempt > 0 && !bytes.Equal(fr.Payload, credential[:])) {
				conn.Close()
				done <- fmt.Errorf("session negotiation, attempt %d", attempt)
				return
			}
			if attempt == 2 {
				p := make([]byte, 8)
				binary.LittleEndian.PutUint32(p, ErrSessionLost)
				_, _ = conn.Write(buildFrame(t, TypeError, fr.RequestID, p))
				// Session loss must NOT fall back to OPEN or replay START.
				_, err = readFrame(r)
				conn.Close()
				if err != io.EOF {
					done <- errors.New("client sent a request after session loss")
					return
				}
				continue
			}
			_, _ = conn.Write(buildFrame(t, TypeSessionReady, fr.RequestID, credential[:]))
			fr, err = readFrame(r)
			if err != nil {
				conn.Close()
				done <- err
				return
			}
			if attempt == 0 {
				if fr.Type != TypeExecStart {
					conn.Close()
					done <- errors.New("expected the single START")
					return
				}
				// Accepted by the daemon, but reply lost with the transport.
				conn.Close()
			} else {
				if fr.Type != TypeStatusRequest {
					conn.Close()
					done <- errors.New("ambiguous START replayed on resume")
					return
				}
				_, _ = conn.Write(buildFrame(t, TypeStatusReply, fr.RequestID, nil))
				conn.Close()
			}
		}
		done <- nil
	}()
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	session := &Session{}
	c, _, err := DialSession(ctx, path, nil, session)
	if err != nil {
		t.Fatal(err)
	}
	_, err = c.Request(ctx, TypeExecStart, []byte("ambiguous"))
	if err == nil {
		t.Fatal("lost START reply reported success")
	}
	_ = c.Close()
	c, _, err = DialSession(ctx, path, nil, session)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := c.Request(ctx, TypeStatusRequest, nil); err != nil {
		t.Fatal(err)
	}
	_ = c.Close()
	_, _, err = DialSession(ctx, path, nil, session)
	var lost *SessionLostError
	if !errors.As(err, &lost) {
		t.Fatalf("want logical session loss, got %v", err)
	}
	if got := fmt.Sprintf("%v %#v", session, session); got !=
		"[HC2 session credential redacted] [HC2 session credential redacted]" {
		t.Fatal("resume credential leaked by formatting")
	}
	if err := <-done; err != nil {
		t.Fatal(err)
	}
}

func TestSessionNeverDowngradesToLegacy(t *testing.T) {
	path := filepath.Join(t.TempDir(), "hc2.sock")
	ln, err := net.Listen("unix", path)
	if err != nil {
		t.Fatal(err)
	}
	defer ln.Close()
	done := make(chan error, 1)
	go func() {
		conn, err := ln.Accept()
		if err != nil {
			done <- err
			return
		}
		defer conn.Close()
		r := bufio.NewReader(conn)
		fr, err := readFrame(r)
		if err != nil {
			done <- err
			return
		}
		_, _ = conn.Write(buildFrame(t, TypeServerHello, fr.RequestID, make([]byte, 14)))
		_, err = readFrame(r)
		if err != io.EOF {
			done <- errors.New("resumed session downgraded to legacy")
		} else {
			done <- nil
		}
	}()
	session := &Session{valid: true}
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	_, _, err = DialSession(ctx, path, nil, session)
	var lost *SessionLostError
	if !errors.As(err, &lost) {
		t.Fatalf("want session loss, got %v", err)
	}
	if err := <-done; err != nil {
		t.Fatal(err)
	}
}
