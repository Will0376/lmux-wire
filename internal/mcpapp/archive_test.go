package mcpapp

import (
	"os"
	"path/filepath"
	"strings"
	"testing"

	"golang.org/x/sys/unix"
)

func TestRuntimeArchiveHostilePaths(t *testing.T) {
	for _, kind := range []string{
		"instance-symlink", "instance-public", "instance-file", "lock-symlink", "lock-hardlink",
		"lock-missing", "lock-directory", "lock-fifo", "lock-public", "archive-symlink", "archive-public", "archive-file",
	} {
		t.Run(kind, func(t *testing.T) {
			root := t.TempDir()
			base, outside := filepath.Join(root, "base"), filepath.Join(root, "outside")
			if err := os.Mkdir(outside, 0700); err != nil {
				t.Fatal(err)
			}
			marker := filepath.Join(outside, "keep")
			if err := os.WriteFile(marker, []byte("untouched"), 0600); err != nil {
				t.Fatal(err)
			}
			paths := deadArchiveFixtures(t, base, MaxRuntimeInstances)
			candidate, archive := paths[0], filepath.Join(base, "archive")
			lock := filepath.Join(candidate, "instance.lock")
			var err error
			switch kind {
			case "instance-symlink", "instance-file":
				// Keep the real history, replace only the name being inspected.
				if err = os.Rename(candidate, filepath.Join(base, "saved")); err != nil {
					t.Fatal(err)
				}
				if kind == "instance-symlink" {
					err = os.Symlink(outside, candidate)
				} else {
					err = os.WriteFile(candidate, []byte("foreign"), 0600)
				}
			case "instance-public":
				err = os.Chmod(candidate, 0755)
			case "lock-missing", "lock-symlink", "lock-hardlink", "lock-directory", "lock-fifo":
				if err = os.Remove(lock); err != nil {
					t.Fatal(err)
				}
				switch kind {
				case "lock-symlink":
					err = os.Symlink(marker, lock)
				case "lock-hardlink":
					err = os.Link(marker, lock)
				case "lock-directory":
					err = os.Mkdir(lock, 0700)
				case "lock-fifo":
					err = unix.Mkfifo(lock, 0600)
				}
			case "lock-public":
				err = os.Chmod(lock, 0644)
			case "archive-symlink":
				err = os.Symlink(outside, archive)
			case "archive-public":
				if err = os.Mkdir(archive, 0700); err == nil {
					err = os.Chmod(archive, 0755)
				}
			case "archive-file":
				err = os.WriteFile(archive, []byte("foreign"), 0600)
			}
			if err != nil {
				t.Fatal(err)
			}
			m := NewManager(base)
			defer m.Close()
			if _, err := m.Start(); err == nil || !strings.Contains(err.Error(), "runtime archival") || !strings.Contains(err.Error(), "manual inspection required") {
				t.Fatal("unexpected hostile startup outcome", err)
			}
			entries, err := os.ReadDir(filepath.Join(base, "instances"))
			if err != nil || len(entries) != MaxRuntimeInstances {
				t.Fatal("hostile candidate changed retention window", err)
			}
			data, err := os.ReadFile(marker)
			if err != nil || string(data) != "untouched" {
				t.Fatal("foreign history damaged", err)
			}
			entries, err = os.ReadDir(outside)
			if err != nil || len(entries) != 1 {
				t.Fatal("archival followed symlink", err)
			}
		})
	}
}

func TestRuntimeArchiveBelowLimitRetainsHistory(t *testing.T) {
	base := t.TempDir()
	deadArchiveFixtures(t, base, MaxRuntimeInstances-1)
	m := NewManager(base)
	defer m.Close()
	if _, err := m.Start(); err != nil {
		t.Fatal(err)
	}
	entries, err := os.ReadDir(filepath.Join(base, "instances"))
	if err != nil || len(entries) != MaxRuntimeInstances {
		t.Fatal("below-limit history moved", err)
	}
	if _, err := os.Lstat(filepath.Join(base, "archive")); !os.IsNotExist(err) {
		t.Fatal("below-limit startup created archive", err)
	}
}

