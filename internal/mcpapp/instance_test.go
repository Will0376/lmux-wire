package mcpapp

import (
	"fmt"
	"os"
	"path/filepath"
	"sync"
	"testing"

	"lmux/internal/hc2"
)

func TestConcurrentInstancesAndLiveness(t *testing.T) {
	base := t.TempDir()
	legacy, err := os.OpenFile(filepath.Join(base, "owner.lock"), os.O_CREATE|os.O_RDWR, 0600)
	if err != nil {
		t.Fatal(err)
	}
	defer legacy.Close()
	if err := tryLock(legacy); err != nil {
		t.Fatal(err)
	}
	var wg sync.WaitGroup
	managers := make([]*Manager, 8)
	errs := make(chan error, 8)
	for i := range managers {
		managers[i] = NewManager(base)
		wg.Add(1)
		go func(m *Manager) {
			defer wg.Done()
			_, err := m.Start()
			errs <- err
		}(managers[i])
	}
	wg.Wait()
	close(errs)
	for err := range errs {
		if err != nil {
			t.Fatal(err)
		}
	}
	ids := map[string]bool{}
	for _, m := range managers {
		defer m.Close()
		if ids[m.InstanceID] {
			t.Fatal("duplicate identity")
		}
		ids[m.InstanceID] = true
		lock, err := os.OpenFile(filepath.Join(m.InstanceDir, "instance.lock"), os.O_RDWR, 0)
		if err != nil {
			t.Fatal(err)
		}
		if tryLock(lock) == nil {
			t.Fatal("live instance not protected")
		}
		m.Close()
		if err := tryLock(lock); err != nil {
			t.Fatal("closed instance still locked", err)
		}
		lock.Close()
	}
}

func TestForeignCursorCannotCrossInstances(t *testing.T) {
	base := t.TempDir()
	a, b := NewManager(base), NewManager(base)
	sa, err := a.Start()
	if err != nil {
		t.Fatal(err)
	}
	defer a.Close()
	sb, err := b.Start()
	if err != nil {
		t.Fatal(err)
	}
	defer b.Close()
	c, err := sb.NewCommand([]string{"/bin/true"}, "", 1, 1, "")
	if err != nil {
		t.Fatal(err)
	}
	if sa.InitialCursor() == sb.InitialCursor() {
		t.Fatal("cursor namespaces collide")
	}
	if _, _, _, err := sb.Read(c.Token, sa.InitialCursor(), 1024, 10); err == nil || err.Error() != "INVALID_ARGUMENT" {
		t.Fatal("foreign cursor accepted", err)
	}
}

func TestRuntimeHostilePaths(t *testing.T) {
	for _, kind := range []string{"relative", "traversal", "base-symlink", "ancestor-symlink", "instances-symlink", "lock-symlink", "lock-hardlink", "public-base"} {
		t.Run(kind, func(t *testing.T) {
			dir := t.TempDir()
			base, outside := filepath.Join(dir, "base"), filepath.Join(dir, "outside")
			if err := os.Mkdir(outside, 0700); err != nil {
				t.Fatal(err)
			}
			marker := filepath.Join(outside, "keep")
			if err := os.WriteFile(marker, []byte("untouched"), 0600); err != nil {
				t.Fatal(err)
			}
			if err := os.Mkdir(base, 0700); err != nil {
				t.Fatal(err)
			}
			switch kind {
			case "relative":
				base = "relative"
			case "traversal":
				base += "/../other"
			case "base-symlink":
				os.Remove(base)
				os.Symlink(outside, base)
			case "ancestor-symlink":
				os.Remove(base)
				os.Symlink(outside, base)
				base += "/nested"
			case "instances-symlink":
				os.Symlink(outside, filepath.Join(base, "instances"))
			case "lock-symlink":
				os.Symlink(marker, filepath.Join(base, ".instances.lock"))
			case "lock-hardlink":
				os.Link(marker, filepath.Join(base, ".instances.lock"))
			case "public-base":
				os.Chmod(base, 0777)
			}
			m := NewManager(base)
			if _, err := m.Start(); err == nil {
				m.Close()
				t.Fatal("unsafe base accepted")
			}
			got, err := os.ReadFile(marker)
			if err != nil || string(got) != "untouched" {
				t.Fatal("foreign state damaged")
			}
		})
	}
}

func TestPinnedInstanceSurvivesParentReplacement(t *testing.T) {
	dir := t.TempDir()
	base := filepath.Join(dir, "base")
	m := NewManager(base)
	s, err := m.Start()
	if err != nil {
		t.Fatal(err)
	}
	defer m.Close()
	moved := filepath.Join(dir, "moved")
	if err := os.Rename(base, moved); err != nil {
		t.Fatal(err)
	}
	if err := os.Mkdir(base, 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(base, "keep"), []byte("foreign"), 0600); err != nil {
		t.Fatal(err)
	}
	s.Journal("PINNED", nil)
	data, err := os.ReadFile(filepath.Join(moved, "instances", m.InstanceID, "current", "session.log"))
	if err != nil || len(data) == 0 {
		t.Fatal("lost pinned journal", err)
	}
	m.Close()
	if data, err := os.ReadFile(filepath.Join(base, "keep")); err != nil || string(data) != "foreign" {
		t.Fatal("cleanup followed replaced base")
	}
}

func TestRuntimeRetentionBoundNeverDeletes(t *testing.T) {
	base := t.TempDir()
	instances := filepath.Join(base, "instances")
	if err := os.Mkdir(instances, 0700); err != nil {
		t.Fatal(err)
	}
	for i := 0; i < MaxRuntimeInstances; i++ {
		if err := os.Mkdir(filepath.Join(instances, fmt.Sprintf("history-%d", i)), 0700); err != nil {
			t.Fatal(err)
		}
	}
	m := NewManager(base)
	if _, err := m.Start(); err == nil {
		m.Close()
		t.Fatal("retention bound ignored")
	}
	entries, err := os.ReadDir(instances)
	if err != nil || len(entries) != MaxRuntimeInstances {
		t.Fatal("history removed")
	}
}

func TestConcurrentCommandObservation(t *testing.T) {
	m := NewManager(t.TempDir())
	s, err := m.Start()
	if err != nil {
		t.Fatal(err)
	}
	defer m.Close()
	s.MaxBytes = 4096
	c, err := s.NewCommand([]string{"/bin/cat"}, "", 1, 1, "")
	if err != nil {
		t.Fatal(err)
	}
	done := make(chan struct{})
	go func() {
		defer close(done)
		for i := 0; i < 100; i++ {
			_ = s.AppendOutput(c.Token, "stdout", []byte("bounded private output\n"))
			_ = s.UpdateState(c.Token, hc2.ExecState{State: 2})
		}
	}()
	for i := 0; i < 100; i++ {
		view, ok := s.Command(c.Token)
		if !ok {
			t.Fatal("missing command")
		}
		_ = CommandStatus(view)
		s.ListCommands(true, 128)
		_, _, _, _ = s.Read(c.Token, "", 1024, 10)
	}
	<-done
}
