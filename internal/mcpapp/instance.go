package mcpapp

import (
	"crypto/rand"
	"encoding/hex"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
	"time"

	"golang.org/x/sys/unix"
)

// Bound the active retention window. Inactive history is moved, never deleted,
// when this window fills. See docs/mcp-runtime.md for the archival policy.
const MaxRuntimeInstances = 64

// privateBase walks without following symlinks, including ancestor components.
// A shared /tmp-style sticky ancestor is allowed, but the base itself is private
// to this UID. Daemon socket permissions do not extend to MCP local state.
func privateBase(path string) (*os.File, error) {
	if !filepath.IsAbs(path) {
		return nil, fmt.Errorf("runtime base must be absolute")
	}
	for _, part := range strings.Split(path, "/") {
		if part == ".." {
			return nil, fmt.Errorf("runtime base must not contain ..")
		}
	}
	path = filepath.Clean(path)
	fd, err := unix.Open("/", unix.O_RDONLY|unix.O_DIRECTORY|unix.O_CLOEXEC, 0)
	if err != nil {
		return nil, err
	}
	for _, part := range strings.Split(strings.TrimPrefix(path, "/"), "/") {
		if part == "" {
			continue
		}
		err = unix.Mkdirat(fd, part, 0700)
		if err != nil && err != unix.EEXIST {
			unix.Close(fd)
			return nil, err
		}
		next, e := unix.Openat(fd, part, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_CLOEXEC|unix.O_NOFOLLOW, 0)
		unix.Close(fd)
		if e != nil {
			return nil, fmt.Errorf("unsafe runtime component %q: %w", part, e)
		}
		fd = next
		var st unix.Stat_t
		if e = unix.Fstat(fd, &st); e != nil ||
			(st.Uid != uint32(os.Geteuid()) && st.Uid != 0) ||
			(st.Mode&0022 != 0 && st.Mode&unix.S_ISVTX == 0) {
			unix.Close(fd)
			return nil, fmt.Errorf("unsafe runtime ancestor %q", part)
		}
	}
	var st unix.Stat_t
	if err = unix.Fstat(fd, &st); err != nil || st.Uid != uint32(os.Geteuid()) || st.Mode&0077 != 0 {
		unix.Close(fd)
		return nil, fmt.Errorf("runtime base must be owned by current UID with mode 0700")
	}
	return os.NewFile(uintptr(fd), path), nil
}

func (m *Manager) startInstance() error {
	base, err := privateBase(m.RuntimeDir)
	if err != nil {
		return err
	}
	defer base.Close()
	// This short lock serializes bounded instance creation, not process lifetime.
	fd, err := unix.Openat(int(base.Fd()), ".instances.lock", unix.O_CREAT|unix.O_RDWR|unix.O_CLOEXEC|unix.O_NOFOLLOW, 0600)
	if err != nil {
		return err
	}
	guard := os.NewFile(uintptr(fd), "instance creation lock")
	defer guard.Close()
	var st unix.Stat_t
	if err = unix.Fstat(fd, &st); err != nil || st.Mode&unix.S_IFMT != unix.S_IFREG ||
		st.Uid != uint32(os.Geteuid()) || st.Nlink != 1 || st.Mode&0077 != 0 {
		return fmt.Errorf("unsafe instance creation lock")
	}
	// Bounded wait permits simultaneous startup without a lifetime singleton.
	deadline := time.Now().Add(time.Second)
	for {
		err = tryLock(guard)
		if err == nil {
			break
		}
		if (err != unix.EWOULDBLOCK && err != unix.EAGAIN) || time.Now().After(deadline) {
			return fmt.Errorf("runtime instance creation busy: %w", err)
		}
		time.Sleep(5 * time.Millisecond)
	}
	if err = recheckInode(int(base.Fd()), ".instances.lock", guard); err != nil {
		return fmt.Errorf("unsafe instance creation lock: %w", err)
	}
	if err = unix.Mkdirat(int(base.Fd()), "instances", 0700); err != nil && err != unix.EEXIST {
		return err
	}
	fd, err = unix.Openat(int(base.Fd()), "instances", unix.O_RDONLY|unix.O_DIRECTORY|unix.O_CLOEXEC|unix.O_NOFOLLOW, 0)
	if err != nil {
		return err
	}
	instances := os.NewFile(uintptr(fd), "instances")
	defer instances.Close()
	if err = unix.Fstat(fd, &st); err != nil || st.Uid != uint32(os.Geteuid()) || st.Mode&0077 != 0 {
		return fmt.Errorf("unsafe instances directory")
	}
	entries, err := instances.ReadDir(MaxRuntimeInstances + 1)
	if err != nil && err != io.EOF {
		return err
	}
	if len(entries) >= MaxRuntimeInstances {
		if err = archiveInactive(base, instances, entries[:MaxRuntimeInstances]); err != nil {
			return err
		}
		// Recount from the beginning, including entries outside the bounded scan.
		if _, err = instances.Seek(0, io.SeekStart); err != nil {
			return err
		}
		entries, err = instances.ReadDir(MaxRuntimeInstances + 1)
		if err != nil && err != io.EOF {
			return err
		}
		if len(entries) >= MaxRuntimeInstances {
			return fmt.Errorf("runtime retention limit (%d instances): no room after bounded inactive archival; locked instances were skipped; inspect instances/ and archive/ manually; legacy state is never removed", MaxRuntimeInstances)
		}
	}
	var id [16]byte
	if _, err = rand.Read(id[:]); err != nil {
		return fmt.Errorf("runtime identity randomness: %w", err)
	}
	m.InstanceID = hex.EncodeToString(id[:])
	if err = unix.Mkdirat(fd, m.InstanceID, 0700); err != nil {
		return err // EEXIST is an error, never adopt an existing identity.
	}
	instanceFD, err := unix.Openat(fd, m.InstanceID, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_CLOEXEC|unix.O_NOFOLLOW, 0)
	if err != nil {
		return err
	}
	m.instance = os.NewFile(uintptr(instanceFD), "private runtime")
	m.InstanceDir = filepath.Join(m.RuntimeDir, "instances", m.InstanceID)
	// Pin all existing path-based journal/debug code to the directory inode,
	// not a replaceable pathname. The explicit PID also works in the GDB child.
	m.PrivateDir = fmt.Sprintf("/proc/%d/fd/%d", os.Getpid(), instanceFD)
	m.lock, err = os.OpenFile(filepath.Join(m.PrivateDir, "instance.lock"), os.O_CREATE|os.O_EXCL|os.O_RDWR, 0600)
	if err != nil {
		return err
	}
	if err = tryLock(m.lock); err != nil {
		return err
	}
	return os.Mkdir(filepath.Join(m.PrivateDir, "sessions"), 0700)
}
