// Package transport is the WebRTC send layer: encoded H264 samples in, RTP packets out.
package transport

import (
	"fmt"
	"time"

	"github.com/pion/webrtc/v4"
	"github.com/pion/webrtc/v4/pkg/media"
)

// Sender owns one outbound peer connection carrying one H264 video track.
type Sender struct {
	pc    *webrtc.PeerConnection
	track *webrtc.TrackLocalStaticSample
}

func NewSender() (*Sender, error) {
	pc, err := webrtc.NewPeerConnection(webrtc.Configuration{})
	if err != nil {
		return nil, fmt.Errorf("transport: new peer connection: %w", err)
	}
	track, err := webrtc.NewTrackLocalStaticSample(
		webrtc.RTPCodecCapability{MimeType: webrtc.MimeTypeH264},
		"video", "davinci",
	)
	if err != nil {
		pc.Close()
		return nil, fmt.Errorf("transport: new H264 track: %w", err)
	}
	if _, err := pc.AddTrack(track); err != nil {
		pc.Close()
		return nil, fmt.Errorf("transport: add track: %w", err)
	}
	return &Sender{pc: pc, track: track}, nil
}

// WriteH264Sample sends one encoded access unit; data may be reused right after this returns.
func (s *Sender) WriteH264Sample(data []byte, duration time.Duration) error {
	return s.track.WriteSample(media.Sample{Data: data, Duration: duration})
}

// CreateOffer waits for full ICE gathering (non-trickle) before returning.
func (s *Sender) CreateOffer() (webrtc.SessionDescription, error) {
	offer, err := s.pc.CreateOffer(nil)
	if err != nil {
		return webrtc.SessionDescription{}, fmt.Errorf("transport: create offer: %w", err)
	}
	gatherComplete := webrtc.GatheringCompletePromise(s.pc)
	if err := s.pc.SetLocalDescription(offer); err != nil {
		return webrtc.SessionDescription{}, fmt.Errorf("transport: set local description: %w", err)
	}
	<-gatherComplete
	return *s.pc.LocalDescription(), nil
}

func (s *Sender) SetRemoteAnswer(answer webrtc.SessionDescription) error {
	if err := s.pc.SetRemoteDescription(answer); err != nil {
		return fmt.Errorf("transport: set remote description: %w", err)
	}
	return nil
}

func (s *Sender) ConnectionState() webrtc.PeerConnectionState {
	return s.pc.ConnectionState()
}

func (s *Sender) Close() error {
	return s.pc.Close()
}
