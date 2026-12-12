package hc2

import (
	"bufio"
	"bytes"
	"context"
	"encoding/binary"
	"errors"
	"fmt"
	"net"
	"path/filepath"
	"testing"
	"time"
)

func TestOperatorCodecBounds(t *testing.T) {
	binaryData := []byte{0, 0xff, 3, 0, 'X'}
	p, err := OperatorMutationPayload(9, TypeExecStdinData, binaryData)
	if err != nil || len(p) != 21 || binary.LittleEndian.Uint64(p) != 9 ||
		binary.LittleEndian.Uint16(p[8:]) != TypeExecStdinData ||
		!bytes.Equal(p[10:16], make([]byte, 6)) || !bytes.Equal(p[16:], binaryData) {
		t.Fatalf("bad envelope: %x %v", p, err)
	}
	for _, typ := range []uint16{TypeStatusRequest, TypeOperatorMutation, TypeExecStatus, 0xffff} {
		if _, err := OperatorMutationPayload(1, typ, nil); err == nil {
			t.Fatalf("non-mutation %d accepted", typ)
		}
	}
	if _, err := OperatorMutationPayload(0, TypeExecStart, nil); err == nil {
		t.Fatal("zero generation")
	}
	if _, err := OperatorMutationPayload(1, TypeExecStdinData, make([]byte, MaxPayload-15)); err == nil {
		t.Fatal("oversized envelope")
	}
	for _, p := range [][]byte{nil, make([]byte, 47), make([]byte, 48), make([]byte, 49)} {
		if _, err := DecodeOperatorState(p); err == nil {
			t.Fatal("malformed state accepted")
		}
	}
	c := &Client{}
	if _, err := c.AcquireOperator(context.Background()); err == nil {
		t.Fatal("capability fallback")
	}
}

func TestOperatorExplicitAcquireAndFencedConnectionSurvives(t *testing.T) {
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
		_ = conn.SetDeadline(time.Now().Add(5 * time.Second))
		r := bufio.NewReader(conn)
		read := func(want uint16) (Frame, error) {
			fr, err := readFrame(r)
			if err == nil && fr.Type != want {
				err = fmt.Errorf("got %d want %d (implicit acquire/replay?)", fr.Type, want)
			}
			return fr, err
		}
		fr, err := read(TypeClientHello)
		if err != nil {
			done <- err
			return
		}
		hello := make([]byte, 14)
		binary.LittleEndian.PutUint32(hello, CapSessions|CapOperator|CapExec)
		_, _ = conn.Write(buildFrame(t, TypeServerHello, fr.RequestID, hello))
		fr, err = read(TypeSessionOpen)
		if err != nil {
			done <- err
			return
		}
		_, _ = conn.Write(buildFrame(t, TypeSessionReady, fr.RequestID, make([]byte, 56)))
		fr, err = read(TypeOperatorAcquire)
		if err != nil {
			done <- err
			return
		}
		state := make([]byte, 48)
		binary.LittleEndian.PutUint16(state, 1)
		state[2], state[3] = OperatorOwned, OperatorOwner
		binary.LittleEndian.PutUint64(state[8:], 9)
		binary.LittleEndian.PutUint64(state[16:], 9)
		_, _ = conn.Write(buildFrame(t, TypeOperatorState, fr.RequestID, state))
		fr, err = read(TypeOperatorMutation)
		want, _ := OperatorMutationPayload(9, TypeExecStdinData, []byte{0, 0xff, 3})
		if err != nil || !bytes.Equal(fr.Payload, want) {
			done <- fmt.Errorf("mutation generation/bytes: %v", err)
			return
		}
		fenced := make([]byte, 8)
		binary.LittleEndian.PutUint32(fenced, ErrFenced)
		_, _ = conn.Write(buildFrame(t, TypeError, fr.RequestID, fenced))
		fr, err = read(TypeOperatorStatus)
		if err != nil {
			done <- err
			return
		}
		state[3] = OperatorFenced
		binary.LittleEndian.PutUint64(state[8:], 10)
		binary.LittleEndian.PutUint64(state[16:], 0)
		_, _ = conn.Write(buildFrame(t, TypeOperatorState, fr.RequestID, state))
		fr, err = read(TypeOperatorRelease)
		if err != nil || len(fr.Payload) != 8 || binary.LittleEndian.Uint64(fr.Payload) != 9 {
			done <- fmt.Errorf("release silently replaced generation: %v", err)
			return
		}
		_, _ = conn.Write(buildFrame(t, TypeError, fr.RequestID, fenced))
		done <- nil
	}()
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	c, _, err := DialSession(ctx, path, nil, &Session{})
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	state, err := c.AcquireOperator(ctx)
	if err != nil || state.LeaseGeneration != 9 {
		t.Fatalf("acquire: %+v %v", state, err)
	}
	_, err = c.OperatorMutation(ctx, 9, TypeExecStdinData, []byte{0, 0xff, 3})
	var fenced *Error
	if !errors.As(err, &fenced) || fenced.Code != ErrFenced {
		t.Fatalf("fenced: %v", err)
	}
	if closed, _ := c.Closed(); closed {
		t.Fatal("ordinary denied mutation closed connection")
	}
	state, err = c.OperatorStatus(ctx)
	if err != nil || state.SessionState != OperatorFenced || state.LeaseGeneration != 0 {
		t.Fatalf("status after fence: %+v %v", state, err)
	}
	_, err = c.ReleaseOperator(ctx, 9)
	if !errors.As(err, &fenced) || fenced.Code != ErrFenced {
		t.Fatalf("stale release: %v", err)
	}
	if err := <-done; err != nil {
		t.Fatal(err)
	}
}
