package hc2

import (
	"encoding/binary"
	"testing"
)

func TestClassifiedStartAndDebugStateCodec(t *testing.T) {
	var token [16]byte
	token[0] = 1
	start, _ := EncodeExecStart("", []string{"/bin/cat"})
	for _, class := range []byte{ExecOrdinary, ExecDebug} {
		id := token
		if class == ExecOrdinary {
			id = [16]byte{}
		}
		p, err := ClassifiedStartPayload(class, id, start)
		if err != nil || len(p) != 24+len(start) || p[2] != class {
			t.Fatal("classified START", err)
		}
		if _, err := OperatorMutationPayload(9, TypeExecStartClassified, p); err != nil {
			t.Fatal(err)
		}
	}
	if _, err := ClassifiedStartPayload(ExecDebug, [16]byte{}, start); err == nil {
		t.Fatal("missing resource identity accepted")
	}
	if _, err := ClassifiedStartPayload(ExecOrdinary, token, start); err == nil {
		t.Fatal("ordinary resource token accepted")
	}
	p := make([]byte, 64)
	binary.LittleEndian.PutUint16(p, 1)
	p[2], p[3] = DebugQuarantined, ExecDebug
	binary.LittleEndian.PutUint64(p[8:], 99)
	copy(p[40:], token[:])
	r, err := DecodeDebugResource(p)
	if err != nil || r.Generation != 99 || r.Token != token {
		t.Fatal("debug state", r, err)
	}
	if _, err := DecodeDebugResource(p[:63]); err == nil {
		t.Fatal("short resource state")
	}
	p[2] = 6
	if _, err := DecodeDebugResource(p); err == nil {
		t.Fatal("unknown debug state")
	}
}
