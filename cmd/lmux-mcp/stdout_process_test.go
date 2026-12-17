package main

import (
	"bytes"
	"encoding/base64"
	"os"
	"os/exec"
	"path/filepath"
	"sync"
	"testing"

	"github.com/modelcontextprotocol/go-sdk/mcp"
)

func outputFixtureBytes(n int, salt byte) []byte {
	p := make([]byte, n)
	for i := range p {
		p[i] = byte(i*37) + salt // includes every byte, including NUL and invalid UTF-8
	}
	return p
}

func runOutputFixture() {
	var wg sync.WaitGroup
	wg.Add(1)
	go func() {
		defer wg.Done()
		if _, err := os.Stderr.Write(outputFixtureBytes(49157, 91)); err != nil {
			os.Exit(91)
		}
	}()
	if _, err := os.Stdout.Write(outputFixtureBytes(32769, 0)); err != nil {
		os.Exit(92)
	}
	wg.Wait()
	os.Exit(7)
}

func commandBytes(t *testing.T, s *mcp.ClientSession, token, cursor string) (stdout, stderr []byte) {
	t.Helper()
	for {
		read := callTool(t, s, "command_read", map[string]any{
			"command_token": token, "cursor": cursor, "max_bytes": 65536, "max_events": 256,
		})
		for _, raw := range read["items"].([]any) {
			ev := raw.(map[string]any)
			if ev["event"] != "output" {
				continue
			}
			var data []byte
			if encoded, ok := ev["base64"].(string); ok {
				var err error
				data, err = base64.StdEncoding.DecodeString(encoded)
				if err != nil {
					t.Fatal(err)
				}
			} else {
				data = []byte(ev["text"].(string))
			}
			if int(ev["bytes"].(float64)) != len(data) {
				t.Fatal("event length mismatch", ev)
			}
			switch ev["stream"] {
			case "stdout":
				stdout = append(stdout, data...)
			case "stderr":
				stderr = append(stderr, data...)
			default:
				t.Fatal("unknown stream", ev)
			}
		}
		if read["at_end"] == true {
			return
		}
		next := read["next_cursor"].(string)
		if next == cursor {
			t.Fatal("transcript cursor did not advance")
		}
		cursor = next
	}
}

func TestMCPStdoutProcesses(t *testing.T) {
	root, dir, control, _ := multiHost(t)
	a := launchMCP(t, root, control, filepath.Join(dir, "runtime"))
	b := launchMCP(t, root, control, filepath.Join(dir, "runtime"))
	legacy := filepath.Join(dir, "legacy")
	fixture, err := os.Executable()
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 8; i++ {
		p, foreign := a, b
		if i%2 != 0 {
			p, foreign = b, a
		}
		start := callTool(t, p.session, "command_start", map[string]any{"argv": []string{fixture, "--lmux-output-fixture"}})
		token := start["command_token"].(string)
		waitCommandDone(t, p.session, token)
		expectToolError(t, foreign.session, "command_read", map[string]any{"command_token": token}, "NOT_FOUND")
		stdout, stderr := commandBytes(t, p.session, token, start["initial_cursor"].(string))
		if !bytes.Equal(stdout, outputFixtureBytes(32769, 0)) || !bytes.Equal(stderr, outputFixtureBytes(49157, 91)) {
			t.Fatalf("binary output mismatch at reuse %d: stdout=%d stderr=%d", i, len(stdout), len(stderr))
		}
		status := callTool(t, p.session, "command_status", map[string]any{"command_token": token})
		if status["exit_code"] != float64(7) || status["output_done"] != true {
			t.Fatal(status)
		}
		callTool(t, p.session, "command_release", map[string]any{"command_token": token})
		waitReleaseFree(t, legacy)
	}
	// A live neighbour's event/ref remains independent of B's fast execution.
	cat := callTool(t, a.session, "command_start", map[string]any{"argv": []string{"/bin/cat"}})
	waitReleaseFree(t, legacy)
	uname := callTool(t, b.session, "command_start", map[string]any{"argv": []string{"/bin/uname", "-a"}})
	waitCommandDone(t, b.session, uname["command_token"].(string))
	got, errs := commandBytes(t, b.session, uname["command_token"].(string), uname["initial_cursor"].(string))
	want, err := exec.Command("/bin/uname", "-a").Output()
	if err != nil || !bytes.Equal(got, want) || len(errs) != 0 {
		t.Fatalf("exact uname stdout=%q stderr=%q want=%q err=%v", got, errs, want, err)
	}
	callTool(t, b.session, "command_release", map[string]any{"command_token": uname["command_token"]})
	waitReleaseFree(t, legacy)
	data := []byte{0, 1, 2, 255, 0, 'A', '\n'}
	callTool(t, a.session, "command_write_stdin", map[string]any{"command_token": cat["command_token"], "base64": base64.StdEncoding.EncodeToString(data)})
	callTool(t, a.session, "command_close_stdin", map[string]any{"command_token": cat["command_token"]})
	waitCommandDone(t, a.session, cat["command_token"].(string))
	got, errs = commandBytes(t, a.session, cat["command_token"].(string), cat["initial_cursor"].(string))
	if !bytes.Equal(got, data) || len(errs) != 0 {
		t.Fatalf("neighbour output mixed: %v %v", got, errs)
	}
	callTool(t, a.session, "command_release", map[string]any{"command_token": cat["command_token"]})
	waitReleaseFree(t, legacy)
}
