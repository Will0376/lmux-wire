//go:build !linux

package gdbmi

import "os/exec"

func bindParentLifetime(cmd *exec.Cmd) {}
