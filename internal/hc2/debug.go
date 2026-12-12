package hc2

import (
	"context"
	"encoding/binary"
	"fmt"
)

const (
	CapClassifiedExec       uint32 = 1 << 7
	TypeExecStartClassified uint16 = 85
	TypeDebugStatus         uint16 = 86
	TypeDebugState          uint16 = 87
	TypeDebugQuarantine     uint16 = 88
	TypeDebugCleanup        uint16 = 89
	ExecOrdinary            byte   = 1
	ExecDebug               byte   = 2
	DebugStarting           byte   = 1
	DebugActive             byte   = 2
	DebugCleanupPending     byte   = 3
	DebugQuarantined        byte   = 4
	DebugResolved           byte   = 5
	DebugReasonFenced       uint32 = 1
	DebugReasonAmbiguous    uint32 = 2
	DebugReasonBridge       uint32 = 4
	DebugReasonRemoteLost   uint32 = 8
	DebugReasonOwnerGone    uint32 = 16
)

type DebugResource struct {
	State            byte
	Class            byte
	Reason           uint32
	Generation       uint64
	Ref              uint64
	ExecID           uint64
	Incarnation      uint64
	Token            [16]byte
	Terminal         bool
	AuthorityValid   bool
	YieldPending     bool // local observation, not an authority credential
	RecoveryRequired bool // global recovery gates new MI, not proven owner cleanup
}

func ClassifiedStartPayload(class byte, token [16]byte, start []byte) ([]byte, error) {
	if (class != ExecOrdinary && class != ExecDebug) || (class == ExecDebug) == (token == [16]byte{}) || len(start) > MaxPayload-40 {
		return nil, fmt.Errorf("invalid classified EXEC START")
	}
	p := make([]byte, 24+len(start))
	binary.LittleEndian.PutUint16(p, 1)
	p[2] = class
	copy(p[8:24], token[:])
	copy(p[24:], start)
	return p, nil
}

func DecodeDebugResource(p []byte) (DebugResource, error) {
	if len(p) != 64 || binary.LittleEndian.Uint16(p) != 1 || p[2] < DebugStarting || p[2] > DebugResolved || p[3] != ExecDebug ||
		binary.LittleEndian.Uint32(p[56:]) > 1 || binary.LittleEndian.Uint32(p[60:]) > 1 {
		return DebugResource{}, fmt.Errorf("invalid debug resource state")
	}
	r := DebugResource{State: p[2], Class: p[3], Reason: binary.LittleEndian.Uint32(p[4:]), Generation: binary.LittleEndian.Uint64(p[8:]),
		Ref: binary.LittleEndian.Uint64(p[16:]), ExecID: binary.LittleEndian.Uint64(p[24:]), Incarnation: binary.LittleEndian.Uint64(p[32:]),
		Terminal: p[56] != 0, AuthorityValid: p[60] != 0}
	copy(r.Token[:], p[40:56])
	return r, nil
}

func (c *Client) DebugStatus(ctx context.Context, token [16]byte) (DebugResource, error) {
	if c.caps&CapClassifiedExec == 0 || !c.sessionBound {
		return DebugResource{}, fmt.Errorf("classified EXEC/session capability required")
	}
	fr, err := c.Request(ctx, TypeDebugStatus, token[:])
	if err != nil {
		return DebugResource{}, err
	}
	if fr.Type != TypeDebugState {
		return DebugResource{}, fmt.Errorf("unexpected debug response")
	}
	return DecodeDebugResource(fr.Payload)
}

func DebugQuarantinePayload(token [16]byte, generation uint64, reason uint32) []byte {
	p := make([]byte, 28)
	copy(p, token[:])
	binary.LittleEndian.PutUint64(p[16:], generation)
	binary.LittleEndian.PutUint32(p[24:], reason)
	return p
}
