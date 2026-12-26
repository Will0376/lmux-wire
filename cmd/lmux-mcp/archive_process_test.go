package main

import (
	"bytes"
	"context"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"lmux/internal/mcpapp"
)

func TestMCPProcessRuntimeArchive(t *testing.T) {
	if os.Getenv("LMUX_MCP_IT") == "" {
		t.Skip("set LMUX_MCP_IT=1")
	}
	root, dir := repoRoot(t), t.TempDir()
	base, control := filepath.Join(dir, "runtime"), filepath.Join(dir, "absent-control")
	// This test needs no daemon: startup/command_list are available offline.
	live := launchMCP(t, root, control, base)
	journal := filepath.Join(live.dir, "current", "session.log")
	before, err := os.ReadFile(journal)
	if err != nil {
		t.Fatal(err)
	}
	originals := map[string]os.FileInfo{}
	for i := 0; i < mcpapp.MaxRuntimeInstances-1; i++ {
		m := mcpapp.NewManager(base)
		if _, err := m.Start(); err != nil {
			t.Fatal(err)
		}
		st, err := os.Stat(m.InstanceDir)
		m.Close()
		if err != nil {
			t.Fatal(err)
		}
		originals[m.InstanceID] = st
	}
	next := launchMCP(t, root, control, base)
	callTool(t, live.session, "command_list", map[string]any{})
	callTool(t, next.session, "command_list", map[string]any{})
	archived, err := filepath.Glob(filepath.Join(base, "archive", "*", "*"))
	if err != nil || len(archived) != mcpapp.MaxRuntimeInstances-1 {
		t.Fatalf("archive size %d: %v", len(archived), err)
	}
	for _, path := range archived {
		st, err := os.Stat(path)
		if err != nil || !os.SameFile(originals[filepath.Base(path)], st) {
			t.Fatal("history was not renamed intact", path, err)
		}
		if data, err := os.ReadFile(filepath.Join(path, "current", "session.log")); err != nil || !bytes.Contains(data, []byte("SESSION_OPEN")) {
			t.Fatal("archived journal lost", path, err)
		}
	}
	after, err := os.ReadFile(journal)
	if err != nil || !bytes.Equal(before, after) {
		t.Fatal("live journal damaged", err)
	}
	next.stop(t, 0)
	repeat := launchMCP(t, root, control, base)
	callTool(t, repeat.session, "command_list", map[string]any{})
	again, err := filepath.Glob(filepath.Join(base, "archive", "*", "*"))
	if err != nil || strings.Join(again, "\n") != strings.Join(archived, "\n") {
		t.Fatal("repeat changed archive", err)
	}
	entries, err := os.ReadDir(filepath.Join(base, "instances"))
	if err != nil || len(entries) != 3 {
		t.Fatal("archive counted against quota", err)
	}
	live.stop(t, 0)
	repeat.stop(t, 0)
}

func TestMCPProcessArchiveHostileRuntime(t *testing.T) {
	if os.Getenv("LMUX_MCP_IT") == "" {
		t.Skip("set LMUX_MCP_IT=1")
	}
	for _, kind := range []string{"instance", "instance-lock", "archive"} {
		t.Run(kind, func(t *testing.T) {
			root, dir := repoRoot(t), t.TempDir()
			base, outside := filepath.Join(dir, "runtime"), filepath.Join(dir, "outside")
			if err := os.Mkdir(outside, 0700); err != nil {
				t.Fatal(err)
			}
			marker := filepath.Join(outside, "keep")
			if err := os.WriteFile(marker, []byte("untouched"), 0600); err != nil {
				t.Fatal(err)
			}
			for i := 0; i < mcpapp.MaxRuntimeInstances; i++ {
				path := filepath.Join(base, "instances", fmt.Sprintf("%032x", i))
				if err := os.MkdirAll(path, 0700); err != nil {
					t.Fatal(err)
				}
				if i == 0 && kind == "instance" {
					if err := os.Remove(path); err != nil {
						t.Fatal(err)
					}
					if err := os.Symlink(outside, path); err != nil {
						t.Fatal(err)
					}
				} else if i == 0 && kind == "instance-lock" {
					if err := os.Symlink(marker, filepath.Join(path, "instance.lock")); err != nil {
						t.Fatal(err)
					}
				} else if err := os.WriteFile(filepath.Join(path, "instance.lock"), nil, 0600); err != nil {
					t.Fatal(err)
				}
			}
			if kind == "archive" {
				if err := os.Symlink(outside, filepath.Join(base, "archive")); err != nil {
					t.Fatal(err)
				}
			}
			binary := os.Getenv("LMUX_MCP_IT_BINARY")
			if binary == "" {
				binary = filepath.Join(root, "build/host/lmux-mcp")
			}
			ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
			defer cancel()
			cmd := exec.CommandContext(ctx, binary, "--runtime-dir", base, "--control", filepath.Join(dir, "absent-control"))
			var stdout, stderr bytes.Buffer
			cmd.Stdout, cmd.Stderr = &stdout, &stderr
			if err := cmd.Run(); err == nil || ctx.Err() != nil {
				t.Fatalf("unsafe startup outcome: %v %v", err, ctx.Err())
			}
			if stdout.Len() != 0 || !strings.Contains(stderr.String(), "runtime archival") || !strings.Contains(stderr.String(), "manual inspection required") {
				t.Fatalf("unexpected diagnostics: stdout=%q stderr=%q", stdout.String(), stderr.String())
			}
			if data, err := os.ReadFile(marker); err != nil || string(data) != "untouched" {
				t.Fatal("foreign state damaged", err)
			}
		})
	}
}
