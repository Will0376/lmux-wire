package main

import (
	"context"
	"errors"
	"fmt"
	"sync"

	debugmgr "lmux/internal/debug"
	"lmux/internal/hc2"
)

type debugAuthority struct {
	a       *app
	token   [16]byte
	gen     uint64
	mu      sync.Mutex
	started bool
}

func (t operatorTransport) BindDebug(ctx context.Context, token [16]byte) (debugmgr.CriticalAuthority, error) {
	t.a.mu.Lock()
	gen, closing := t.a.leaseGeneration, t.a.closing
	t.a.mu.Unlock()
	if gen == 0 || closing {
		return nil, fmt.Errorf("FENCED: debug START admission required")
	}
	return &debugAuthority{a: t.a, token: token, gen: gen}, nil
}
func (d *debugAuthority) Generation() uint64 { return d.gen }

func (d *debugAuthority) client(ctx context.Context) (controlClient, uint32, error) {
	if err := d.a.ensureControl(ctx); err != nil {
		return nil, 0, err
	}
	d.a.mu.Lock()
	defer d.a.mu.Unlock()
	return d.a.hc, d.a.caps, nil
}

func (d *debugAuthority) resource(ctx context.Context) (hc2.DebugResource, controlClient, error) {
	var r hc2.DebugResource
	var c controlClient
	var err error
	for attempt := 0; attempt < 2; attempt++ {
		r, c, err = d.resourceOnce(ctx)
		if err == nil || ctx.Err() != nil {
			return r, c, err
		}
		var hcErr *hc2.Error
		var lost *hc2.SessionLostError
		if errors.As(err, &lost) || (errors.As(err, &hcErr) && hcErr.Code != hc2.ErrBusy) {
			break
		}
		// Only read-only observation may be retried after authenticated resume.
		// No START or RSP chunk is replayed by this path.
	}
	return r, c, err
}
func (d *debugAuthority) resourceOnce(ctx context.Context) (hc2.DebugResource, controlClient, error) {
	c, caps, err := d.client(ctx)
	if err != nil {
		return hc2.DebugResource{}, nil, err
	}
	if caps&hc2.CapClassifiedExec == 0 {
		return hc2.DebugResource{}, nil, fmt.Errorf("classified EXEC capability required")
	}
	fr, err := c.Request(ctx, hc2.TypeDebugStatus, d.token[:])
	if err != nil {
		return hc2.DebugResource{}, c, err
	}
	if fr.Type != hc2.TypeDebugState {
		return hc2.DebugResource{}, c, fmt.Errorf("bad debug state reply")
	}
	r, err := hc2.DecodeDebugResource(fr.Payload)
	if err == nil && (r.Token != d.token || r.Generation != d.gen) {
		err = &hc2.Error{Code: hc2.ErrFenced, Message: "FENCED: debug resource identity mismatch"}
	}
	return r, c, err
}

func (d *debugAuthority) Check(ctx context.Context, cleanup bool) (hc2.DebugResource, error) {
	r, c, err := d.resource(ctx)
	if err != nil {
		return r, err
	}
	if r.State == hc2.DebugResolved {
		return r, nil
	}
	if r.State == hc2.DebugQuarantined || !r.AuthorityValid {
		return r, &hc2.Error{Code: hc2.ErrFenced, Message: fmt.Sprintf("RECOVERY_REQUIRED: debug generation %d quarantined, reasons=0x%x", d.gen, r.Reason)}
	}
	if cleanup {
		fr, err := c.OperatorMutation(ctx, d.gen, hc2.TypeDebugCleanup, d.token[:])
		if err != nil {
			return r, err
		}
		return hc2.DecodeDebugResource(fr.Payload)
	}
	st, err := c.OperatorStatus(ctx)
	if err != nil {
		return r, err
	}
	if st.LeaseGeneration != d.gen {
		return r, &hc2.Error{Code: hc2.ErrFenced, Message: "FENCED: debug generation lost"}
	}
	r.YieldPending = st.State == hc2.OperatorYieldPending
	r.RecoveryRequired = st.State == hc2.OperatorRecoveryRequired
	return r, nil
}

func (d *debugAuthority) Request(ctx context.Context, typ uint16, p []byte) (hc2.Frame, error) {
	if typ == hc2.TypeExecStart {
		d.mu.Lock()
		if d.started {
			d.mu.Unlock()
			return hc2.Frame{}, fmt.Errorf("ambiguous debug START is never replayed")
		}
		d.started = true
		d.mu.Unlock()
		c, caps, err := d.client(ctx)
		if err != nil {
			return hc2.Frame{}, err
		}
		if caps&hc2.CapClassifiedExec == 0 {
			return hc2.Frame{}, fmt.Errorf("classified EXEC capability required")
		}
		payload, err := hc2.ClassifiedStartPayload(hc2.ExecDebug, d.token, p)
		if err != nil {
			return hc2.Frame{}, err
		}
		fr, err := c.OperatorMutation(ctx, d.gen, hc2.TypeExecStartClassified, payload)
		if err != nil {
			_ = d.Quarantine(ctx, hc2.DebugReasonAmbiguous)
		}
		return fr, err
	}
	r, c, err := d.resource(ctx)
	if err != nil {
		return hc2.Frame{}, err
	}
	if mutationType(typ) {
		if r.State == hc2.DebugQuarantined || r.State == hc2.DebugResolved || !r.AuthorityValid {
			return hc2.Frame{}, fmt.Errorf("FENCED: debug context quarantined/resolved")
		}
		fr, err := c.OperatorMutation(ctx, d.gen, typ, p)
		if err != nil {
			var reason uint32 = hc2.DebugReasonAmbiguous
			if e, ok := err.(*hc2.Error); ok && e.Code == hc2.ErrBusy {
				return fr, err
			}
			_ = d.Quarantine(ctx, reason)
		}
		return fr, err
	}
	return c.Request(ctx, typ, p)
}

func (d *debugAuthority) Quarantine(ctx context.Context, reason uint32) error {
	c, _, err := d.client(ctx)
	if err != nil {
		return err
	}
	_, err = c.Request(ctx, hc2.TypeDebugQuarantine, hc2.DebugQuarantinePayload(d.token, d.gen, reason))
	return err
}
