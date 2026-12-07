// Package hookstream carries encoded frames out of a hooked process, over a Unix socket,
// into the Go orchestrator — the hook runs inside the target app's own address space, so
// only encoded bytes cross the process boundary, never raw GPU memory.
//
// Wire format per frame, all integers big-endian:
//
//	1 byte   flags (bit 0 = keyframe)
//	8 bytes  timestamp_us
//	4 bytes  data length N
//	N bytes  data
package hookstream

import (
	"encoding/binary"
	"fmt"
	"io"
	"net"
	"os"

	"github.com/DDI-droid/DaVinci/internal/stream"
)

const flagKeyframe = 1 << 0

// Listener accepts exactly one connection from a hooked process at SockPath.
type Listener struct {
	SockPath string
	ln       net.Listener
}

func Listen(sockPath string) (*Listener, error) {
	_ = os.Remove(sockPath) // a stale socket file from a crashed prior run must not block bind
	ln, err := net.Listen("unix", sockPath)
	if err != nil {
		return nil, fmt.Errorf("hookstream: listen %q: %w", sockPath, err)
	}
	return &Listener{SockPath: sockPath, ln: ln}, nil
}

// Accept blocks for the one expected connection and returns a Handle streaming its frames.
func (l *Listener) Accept() (stream.Handle, error) {
	conn, err := l.ln.Accept()
	if err != nil {
		return nil, fmt.Errorf("hookstream: accept: %w", err)
	}
	h := &handle{conn: conn, frames: make(chan stream.Frame, 32), stopCh: make(chan struct{})}
	go h.readLoop()
	return h, nil
}

func (l *Listener) Close() error {
	err := l.ln.Close()
	_ = os.Remove(l.SockPath)
	return err
}

type handle struct {
	conn   net.Conn
	frames chan stream.Frame
	stopCh chan struct{}
}

func (h *handle) readLoop() {
	defer close(h.frames)
	header := make([]byte, 1+8+4)
	for {
		if _, err := io.ReadFull(h.conn, header); err != nil {
			return // EOF or the process exited — not an error the caller needs to see per-frame
		}
		flags := header[0]
		timestampUs := int64(binary.BigEndian.Uint64(header[1:9]))
		length := binary.BigEndian.Uint32(header[9:13])

		data := make([]byte, length)
		if _, err := io.ReadFull(h.conn, data); err != nil {
			return
		}

		select {
		case h.frames <- stream.Frame{Data: data, KeyFrame: flags&flagKeyframe != 0, TimestampUs: timestampUs}:
		case <-h.stopCh:
			return
		}
	}
}

func (h *handle) Frames() <-chan stream.Frame {
	return h.frames
}

func (h *handle) Stop() error {
	select {
	case <-h.stopCh:
		return nil // already stopped
	default:
		close(h.stopCh)
		return h.conn.Close()
	}
}
