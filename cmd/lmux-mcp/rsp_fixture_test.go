package main

import (
	"bufio"
	"fmt"
	"os"
	"strconv"
	"strings"
)

// Test-only deterministic x86-64 RSP peer over target EXEC stdio. No ptrace,
// target LMUX changes, hardware or target gdbserver modification.
func runRSPFixture() {
	if path := os.Getenv("LMUX_MCP_RSP_PID_MARKER"); path != "" {
		_ = os.WriteFile(path, []byte(strconv.Itoa(os.Getpid())), 0600)
	}
	in := bufio.NewReader(os.Stdin)
	memoryAck := false
	packet := func(s string) {
		var sum byte
		for i := range s {
			sum += s[i]
		}
		fmt.Printf("$%s#%02x", s, sum)
	}
	for {
		c, err := in.ReadByte()
		if err != nil {
			return
		}
		if c == '+' && memoryAck {
			if path := os.Getenv("LMUX_MCP_RSP_IDLE_MARKER"); path != "" {
				_ = os.WriteFile(path, []byte("memory reply acknowledged"), 0600)
			}
			memoryAck = false
		}
		if c == 3 {
			packet("T02thread:1;")
			continue
		}
		if c != '$' {
			continue
		}
		raw, err := in.ReadString('#')
		if err != nil {
			return
		}
		_, _ = in.ReadByte()
		_, _ = in.ReadByte()
		fmt.Print("+")
		cmd := strings.TrimSuffix(raw, "#")
		switch {
		case strings.HasPrefix(cmd, "qSupported"):
			packet("PacketSize=1000;swbreak+")
		case cmd == "?":
			packet("T05thread:1;")
		case cmd == "g":
			packet(strings.Repeat("0", 1072))
		case strings.HasPrefix(cmd, "p"):
			packet(strings.Repeat("0", 16))
		case strings.HasPrefix(cmd, "m"):
			memoryAck = strings.HasPrefix(cmd, "m100000,")
			parts := strings.Split(cmd, ",")
			n := 0
			if len(parts) == 2 {
				v, _ := strconv.ParseInt(parts[1], 16, 32)
				n = int(v)
				if n > 4096 {
					n = 4096
				}
			}
			packet(strings.Repeat("0", n*2))
		case cmd == "qfThreadInfo":
			packet("m1")
		case cmd == "qsThreadInfo":
			packet("l")
		case cmd == "qC":
			packet("QC1")
		case strings.HasPrefix(cmd, "qAttached"):
			packet("1")
		case cmd == "qOffsets":
			packet("Text=0;Data=0;Bss=0")
		case strings.HasPrefix(cmd, "H"), strings.HasPrefix(cmd, "Z"), strings.HasPrefix(cmd, "z"), strings.HasPrefix(cmd, "T"):
			packet("OK")
		case cmd == "vCont?":
			packet("vCont;c;s;t")
		case cmd == "c", strings.HasPrefix(cmd, "vCont;c"): // wait for real Ctrl-C
		case cmd == "s", strings.HasPrefix(cmd, "vCont;s"):
			packet("T05thread:1;")
		case strings.HasPrefix(cmd, "D"):
			packet("OK")
			return
		default:
			packet("")
		}
	}
}
