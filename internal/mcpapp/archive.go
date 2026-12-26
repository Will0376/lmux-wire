package mcpapp

import (
	"fmt"
	"os"
	"sort"
	"time"

	"golang.org/x/sys/unix"
)

// archiveInactive runs only while the caller holds .instances.lock. A busy
// instance.lock is the sole liveness signal; directory contents are never read.
// Earlier successful renames remain archived if a later candidate fails.
func archiveInactive(base, instances *os.File, entries []os.DirEntry) error {
	sort.Slice(entries, func(i, j int) bool { return entries[i].Name() < entries[j].Name() })
	var archive, batch *os.File
	var batchName string
	defer func() {
		if batch != nil {
			batch.Close()
		}
		if archive != nil {
			archive.Close()
		}
	}()
	for _, entry := range entries {
		err := func() error {
			instance, err := openPrivateDirectory(int(instances.Fd()), entry.Name(), false)
			if err != nil {
				return err
			}
			defer instance.Close()
			// Never create/recreate a candidate's lock. O_NONBLOCK also prevents
			// a hostile FIFO from hanging startup before its type is checked.
			fd, err := unix.Openat(int(instance.Fd()), "instance.lock", unix.O_RDWR|unix.O_CLOEXEC|unix.O_NOFOLLOW|unix.O_NONBLOCK, 0)
			if err != nil {
				return fmt.Errorf("existing instance.lock: %w", err)
			}
			lock := os.NewFile(uintptr(fd), "archival instance lock")
			defer lock.Close()
			var st unix.Stat_t
			if err = unix.Fstat(fd, &st); err != nil {
				return err
			}
			if st.Mode&unix.S_IFMT != unix.S_IFREG || st.Uid != uint32(os.Geteuid()) || st.Nlink != 1 || st.Mode&07777 != 0600 {
				return fmt.Errorf("unsafe instance.lock: expected current-UID regular file, one link, mode 0600")
			}
			if err = tryLock(lock); err == unix.EWOULDBLOCK || err == unix.EAGAIN {
				return nil // Live: leave the entire directory untouched.
			} else if err != nil {
				return fmt.Errorf("lock instance.lock: %w", err)
			}
			if batch == nil {
				archive, err = openPrivateDirectory(int(base.Fd()), "archive", true)
				if err != nil {
					return fmt.Errorf("archive directory: %w", err)
				}
				suffix, err := randomHex(16)
				if err != nil {
					return fmt.Errorf("archive identity randomness: %w", err)
				}
				batchName = time.Now().UTC().Format("20060102T150405.000000000Z") + "-" + suffix
				// A collision is an error: never reuse an existing batch.
				if err = unix.Mkdirat(int(archive.Fd()), batchName, 0700); err != nil {
					return fmt.Errorf("create archive batch: %w", err)
				}
				batch, err = openPrivateDirectory(int(archive.Fd()), batchName, false)
				if err != nil {
					return fmt.Errorf("archive batch: %w", err)
				}
			}
			// Recheck both names against their pinned, inspected inodes with
			// NOFOLLOW immediately before rename, keeping both locks held.
			if err = recheckInode(int(instances.Fd()), entry.Name(), instance); err != nil {
				return err
			}
			if err = recheckInode(int(instance.Fd()), "instance.lock", lock); err != nil {
				return err
			}
			if err = recheckInode(int(base.Fd()), "archive", archive); err != nil {
				return err
			}
			if err = recheckInode(int(archive.Fd()), batchName, batch); err != nil {
				return err
			}
			if err = unix.Renameat2(int(instances.Fd()), entry.Name(), int(batch.Fd()), entry.Name(), unix.RENAME_NOREPLACE); err != nil {
				return fmt.Errorf("rename to archive: %w", err)
			}
			return nil
		}()
		if err != nil {
			return fmt.Errorf("runtime archival of %q failed (earlier moves retained; manual inspection required): %w", entry.Name(), err)
		}
	}
	return nil
}

func openPrivateDirectory(parent int, name string, create bool) (*os.File, error) {
	if create {
		if err := unix.Mkdirat(parent, name, 0700); err != nil && err != unix.EEXIST {
			return nil, err
		}
	}
	fd, err := unix.Openat(parent, name, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_CLOEXEC|unix.O_NOFOLLOW, 0)
	if err != nil {
		return nil, err
	}
	f := os.NewFile(uintptr(fd), name)
	var st unix.Stat_t
	if err = unix.Fstat(fd, &st); err != nil {
		f.Close()
		return nil, err
	}
	if st.Uid != uint32(os.Geteuid()) || st.Mode&07777 != 0700 {
		f.Close()
		return nil, fmt.Errorf("unsafe directory %q: expected current UID and mode 0700", name)
	}
	return f, nil
}

func recheckInode(parent int, name string, pinned *os.File) error {
	var opened, named unix.Stat_t
	if err := unix.Fstat(int(pinned.Fd()), &opened); err != nil {
		return err
	}
	if err := unix.Fstatat(parent, name, &named, unix.AT_SYMLINK_NOFOLLOW); err != nil {
		return err
	}
	if opened.Dev != named.Dev || opened.Ino != named.Ino || opened.Mode != named.Mode ||
		opened.Uid != uint32(os.Geteuid()) || named.Uid != opened.Uid || opened.Nlink != named.Nlink {
		return fmt.Errorf("unsafe changed inode %q", name)
	}
	switch opened.Mode & unix.S_IFMT {
	case unix.S_IFDIR:
		if opened.Mode&07777 == 0700 {
			return nil
		}
	case unix.S_IFREG:
		if opened.Mode&07777 == 0600 && opened.Nlink == 1 {
			return nil
		}
	}
	return fmt.Errorf("unsafe inode type or permissions %q", name)
}
