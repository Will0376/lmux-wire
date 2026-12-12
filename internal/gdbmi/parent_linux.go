package gdbmi

import (
	"os/exec"
	"syscall"
)

// Local GDB must not outlive a SIGKILLed MCP and keep a private bridge alive.
// This kills only the host subprocess; it sends no target detach/kill command.
func bindParentLifetime(cmd *exec.Cmd) {
	cmd.SysProcAttr = &syscall.SysProcAttr{Pdeathsig: syscall.SIGKILL}
}
