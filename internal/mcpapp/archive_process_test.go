package mcpapp

import (
	"bufio"
	"bytes"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

// Re-exec the test binary to exercise real process lifetime/flock behavior,
// without a daemon, external sockets or hardware.
func TestRuntimeArchiveHelper(t *testing.T) {
	base := os.Getenv("LMUX_ARCHIVE_TEST_BASE")
	if base == "" {
		return
	}
	m := NewManager(base)
	if _, err := m.Start(); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	fmt.Fprintln(os.Stdout, m.InstanceID)
	_, _ = io.Copy(io.Discard, os.Stdin)
	m.Close()
	os.Exit(0)
}

type archiveProcess struct {
	cmd    *exec.Cmd
	stdin  io.WriteCloser
	ready  chan string
	stderr bytes.Buffer
}

func startArchiveProcess(t *testing.T, base string) *archiveProcess {
	t.Helper()
	p := &archiveProcess{ready: make(chan string, 1)}
	p.cmd = exec.Command(os.Args[0], "-test.run=^TestRuntimeArchiveHelper$")
	p.cmd.Env = append(os.Environ(), "LMUX_ARCHIVE_TEST_BASE="+base)
	p.cmd.Stderr = &p.stderr
	var err error
	p.stdin, err = p.cmd.StdinPipe()
	if err != nil {
		t.Fatal(err)
	}
	out, err := p.cmd.StdoutPipe()
	if err != nil {
		t.Fatal(err)
	}
	if err = p.cmd.Start(); err != nil {
		t.Fatal(err)
	}
	go func() {
		s := bufio.NewScanner(out)
		s.Scan()
		p.ready <- s.Text()
	}()
	t.Cleanup(func() {
		p.stdin.Close()
		done := make(chan error, 1)
		go func() { done <- p.cmd.Wait() }()
		select {
		case err := <-done:
			if err != nil {
				t.Errorf("helper: %v: %s", err, p.stderr.String())
			}
		case <-time.After(5 * time.Second):
			p.cmd.Process.Kill()
			<-done
			t.Error("helper did not exit")
		}
	})
	return p
}

func (p *archiveProcess) instanceID(t *testing.T) string {
	t.Helper()
	select {
	case id := <-p.ready:
		if len(id) != 32 {
			t.Fatalf("helper failed to start: %q", id)
		}
		return id
	case <-time.After(5 * time.Second):
		t.Fatal("helper startup timed out")
		return ""
	}
}

func deadArchiveFixtures(t *testing.T, base string, n int) []string {
	t.Helper()
	instances := filepath.Join(base, "instances")
	if err := os.MkdirAll(instances, 0700); err != nil {
		t.Fatal(err)
	}
	var paths []string
	for i := 0; i < n; i++ {
		path := filepath.Join(instances, fmt.Sprintf("%032x", i))
		if err := os.Mkdir(path, 0700); err != nil {
			t.Fatal(err)
		}
		for name, data := range map[string]string{"instance.lock": "", "history": "history-" + filepath.Base(path)} {
			if err := os.WriteFile(filepath.Join(path, name), []byte(data), 0600); err != nil {
				t.Fatal(err)
			}
		}
		paths = append(paths, path)
	}
	return paths
}

func archivedInstances(t *testing.T, base string) []string {
	t.Helper()
	paths, err := filepath.Glob(filepath.Join(base, "archive", "*", "*"))
	if err != nil {
		t.Fatal(err)
	}
	return paths
}

func TestRuntimeArchiveFullWindowAndRepeat(t *testing.T) {
	base := t.TempDir()
	paths := deadArchiveFixtures(t, base, MaxRuntimeInstances)
	originals := map[string]os.FileInfo{}
	for _, path := range paths {
		st, err := os.Stat(path)
		if err != nil {
			t.Fatal(err)
		}
		originals[filepath.Base(path)] = st
	}
	legacy := filepath.Join(base, "sessions")
	if err := os.Mkdir(legacy, 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(legacy, "keep"), []byte("legacy"), 0600); err != nil {
		t.Fatal(err)
	}
	p := startArchiveProcess(t, base)
	id := p.instanceID(t)
	archived := archivedInstances(t, base)
	if len(archived) != MaxRuntimeInstances {
		t.Fatalf("archived %d instances", len(archived))
	}
	for _, path := range archived {
		st, err := os.Stat(path)
		if err != nil || !os.SameFile(originals[filepath.Base(path)], st) {
			t.Fatalf("not an inode-preserving rename: %s: %v", path, err)
		}
		data, err := os.ReadFile(filepath.Join(path, "history"))
		if err != nil || string(data) != "history-"+filepath.Base(path) {
			t.Fatalf("history damaged: %s: %v", path, err)
		}
		for _, dir := range []string{path, filepath.Dir(path), filepath.Dir(filepath.Dir(path))} {
			var st unix.Stat_t
			if err := unix.Lstat(dir, &st); err != nil || st.Mode&07777 != 0700 || st.Uid != uint32(os.Geteuid()) {
				t.Fatalf("unsafe archive permissions/owner: %s", dir)
			}
		}
	}
	// Repeat below the threshold: neither the archive nor retained history moves.
	q := startArchiveProcess(t, base)
	if q.instanceID(t) == id {
		t.Fatal("reused runtime identity")
	}
	if got := archivedInstances(t, base); len(got) != len(archived) || strings.Join(got, "\n") != strings.Join(archived, "\n") {
		t.Fatal("repeat changed archive")
	}
	entries, err := os.ReadDir(filepath.Join(base, "instances"))
	if err != nil || len(entries) != 2 {
		t.Fatalf("archive counted against quota: %d: %v", len(entries), err)
	}
	// Fill the window again while both helpers retain their lifetime locks.
	// A second batch must not rewrite the first, even with identical fixture IDs.
	deadArchiveFixtures(t, base, MaxRuntimeInstances-2)
	r := startArchiveProcess(t, base)
	r.instanceID(t)
	again := archivedInstances(t, base)
	if len(again) != 2*MaxRuntimeInstances-2 {
		t.Fatalf("second window archived %d total instances", len(again))
	}
	for _, path := range archived {
		st, err := os.Stat(path)
		if err != nil || !os.SameFile(originals[filepath.Base(path)], st) {
			t.Fatal("second batch rewrote earlier history", path, err)
		}
	}
	data, err := os.ReadFile(filepath.Join(legacy, "keep"))
	if err != nil || string(data) != "legacy" {
		t.Fatal("legacy history changed")
	}
}

func TestRuntimeArchiveLiveAndParallelStarts(t *testing.T) {
	base := t.TempDir()
	live := startArchiveProcess(t, base)
	id := live.instanceID(t)
	journal := filepath.Join(base, "instances", id, "current", "session.log")
	before, err := os.ReadFile(journal)
	if err != nil {
		t.Fatal(err)
	}
	deadArchiveFixtures(t, base, MaxRuntimeInstances-1)
	guard, err := os.OpenFile(filepath.Join(base, ".instances.lock"), os.O_RDWR, 0)
	if err != nil {
		t.Fatal(err)
	}
	defer guard.Close()
	if err := tryLock(guard); err != nil {
		t.Fatal(err)
	}
	a, b := startArchiveProcess(t, base), startArchiveProcess(t, base)
	// Both subprocesses must wait for the same creation/archival lock.
	for _, p := range []*archiveProcess{a, b} {
		select {
		case <-p.ready:
			t.Fatal("startup bypassed .instances.lock")
		case <-time.After(40 * time.Millisecond):
		}
	}
	if err := unix.Flock(int(guard.Fd()), unix.LOCK_UN); err != nil {
		t.Fatal(err)
	}
	if a.instanceID(t) == b.instanceID(t) {
		t.Fatal("parallel starts reused identity")
	}
	if got := archivedInstances(t, base); len(got) != MaxRuntimeInstances-1 {
		t.Fatalf("archived %d; live instance moved or dead instances retained", len(got))
	}
	after, err := os.ReadFile(journal)
	if err != nil || !bytes.Equal(before, after) {
		t.Fatal("live history changed", err)
	}
	lock, err := os.OpenFile(filepath.Join(base, "instances", id, "instance.lock"), os.O_RDWR, 0)
	if err != nil {
		t.Fatal(err)
	}
	defer lock.Close()
	if err := tryLock(lock); err != unix.EWOULDBLOCK && err != unix.EAGAIN {
		t.Fatal("live lock not preserved", err)
	}
}

func TestRuntimeArchiveAllLiveStillLimited(t *testing.T) {
	base := t.TempDir()
	paths := deadArchiveFixtures(t, base, MaxRuntimeInstances)
	for _, path := range paths {
		lock, err := os.OpenFile(filepath.Join(path, "instance.lock"), os.O_RDWR, 0)
		if err != nil {
			t.Fatal(err)
		}
		defer lock.Close()
		if err := tryLock(lock); err != nil {
			t.Fatal(err)
		}
	}
	m := NewManager(base)
	defer m.Close()
	if _, err := m.Start(); err == nil || !strings.Contains(err.Error(), "runtime retention limit (64 instances)") {
		t.Fatal("unexpected all-live startup outcome", err)
	}
	if _, err := os.Lstat(filepath.Join(base, "archive")); !os.IsNotExist(err) {
		t.Fatal("all-live scan created archive", err)
	}
}
