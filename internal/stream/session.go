// Package stream holds the types shared by every capture mechanism's output —
// not a backend registry (see internal/capture for why that was the wrong shape).
package stream

// Quality is the requested stream profile.
type Quality struct {
	Width, Height int
	FPS           int
	BitrateKbps   int
}

// Frame is one encoded access unit. Callers must not retain Data past the callback.
type Frame struct {
	Data        []byte
	KeyFrame    bool
	TimestampUs int64
}

// Handle is a running capture session. Stop is safe to call once, from any goroutine.
type Handle interface {
	Frames() <-chan Frame
	Stop() error
}
