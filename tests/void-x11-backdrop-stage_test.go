package main

import (
	"encoding/binary"
	"testing"
)

func TestBackdropScalar(t *testing.T) {
	le := binary.LittleEndian
	item := func(typ uint32, format byte, count, after uint32) []byte {
		r := make([]byte, 36)
		r[1] = format
		le.PutUint32(r[8:12], typ)
		le.PutUint32(r[12:16], after)
		le.PutUint32(r[16:20], count)
		le.PutUint32(r[32:36], 0x1234)
		return r
	}
	for _, c := range []struct {
		name string
		raw  []byte
		typ  uint32
		want uint32
		ok   bool
	}{
		{"absent", make([]byte, 32), 33, 0, true},
		{"window", item(33, 32, 1, 0), 33, 0x1234, true},
		{"pixmap", item(20, 32, 1, 0), 20, 0x1234, true},
		{"wrong_type", item(20, 32, 1, 0), 33, 0, false},
		{"wrong_format", item(20, 8, 1, 0), 20, 0, false},
		{"extra_items", item(33, 32, 1, 4), 33, 0, false},
		{"truncated", item(33, 32, 1, 0)[:35], 33, 0, false},
	} {
		t.Run(c.name, func(t *testing.T) {
			n, err := backdropScalar(c.raw, c.typ)
			if n != c.want || (err == nil) != c.ok {
				t.Fatalf("value=%x error=%v want=%x valid=%v", n, err, c.want, c.ok)
			}
		})
	}
}
