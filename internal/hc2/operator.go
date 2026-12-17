package hc2

import (
	"context"
	"encoding/binary"
	"fmt"
)

const (
	CapOperator uint32 = 1 << 6
	ErrFenced   uint32 = 14

	TypeOperatorStatus   uint16 = 80
	TypeOperatorAcquire  uint16 = 81
	TypeOperatorRelease  uint16 = 82
	TypeOperatorState    uint16 = 83
	TypeOperatorMutation uint16 = 84

	OperatorFree             byte = 0
	OperatorOwned            byte = 1
	OperatorYieldPending     byte = 2
	OperatorRecoveryRequired byte = 3

	OperatorStandby byte = 0
	OperatorWaiting byte = 1
	OperatorOwner   byte = 2
	OperatorFenced  byte = 3

	BlockGuard            uint32 = 1 << 0
	BlockControl          uint32 = 1 << 1
	BlockRetiring         uint32 = 1 << 2
	BlockQueued           uint32 = 1 << 3
	BlockStdin            uint32 = 1 << 4
	BlockUnclassifiedExec uint32 = 1 << 5
	BlockPin              uint32 = 1 << 6
	BlockExhausted        uint32 = 1 << 7

	ExecFlagStdinFenced      uint32 = 16
	ExecFlagStdinFailed      uint32 = 32
	ExecFlagControlAmbiguous uint32 = 64
	ExecFlagRecoveryRequired uint32 = 128
)

// OperatorState is daemon-scoped diagnostic state, never a resume credential.
// Only LeaseGeneration authorizes a mutation; a queued ticket is not a lease.
type OperatorState struct {
	State           byte
	SessionState    byte
	Blockers        uint32
	Generation      uint64
	LeaseGeneration uint64
	OwnerSession    uint64
	Position        uint32
	Waiters         uint32
	AdmissionGuards uint32
	Flags           uint32
}

func DecodeOperatorState(p []byte) (OperatorState, error) {
	if len(p) != 48 || binary.LittleEndian.Uint16(p) != 1 ||
		p[2] > OperatorRecoveryRequired || p[3] > OperatorFenced {
		return OperatorState{}, fmt.Errorf("bad HC2 operator state")
	}
	return OperatorState{
		State: p[2], SessionState: p[3], Blockers: binary.LittleEndian.Uint32(p[4:]),
		Generation: binary.LittleEndian.Uint64(p[8:]), LeaseGeneration: binary.LittleEndian.Uint64(p[16:]),
		OwnerSession: binary.LittleEndian.Uint64(p[24:]), Position: binary.LittleEndian.Uint32(p[32:]),
		Waiters: binary.LittleEndian.Uint32(p[36:]), AdmissionGuards: binary.LittleEndian.Uint32(p[40:]),
		Flags: binary.LittleEndian.Uint32(p[44:]),
	}, nil
}

func operatorMutationType(typ uint16) bool {
	switch typ {
	case TypeExecStart, TypeExecStartClassified, TypeDebugCleanup, TypeExecStdinData, TypeExecStdinClose, TypeExecSignal, TypeExecRelease,
		TypeFilePutStart, TypeFileGetStart, TypeFilePutStartIdempotent, TypeFileGetStartIdempotent, TypeFileCancel:
		return true
	default:
		return false
	}
}

func OperatorMutationPayload(generation uint64, typ uint16, payload []byte) ([]byte, error) {
	if generation == 0 || !operatorMutationType(typ) || len(payload) > MaxPayload-16 {
		return nil, fmt.Errorf("invalid HC2 operator mutation")
	}
	p := make([]byte, 16+len(payload))
	binary.LittleEndian.PutUint64(p, generation)
	binary.LittleEndian.PutUint16(p[8:], typ)
	copy(p[16:], payload)
	return p, nil
}

func (c *Client) operatorRequest(ctx context.Context, typ uint16, p []byte) (OperatorState, error) {
	if c.caps&CapOperator == 0 || (typ != TypeOperatorStatus && !c.sessionBound) {
		return OperatorState{}, fmt.Errorf("HC2 session/operator capability required")
	}
	fr, err := c.Request(ctx, typ, p)
	if err != nil {
		return OperatorState{}, err
	}
	if fr.Type != TypeOperatorState {
		return OperatorState{}, fmt.Errorf("unexpected HC2 operator response %d", fr.Type)
	}
	return DecodeOperatorState(fr.Payload)
}

func (c *Client) OperatorStatus(ctx context.Context) (OperatorState, error) {
	return c.operatorRequest(ctx, TypeOperatorStatus, nil)
}

// AcquireOperator explicitly opts this logical session into generation fencing.
// WAITING is a successful bounded FIFO admission, not authority to mutate.
func (c *Client) AcquireOperator(ctx context.Context) (OperatorState, error) {
	return c.operatorRequest(ctx, TypeOperatorAcquire, nil)
}

func (c *Client) ReleaseOperator(ctx context.Context, generation uint64) (OperatorState, error) {
	p := make([]byte, 8)
	binary.LittleEndian.PutUint64(p, generation)
	return c.operatorRequest(ctx, TypeOperatorRelease, p)
}

// OperatorMutation never acquires, renews or retries authority implicitly.
func (c *Client) OperatorMutation(ctx context.Context, generation uint64, typ uint16, payload []byte) (Frame, error) {
	return c.OperatorMutationRegistered(ctx, generation, typ, payload, nil)
}

// OperatorMutationRegistered binds a request-scoped local registrar to the
// correlated reply, before subsequent asynchronous events can be dispatched.
// It adds no wire field, authority or mutation retry.
func (c *Client) OperatorMutationRegistered(ctx context.Context, generation uint64, typ uint16, payload []byte, register func(Frame) error) (Frame, error) {
	if c.caps&CapOperator == 0 || !c.sessionBound {
		return Frame{}, fmt.Errorf("HC2 session/operator capability required")
	}
	p, err := OperatorMutationPayload(generation, typ, payload)
	if err != nil {
		return Frame{}, err
	}
	return c.request(ctx, TypeOperatorMutation, p, register)
}
