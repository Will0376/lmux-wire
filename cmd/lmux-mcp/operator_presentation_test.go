package main

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"strings"
	"testing"
	"time"

	"lmux/internal/hc2"
)

type diagnosticClient struct {
	mcpFakeHC2
	state   hc2.OperatorState
	failure error
}

func (c *diagnosticClient) OperatorStatus(context.Context) (hc2.OperatorState, error) {
	return c.state, nil
}
func (c *diagnosticClient) ReleaseOperator(context.Context, uint64) (hc2.OperatorState, error) {
	if c.failure == nil {
		c.state = hc2.OperatorState{State: hc2.OperatorFree, Generation: 2}
	}
	return c.state, c.failure
}

func TestOperatorReleasePresentation(t *testing.T) {
	for _, mask := range []uint32{0, hc2.BlockRetiring, hc2.BlockGuard, hc2.BlockControl,
		hc2.BlockQueued, hc2.BlockPin, hc2.BlockExhausted, hc2.BlockRetiring | hc2.BlockControl, 1 << 20} {
		t.Run(fmt.Sprintf("mask=%x", mask), func(t *testing.T) {
			a := testApp(t)
			c := &diagnosticClient{state: hc2.OperatorState{
				State: hc2.OperatorOwned, SessionState: hc2.OperatorOwner,
				LeaseGeneration: 1, Generation: 1, Blockers: mask,
			}}
			if mask != 0 {
				c.failure = &hc2.Error{Code: hc2.ErrBusy, Message: fmt.Sprintf("operator denied code=6 blockers=0x%x", mask)}
			}
			a.hc, a.leaseGeneration = c, 1
			err := a.releaseOperator(c)
			out := map[string]any{"released": true}
			a.presentOperatorRelease(out, err)
			want := "error"
			if mask == 0 {
				want = "released"
			} else if mask == hc2.BlockRetiring {
				want = "deferred"
			}
			if out["operator_release"] != want || out["released"] != true {
				t.Fatal(out)
			}
			if want == "deferred" && (out["operator_release_reason"] != "RETIRING" ||
				strings.Contains(fmt.Sprint(out), "BUSY:") || a.leaseGeneration != 1) {
				t.Fatal("unsafe/transient presentation", out)
			}
			if want == "error" && !strings.Contains(fmt.Sprint(out["operator_release_error"]), "hc2 error 6") {
				t.Fatal("raw failure hidden", out)
			}
		})
	}
}

func TestOperatorRetiringMustRemainDiagnosticOnUncertainty(t *testing.T) {
	for _, condition := range []string{"unexpected-code", "unexpected-message", "recovery", "flags", "fenced", "closing", "prolonged"} {
		t.Run(condition, func(t *testing.T) {
			a := testApp(t)
			c := &diagnosticClient{state: hc2.OperatorState{State: hc2.OperatorOwned,
				SessionState: hc2.OperatorOwner, Generation: 1, LeaseGeneration: 1, Blockers: hc2.BlockRetiring},
				failure: &hc2.Error{Code: hc2.ErrBusy, Message: "operator denied code=6 blockers=0x4"}}
			a.hc, a.leaseGeneration = c, 1
			switch condition {
			case "unexpected-code":
				c.failure = &hc2.Error{Code: hc2.ErrFenced, Message: "operator denied code=6 blockers=0x4"}
			case "unexpected-message":
				c.failure = &hc2.Error{Code: hc2.ErrBusy, Message: "unrecognized denial"}
			case "recovery":
				c.state.State = hc2.OperatorRecoveryRequired
			case "flags":
				c.state.Flags = 1
			case "fenced":
				c.state.SessionState = hc2.OperatorFenced
			case "closing":
				a.closing = true
			case "prolonged":
				a.operatorRelease = operatorReleaseDiagnostic{generation: 1, state: "deferred", since: time.Now().Add(-operatorRetirementWarning)}
			}
			err := a.releaseOperator(c)
			var deferred *operatorReleaseDeferred
			if err == nil || errors.As(err, &deferred) {
				t.Fatal("uncertainty hidden as benign retirement", err)
			}
			if condition == "prolonged" && !strings.Contains(err.Error(), "unresolved") {
				t.Fatal(err)
			}
		})
	}
}

func TestCommandReleaseFailurePreservesToken(t *testing.T) {
	a := testApp(t)
	c := &releaseFailureClient{}
	a.hc, a.leaseGeneration = c, 1
	cmd, err := a.session.NewCommand([]string{"/bin/uname", "-a"}, "", 7, 7, "oneshot")
	if err != nil {
		t.Fatal(err)
	}
	a.execRefs[7] = cmd.Token
	out, err := a.callTool(context.Background(), "command_release", []byte(fmt.Sprintf(`{"command_token":%q}`, cmd.Token)))
	if err == nil || out != nil {
		t.Fatal("false released:true", out, err)
	}
	if _, ok := a.session.Command(cmd.Token); !ok || a.execRefs[7] != cmd.Token {
		t.Fatal("failed RELEASE discarded cleanup identity")
	}
}

func TestOperatorStatusExposesProlongedRetirementWithoutLosingU64(t *testing.T) {
	a := testApp(t)
	c := &diagnosticClient{state: hc2.OperatorState{State: hc2.OperatorOwned,
		SessionState: hc2.OperatorOwner, Generation: 1, LeaseGeneration: 1, Blockers: hc2.BlockRetiring}}
	a.hc, a.leaseGeneration = c, 1
	a.operatorRelease = operatorReleaseDiagnostic{
		generation: 1, state: "deferred", blockers: hc2.BlockRetiring,
		since: time.Now().Add(-operatorRetirementWarning), raw: "hc2 error 6: operator denied code=6 blockers=0x4",
	}
	p, err := json.Marshal(a.statusWithOperator(hc2.Status{CarrierRX: ^uint64(0)}, c, hc2.CapOperator))
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(string(p), `"carrier_rx_bytes":18446744073709551615`) {
		t.Fatal("status serialization rounded an existing u64 field", string(p))
	}
	var result map[string]any
	if err := json.Unmarshal(p, &result); err != nil {
		t.Fatal(err)
	}
	lease := result["operator_lease"].(map[string]any)
	if lease["last_release"] != "error" || lease["state"] != "OWNED" ||
		lease["safe_retry_scheduled"] != true ||
		!strings.Contains(lease["raw_diagnostic"].(string), "unresolved") {
		t.Fatal("prolonged retirement hidden", lease)
	}
}

type releaseFailureClient struct{ mcpFakeHC2 }

func (c *releaseFailureClient) OperatorMutation(context.Context, uint64, uint16, []byte) (hc2.Frame, error) {
	return hc2.Frame{}, &hc2.Error{Code: hc2.ErrBusy, Message: "release denied"}
}
