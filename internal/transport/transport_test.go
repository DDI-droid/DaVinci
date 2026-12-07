package transport

import (
	"bytes"
	"testing"
	"time"
)

// TestSenderReceiverLoopback proves a real send/receive path end to end.
func TestSenderReceiverLoopback(t *testing.T) {
	sender, err := NewSender()
	if err != nil {
		t.Fatalf("NewSender: %v", err)
	}
	defer sender.Close()

	receiver, err := NewReceiver()
	if err != nil {
		t.Fatalf("NewReceiver: %v", err)
	}
	defer receiver.Close()

	offer, err := sender.CreateOffer()
	if err != nil {
		t.Fatalf("CreateOffer: %v", err)
	}
	answer, err := receiver.CreateAnswer(offer)
	if err != nil {
		t.Fatalf("CreateAnswer: %v", err)
	}
	if err := sender.SetRemoteAnswer(answer); err != nil {
		t.Fatalf("SetRemoteAnswer: %v", err)
	}

	want := []byte{0x00, 0x00, 0x00, 0x01, 0xDE, 0xAD, 0xBE, 0xEF} // fake NAL unit, well under MTU
	deadline := time.Now().Add(10 * time.Second)
	writeErrCh := make(chan error, 1)
	go func() {
		for time.Now().Before(deadline) {
			if err := sender.WriteH264Sample(want, 33*time.Millisecond); err != nil {
				writeErrCh <- err
				return
			}
			time.Sleep(20 * time.Millisecond)
		}
		writeErrCh <- nil
	}()

	select {
	case payload, ok := <-receiver.Frames():
		if !ok {
			t.Fatal("receiver's track closed before any frame arrived")
		}
		if !bytes.Contains(payload, want[4:]) { // RTP/H264 packetizing may add header bytes before the NAL payload
			t.Fatalf("received payload %x does not contain expected NAL data %x", payload, want[4:])
		}
	case <-time.After(10 * time.Second):
		t.Fatal("timed out waiting for a frame to arrive over the real WebRTC connection")
	}

	select {
	case err := <-writeErrCh:
		if err != nil {
			t.Fatalf("WriteH264Sample: %v", err)
		}
	default:
	}
}
