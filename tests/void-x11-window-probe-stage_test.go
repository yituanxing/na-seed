package main

import (
	"encoding/binary"
	"fmt"
	"io"
	"net"
	"strings"
	"testing"
	"time"
)

func TestWMStageReadOnly(t *testing.T) {
	// Use a tiny in-process X11 responder so the actual entire request
	// sequence is exercised even on hosts without Xorg and a compositor.
	for _, mode := range []string{"active", "missing", "owned-no-redirect", "short-root-attributes", "sequence-error"} {
		t.Run(mode, func(t *testing.T) {
			c, s := net.Pipe()
			defer c.Close()
			deadline := time.Now().Add(2 * time.Second)
			c.SetDeadline(deadline)
			s.SetDeadline(deadline)
			done := make(chan error, 1)
			go func() { defer s.Close(); done <- respondWMStage(s, mode, false) }()
			err := wmStage(c, 0x123)
			if mode == "sequence-error" {
				if err == nil || !strings.Contains(err.Error(), "X11 sequence") {
					t.Fatalf("wrong error: %v", err)
				}
			} else if mode == "short-root-attributes" {
				if err == nil || !strings.Contains(err.Error(), "invalid root GetWindowAttributes") {
					t.Fatalf("wrong error for truncated root reply: %v", err)
				}
			} else if err != nil {
				t.Fatalf("want complete read-only roundtrip: %v", err)
			}
			if err := <-done; err != nil {
				t.Fatal(err)
			}
		})
	}
}

func TestWMStageSummaryDoesNotWalkChildren(t *testing.T) {
	for _, mode := range []string{"active", "missing", "owned-no-redirect"} {
		t.Run(mode, func(t *testing.T) {
			c, s := net.Pipe()
			deadline := time.Now().Add(2 * time.Second)
			c.SetDeadline(deadline)
			s.SetDeadline(deadline)
			done := make(chan error, 1)
			go func() { defer s.Close(); done <- respondWMStage(s, mode, true) }()
			err := rootStage(c, 0x123, wmSummaryProbe)
			c.Close()
			if err != nil {
				t.Fatalf("want complete root-only readiness query: %v", err)
			}
			if err := <-done; err != nil {
				t.Fatal(err)
			}
		})
	}
}

func respondWMStage(conn net.Conn, mode string, summary bool) error {
	le := binary.LittleEndian
	byAtom := map[string]uint32{"WM_S0": 41, "_NET_WM_CM_S0": 42, "_NET_SUPPORTING_WM_CHECK": 43,
		"_NET_NUMBER_OF_DESKTOPS": 44, "_NET_WORKAREA": 45}
	seq := uint16(0)
	for {
		h := make([]byte, 4)
		if _, err := io.ReadFull(conn, h); err != nil {
			return err
		}
		length := int(le.Uint16(h[2:4])) * 4
		if length < 4 || length > 128 {
			return fmt.Errorf("bad request length %d", length)
		}
		q := make([]byte, length-4)
		if _, err := io.ReadFull(conn, q); err != nil {
			return err
		}
		seq++
		r := make([]byte, 32)
		r[0] = 1
		le.PutUint16(r[2:4], seq)
		last := false
		if summary && (h[0] == 15 || h[0] == 14 || (h[0] == 3 && le.Uint32(q) != 0x123)) {
			return fmt.Errorf("summary walked children: opcode %d", h[0])
		}
		switch h[0] {
		case 16:
			if h[1] != 1 || len(q) < 4 {
				return fmt.Errorf("not passive InternAtom")
			}
			n := int(le.Uint16(q[0:2]))
			if len(q) < n+4 || byAtom[string(q[4:4+n])] == 0 {
				return fmt.Errorf("unexpected atom")
			}
			if mode != "missing" {
				le.PutUint32(r[8:12], byAtom[string(q[4:4+n])])
			} else if summary && string(q[4:4+n]) == "_NET_WORKAREA" {
				last = true
			}
			if mode == "sequence-error" {
				le.PutUint16(r[2:4], seq+1)
				last = true
			}
		case 23:
			id := le.Uint32(q)
			if id != 41 && id != 42 {
				return fmt.Errorf("wrong selection %v", id)
			}
			if mode != "owned-no-redirect" || id == 41 {
				le.PutUint32(r[8:12], id+0x200)
			}
		case 20:
			if h[1] != 0 || len(q) != 20 {
				return fmt.Errorf("wrong property request")
			}
			id := le.Uint32(q[4:8])
			if id == 44 || id == 45 {
				n := 1
				if id == 45 {
					n = 4
				}
				if le.Uint32(q) != 0x123 || le.Uint32(q[8:12]) != 6 ||
					le.Uint32(q[12:16]) != 0 || le.Uint32(q[16:20]) != uint32(n) {
					return fmt.Errorf("not a bounded root CARDINAL request")
				}
				if summary && id == 45 {
					last = true
				}
				if mode == "owned-no-redirect" {
					break
				}
				r = append(r, make([]byte, n*4)...)
				r[1] = 32
				le.PutUint32(r[4:8], uint32(n))
				le.PutUint32(r[8:12], 6)
				le.PutUint32(r[16:20], uint32(n))
				if id == 44 {
					le.PutUint32(r[32:36], 4)
				} else {
					le.PutUint32(r[12:16], 48)
					le.PutUint32(r[40:44], 800)
					le.PutUint32(r[44:48], 600)
				}
				break
			}
			if id != 43 || le.Uint32(q[8:12]) != 33 {
				return fmt.Errorf("wrong WM check property request")
			}
			if mode == "owned-no-redirect" {
				break
			}
			r = append(r, 0, 0, 0, 0)
			r[1] = 32
			le.PutUint32(r[4:8], 1)
			le.PutUint32(r[8:12], 33)
			le.PutUint32(r[16:20], 1)
			le.PutUint32(r[32:36], 0x229)
		case 15:
			if le.Uint32(q) != 0x123 {
				return fmt.Errorf("wrong tree root")
			}
			if mode == "missing" {
				last = true
				break
			}
			r = append(r, 0, 0, 0, 0)
			le.PutUint32(r[4:8], 1)
			le.PutUint16(r[16:18], 1)
			le.PutUint32(r[32:36], 0x229)
		case 14:
			if le.Uint32(q) != 0x229 {
				return fmt.Errorf("wrong geometry window")
			}
			le.PutUint16(r[16:18], 800)
			le.PutUint16(r[18:20], 600)
		case 3:
			id := le.Uint32(q)
			if id != 0x123 && id != 0x229 {
				return fmt.Errorf("wrong attributes window")
			}
			if id == 0x123 && mode == "short-root-attributes" {
				last = true
				break
			}
			r = append(r, make([]byte, 12)...)
			le.PutUint32(r[4:8], 3)
			r[26] = 2
			if id != 0x123 && mode == "owned-no-redirect" {
				r[26] = 0
			}
			if id == 0x123 && mode == "active" {
				le.PutUint32(r[32:36], 1<<20|1<<22)
			}
			last = id == 0x229
		default:
			return fmt.Errorf("non-observer request: opcode %d", h[0])
		}
		if err := send(conn, r); err != nil {
			return err
		}
		if last {
			if summary {
				want := map[string]uint16{"active": 12, "missing": 6, "owned-no-redirect": 11}[mode]
				if seq != want {
					return fmt.Errorf("summary request count: got %d want %d", seq, want)
				}
			}
			return nil
		}
	}
}
