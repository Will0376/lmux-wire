package main

import (
	"context"
	"encoding/binary"
	"testing"

	"lmux/internal/hc2"
)

type generationClient struct {
	mcpFakeHC2
	token    [16]byte
	seen     uint64
	accepted int
}

func (c *generationClient) Request(ctx context.Context, typ uint16, p []byte) (hc2.Frame, error) {
	if typ == hc2.TypeDebugStatus || typ == hc2.TypeDebugQuarantine {
		state := make([]byte, 64)
		binary.LittleEndian.PutUint16(state, 1)
		state[2], state[3] = hc2.DebugActive, hc2.ExecDebug
		binary.LittleEndian.PutUint64(state[8:], 7)
		copy(state[40:], c.token[:])
		state[60] = 1 // force races immediately after this observation
		return hc2.Frame{Type: hc2.TypeDebugState, Payload: state}, nil
	}
	return c.mcpFakeHC2.Request(ctx, typ, p)
}
func (c *generationClient) OperatorMutation(ctx context.Context, gen uint64, typ uint16, p []byte) (hc2.Frame, error) {
	c.seen = gen
	if gen == 7 {
		return hc2.Frame{}, &hc2.Error{Code: hc2.ErrFenced, Message: "forced"}
	}
	c.accepted++
	return hc2.Frame{}, nil
}

func TestRSPAuthorityNeverBorrowsAppsNewGeneration(t *testing.T) {
	var token [16]byte
	token[0] = 1
	c := &generationClient{token: token}
	a := testApp(t)
	a.hc = c
	a.caps = hc2.CapClassifiedExec
	a.leaseGeneration = 99
	d := &debugAuthority{a: a, token: token, gen: 7, started: true}
	p, _ := hc2.StdinPayload(1, []byte("$c#63"))
	if _, err := d.Request(context.Background(), hc2.TypeExecStdinData, p); err == nil {
		t.Fatal("old debug context accepted new generation")
	}
	if c.seen != 7 || c.accepted != 0 {
		t.Fatal("generation laundering", c.seen, c.accepted)
	}
}