func TestRuntimeArchiveRecheckRejectsReplacement(t *testing.T) {
	for _, kind := range []string{"directory", "lock", "directory-symlink", "lock-symlink", "permissions"} {
		t.Run(kind, func(t *testing.T) {
			base := t.TempDir()
			path := deadArchiveFixtures(t, base, 1)[0]
			parentPath, name := filepath.Dir(path), filepath.Base(path)
			if kind == "lock" || kind == "lock-symlink" {
				parentPath, name = path, "instance.lock"
			}
			parent, err := os.Open(parentPath)
			if err != nil {
				t.Fatal(err)
			}
			defer parent.Close()
			pinned, err := os.Open(filepath.Join(parentPath, name))
			if err != nil {
				t.Fatal(err)
			}
			defer pinned.Close()
			if err := recheckInode(int(parent.Fd()), name, pinned); err != nil {
				t.Fatal("valid inode rejected", err)
			}
			if kind == "permissions" {
				err = os.Chmod(path, 0755)
			} else {
				if err = os.Rename(filepath.Join(parentPath, name), filepath.Join(parentPath, "saved")); err != nil {
					t.Fatal(err)
				}
				switch kind {
				case "directory":
					err = os.Mkdir(path, 0700)
				case "lock":
					err = os.WriteFile(filepath.Join(parentPath, name), nil, 0600)
				default:
					err = os.Symlink("saved", filepath.Join(parentPath, name))
				}
			}
			if err != nil {
				t.Fatal(err)
			}
			if err := recheckInode(int(parent.Fd()), name, pinned); err == nil {
				t.Fatal("changed inode accepted")
			}
		})
	}
}

func TestRuntimeArchiveBoundedOverfilledWindow(t *testing.T) {
	base := t.TempDir()
	deadArchiveFixtures(t, base, 2*MaxRuntimeInstances+1)
	m := NewManager(base)
	defer m.Close()
	if _, err := m.Start(); err == nil || !strings.Contains(err.Error(), "no room after bounded inactive archival") {
		t.Fatal("unexpected overfilled startup outcome", err)
	}
	if got := archivedInstances(t, base); len(got) != MaxRuntimeInstances {
		t.Fatalf("bounded pass archived %d instances", len(got))
	}
	entries, err := os.ReadDir(filepath.Join(base, "instances"))
	if err != nil || len(entries) != MaxRuntimeInstances+1 {
		t.Fatal("overfilled window not preserved", err)
	}
	// A retry performs another bounded pass and preserves the previous batch.
	if _, err := m.Start(); err != nil {
		t.Fatal("retry failed", err)
	}
	if got := archivedInstances(t, base); len(got) != 2*MaxRuntimeInstances {
		t.Fatalf("retry archived %d total instances", len(got))
	}
}

func TestRuntimeArchivePartialFailureRetainsMoves(t *testing.T) {
	base := t.TempDir()
	paths := deadArchiveFixtures(t, base, MaxRuntimeInstances)
	if err := os.Remove(filepath.Join(paths[len(paths)-1], "instance.lock")); err != nil {
		t.Fatal(err)
	}
	m := NewManager(base)
	defer m.Close()
	if _, err := m.Start(); err == nil || !strings.Contains(err.Error(), "earlier moves retained; manual inspection required") {
		t.Fatal("unexpected partial-pass outcome", err)
	}
	before := archivedInstances(t, base)
	if len(before) != MaxRuntimeInstances-1 {
		t.Fatalf("partial pass archived %d instances", len(before))
	}
	// Retrying below the threshold leaves both the archive and unsafe history
	// in place; it never creates the missing lock or adopts that instance.
	if _, err := m.Start(); err != nil {
		t.Fatal("retry failed", err)
	}
	if got := archivedInstances(t, base); strings.Join(got, "\n") != strings.Join(before, "\n") {
		t.Fatal("retry changed archive")
	}
	if _, err := os.Lstat(filepath.Join(paths[len(paths)-1], "instance.lock")); !os.IsNotExist(err) {
		t.Fatal("missing lock recreated", err)
	}
}

func TestRuntimeArchivePreservesOpaqueHistoryAndLock(t *testing.T) {
	root := t.TempDir()
	base := filepath.Join(root, "base")
	paths := deadArchiveFixtures(t, base, MaxRuntimeInstances)
	outside := filepath.Join(root, "outside")
	if err := os.WriteFile(outside, []byte("foreign history"), 0600); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(outside, filepath.Join(paths[0], "diagnostic-link")); err != nil {
		t.Fatal(err)
	}
	lock, err := os.Open(filepath.Join(paths[0], "instance.lock"))
	if err != nil {
		t.Fatal(err)
	}
	defer lock.Close()
	original, err := lock.Stat()
	if err != nil {
		t.Fatal(err)
	}
	m := NewManager(base)
	defer m.Close()
	if _, err := m.Start(); err != nil {
		t.Fatal(err)
	}
	for _, path := range archivedInstances(t, base) {
		if filepath.Base(path) != filepath.Base(paths[0]) {
			continue
		}
		st, err := os.Stat(filepath.Join(path, "instance.lock"))
		if err != nil || !os.SameFile(original, st) {
			t.Fatal("archival recreated instance.lock", err)
		}
		target, err := os.Readlink(filepath.Join(path, "diagnostic-link"))
		if err != nil || target != outside {
			t.Fatal("archival changed opaque symlink", err)
		}
		data, err := os.ReadFile(outside)
		if err != nil || string(data) != "foreign history" {
			t.Fatal("archival touched symlink target", err)
		}
		return
	}
	t.Fatal("candidate not archived")
}
