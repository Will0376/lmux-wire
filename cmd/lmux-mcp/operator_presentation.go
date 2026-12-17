package main

import (
	"context"
	"errors"
	"fmt"
	"strconv"
	"time"

	"lmux/internal/hc2"
)

// A diagnostic escalation threshold, not a release timeout or a retry budget.
// The existing safe maintenance loop remains responsible for relinquishment.
const operatorRetirementWarning = 5 * time.Second

type operatorReleaseDiagnostic struct {
	generation uint64
	state      string
	blockers   uint32
	since      time.Time
	raw        string
}

type operatorReleaseDeferred struct{ cause error }

func (e *operatorReleaseDeferred) Error() string { return e.cause.Error() }
func (e *operatorReleaseDeferred) Unwrap() error { return e.cause }

func (a *app) recordOperatorRelease(gen uint64, state string, blockers uint32, raw string) time.Duration {
	a.mu.Lock()
	defer a.mu.Unlock()
	d := &a.operatorRelease
	if d.generation != gen {
		*d = operatorReleaseDiagnostic{generation: gen}
	}
	if state == "deferred" && d.since.IsZero() {
		d.since = time.Now()
	}
	d.state, d.blockers, d.raw = state, blockers, raw
	if state == "released" {
		d.since = time.Time{}
	}
	if !d.since.IsZero() {
		return time.Since(d.since)
	}
	return 0
}

func (a *app) presentOperatorRelease(out any, err error) {
	result, ok := out.(map[string]any)
	if !ok {
		return
	}
	if err == nil {
		result["operator_release"] = "released"
		return
	}
	var deferred *operatorReleaseDeferred
	if errors.As(err, &deferred) {
		result["operator_release"] = "deferred"
		result["operator_release_reason"] = "RETIRING"
		result["operator_release_message"] = "The tool operation completed. Operator lease release is deferred until the control stream retires. No action or force unlock is required for this transient state; inspect lmux_status if it persists."
		return
	}
	result["operator_release"] = "error"
	result["operator_release_error"] = err.Error()
	a.mu.Lock()
	result["operator_release_blockers"] = a.operatorRelease.blockers
	a.mu.Unlock()
}

func (a *app) statusWithOperator(st hc2.Status, c controlClient, caps uint32) any {
	// Preserve every existing status field; the MCP tool has an open object
	// response, with no fixed output schema or in-tree consumer parsing this
	// formerly optional string. No HC2 status/ERROR schema is changed.
	out := struct {
		hc2.Status
		OperatorLease map[string]any `json:"operator_lease"`
	}{Status: st}
	if caps&hc2.CapOperator == 0 {
		out.OperatorLease = map[string]any{"supported": false}
		return out
	}
	ctx, cancel := context.WithTimeout(context.Background(), time.Second)
	defer cancel()
	current, err := c.OperatorStatus(ctx)
	if err != nil {
		out.OperatorLease = map[string]any{"supported": true, "error": err.Error()}
		return out
	}
	a.mu.Lock()
	d := a.operatorRelease
	pending := a.hc == c && !a.closing && a.leaseGeneration != 0
	a.mu.Unlock()
	age := time.Duration(0)
	if !d.since.IsZero() {
		age = time.Since(d.since)
		if age >= operatorRetirementWarning && d.state == "deferred" {
			d.state = "error"
			d.raw = fmt.Sprintf("RETIRING unresolved for %s; inspect operator diagnostics; do not force unlock automatically: %s", age.Round(time.Millisecond), d.raw)
		}
	}
	states := []string{"FREE", "OWNED", "YIELD_PENDING", "RECOVERY_REQUIRED"}
	out.OperatorLease = map[string]any{
		"supported": true, "state": states[current.State],
		"session_state": current.SessionState, "blockers": current.Blockers,
		"lease_generation":   strconv.FormatUint(current.LeaseGeneration, 10),
		"release_generation": strconv.FormatUint(d.generation, 10),
		"last_release":       d.state, "release_blockers": d.blockers,
		"pending_ms": age.Milliseconds(), "raw_diagnostic": d.raw,
		"safe_retry_scheduled": pending,
	}
	return out
}
