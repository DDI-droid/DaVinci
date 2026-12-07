package transport

import (
	"fmt"

	"github.com/pion/webrtc/v4"
)

// Receiver wraps one inbound peer connection expecting a single video track; test-only.
type Receiver struct {
	pc     *webrtc.PeerConnection
	frames chan []byte
}

func NewReceiver() (*Receiver, error) {
	pc, err := webrtc.NewPeerConnection(webrtc.Configuration{})
	if err != nil {
		return nil, fmt.Errorf("transport: new peer connection: %w", err)
	}
	r := &Receiver{pc: pc, frames: make(chan []byte, 32)}
	pc.OnTrack(func(track *webrtc.TrackRemote, _ *webrtc.RTPReceiver) {
		for {
			pkt, _, err := track.ReadRTP()
			if err != nil {
				close(r.frames)
				return
			}
			r.frames <- pkt.Payload
		}
	})
	return r, nil
}

// CreateAnswer waits for full ICE gathering before returning.
func (r *Receiver) CreateAnswer(offer webrtc.SessionDescription) (webrtc.SessionDescription, error) {
	if err := r.pc.SetRemoteDescription(offer); err != nil {
		return webrtc.SessionDescription{}, fmt.Errorf("transport: set remote description: %w", err)
	}
	answer, err := r.pc.CreateAnswer(nil)
	if err != nil {
		return webrtc.SessionDescription{}, fmt.Errorf("transport: create answer: %w", err)
	}
	gatherComplete := webrtc.GatheringCompletePromise(r.pc)
	if err := r.pc.SetLocalDescription(answer); err != nil {
		return webrtc.SessionDescription{}, fmt.Errorf("transport: set local description: %w", err)
	}
	<-gatherComplete
	return *r.pc.LocalDescription(), nil
}

// Frames yields each received RTP packet's payload, undepacketized.
func (r *Receiver) Frames() <-chan []byte {
	return r.frames
}

func (r *Receiver) Close() error {
	return r.pc.Close()
}
