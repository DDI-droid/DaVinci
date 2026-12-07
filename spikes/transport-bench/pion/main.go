// Pion video-like stream bench: sender writes H264-shaped samples, receiver logs every RTP packet.
package main

import (
	"encoding/binary"
	"encoding/json"
	"fmt"
	"io"
	"net"
	"os"
	"strconv"
	"sync"
	"time"

	"github.com/pion/ice/v4"
	"github.com/pion/interceptor"
	"github.com/pion/webrtc/v4"
	"github.com/pion/webrtc/v4/pkg/media"
	"golang.org/x/sys/unix"
)

const frameDur = 16666667 * time.Nanosecond

type msg struct {
	SDP *webrtc.SessionDescription `json:",omitempty"`
	End bool                       `json:",omitempty"`
}

type rec struct {
	T          int64
	A, B, C, D uint32
}

// Same CLOCK_MONOTONIC stamps as the C++ tools, so WSL2 wall-clock steps never reach the latency math.
func nowNS() int64 {
	var ts unix.Timespec
	must(unix.ClockGettime(unix.CLOCK_MONOTONIC, &ts))
	return ts.Nano()
}

func must(err error) {
	if err != nil {
		fmt.Fprintln(os.Stderr, "fatal:", err)
		os.Exit(1)
	}
}

func frameSizes(n int) []int {
	x := uint64(1)
	s := make([]int, n)
	for i := range s {
		x += 0x9E3779B97F4A7C15
		z := x
		z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9
		z = (z ^ (z >> 27)) * 0x94D049BB133111EB
		u := float64((z^(z>>31))>>11) / 9007199254740992.0
		if i%120 == 0 {
			s[i] = int(250000 * (0.95 + 0.1*u))
		} else {
			s[i] = int(55000 * (0.8 + 0.4*u))
		}
	}
	return s
}

func fillH264(b []byte, id uint32, size int) []byte {
	b = b[:size]
	for i := range b {
		b[i] = 0xAA
	}
	copy(b, []byte{0, 0, 0, 1, 0x41})
	for k := 0; k < 4; k++ {
		b[5+k] = 0x80 | byte((id>>(21-7*k))&0x7F)
	}
	return b
}

func frameID(p []byte) uint32 {
	dec := func(q []byte) uint32 {
		var id uint32
		for k := 0; k < 4; k++ {
			id = id<<7 | uint32(q[k]&0x7F)
		}
		return id
	}
	if len(p) >= 6 && p[0]&0x1F == 28 && p[1]&0x80 != 0 {
		return dec(p[2:])
	}
	if len(p) >= 5 && p[0]&0x1F >= 1 && p[0]&0x1F <= 23 {
		return dec(p[1:])
	}
	return 0xFFFFFFFF
}

// Same defaults as webrtc.NewPeerConnection (default codecs + interceptors incl. NACK), plus ICE limited to one IP and port range.
func newAPI(ip string, lo, hi uint16) *webrtc.API {
	m := &webrtc.MediaEngine{}
	must(m.RegisterDefaultCodecs())
	ir := &interceptor.Registry{}
	must(webrtc.RegisterDefaultInterceptors(m, ir))
	var se webrtc.SettingEngine
	se.SetNetworkTypes([]webrtc.NetworkType{webrtc.NetworkTypeUDP4})
	se.SetICEMulticastDNSMode(ice.MulticastDNSModeDisabled)
	se.SetIPFilter(func(a net.IP) bool { return ip == "" || a.String() == ip })
	se.SetIncludeLoopbackCandidate(ip == "127.0.0.1")
	if lo != 0 {
		must(se.SetEphemeralUDPPortRange(lo, hi))
	}
	return webrtc.NewAPI(webrtc.WithMediaEngine(m), webrtc.WithInterceptorRegistry(ir), webrtc.WithSettingEngine(se))
}

func send(api *webrtc.API, c io.ReadWriter, secs int, logPath string) {
	pc, err := api.NewPeerConnection(webrtc.Configuration{})
	must(err)
	track, err := webrtc.NewTrackLocalStaticSample(webrtc.RTPCodecCapability{MimeType: webrtc.MimeTypeH264}, "video", "bench")
	must(err)
	rs, err := pc.AddTrack(track)
	must(err)
	go func() {
		b := make([]byte, 1500)
		for {
			if _, _, err := rs.Read(b); err != nil {
				return
			}
		}
	}()
	up := make(chan struct{})
	var once sync.Once
	pc.OnConnectionStateChange(func(s webrtc.PeerConnectionState) {
		if s == webrtc.PeerConnectionStateConnected {
			once.Do(func() { close(up) })
		}
	})
	offer, err := pc.CreateOffer(nil)
	must(err)
	g := webrtc.GatheringCompletePromise(pc)
	must(pc.SetLocalDescription(offer))
	<-g
	enc, dec := json.NewEncoder(c), json.NewDecoder(c)
	must(enc.Encode(msg{SDP: pc.LocalDescription()}))
	var m msg
	must(dec.Decode(&m))
	must(pc.SetRemoteDescription(*m.SDP))
	select {
	case <-up:
	case <-time.After(20 * time.Second):
		must(fmt.Errorf("ICE did not connect"))
	}
	time.Sleep(300 * time.Millisecond)
	n := secs * 60
	sizes := frameSizes(n)
	before, after := make([]int64, n), make([]int64, n)
	buf := make([]byte, 300000)
	t0 := time.Now().Add(100 * time.Millisecond)
	for i := 0; i < n; i++ {
		time.Sleep(time.Until(t0.Add(time.Duration(i) * frameDur)))
		b := fillH264(buf, uint32(i), sizes[i])
		before[i] = nowNS()
		must(track.WriteSample(media.Sample{Data: b, Duration: frameDur}))
		after[i] = nowNS()
	}
	time.Sleep(time.Second)
	must(enc.Encode(msg{End: true}))
	f, err := os.Create(logPath)
	must(err)
	fmt.Fprintln(f, "frame_id,before_ns,after_ns,size")
	for i := 0; i < n; i++ {
		fmt.Fprintf(f, "%d,%d,%d,%d\n", i, before[i], after[i], sizes[i])
	}
	f.Close()
	pc.Close()
}

func recv(api *webrtc.API, c io.ReadWriter, logPath string) {
	pc, err := api.NewPeerConnection(webrtc.Configuration{})
	must(err)
	var mu sync.Mutex
	recs := make([]rec, 0, 1<<20)
	pc.OnTrack(func(t *webrtc.TrackRemote, _ *webrtc.RTPReceiver) {
		for {
			p, _, err := t.ReadRTP()
			if err != nil {
				return
			}
			now := nowNS()
			mk := uint32(0)
			if p.Marker {
				mk = 1
			}
			mu.Lock()
			recs = append(recs, rec{now, p.Timestamp, uint32(p.SequenceNumber), mk, frameID(p.Payload)})
			mu.Unlock()
		}
	})
	enc, dec := json.NewEncoder(c), json.NewDecoder(c)
	var m msg
	must(dec.Decode(&m))
	must(pc.SetRemoteDescription(*m.SDP))
	ans, err := pc.CreateAnswer(nil)
	must(err)
	g := webrtc.GatheringCompletePromise(pc)
	must(pc.SetLocalDescription(ans))
	<-g
	must(enc.Encode(msg{SDP: pc.LocalDescription()}))
	for !m.End {
		must(dec.Decode(&m))
	}
	pc.Close()
	mu.Lock()
	f, err := os.Create(logPath)
	must(err)
	must(binary.Write(f, binary.LittleEndian, recs))
	f.Close()
	fmt.Fprintf(os.Stderr, "packets=%d\n", len(recs))
}

func main() {
	a := os.Args
	atoi := func(s string) int { v, err := strconv.Atoi(s); must(err); return v }
	switch {
	case len(a) == 8 && a[1] == "send":
		ln, err := net.Listen("tcp", net.JoinHostPort(a[2], a[3]))
		must(err)
		c, err := ln.Accept()
		must(err)
		ln.Close()
		send(newAPI(a[2], uint16(atoi(a[4])), uint16(atoi(a[5]))), c, atoi(a[6]), a[7])
	case len(a) == 5 && a[1] == "recv":
		c, err := net.Dial("tcp", net.JoinHostPort(a[2], a[3]))
		must(err)
		recv(newAPI("", 0, 0), c, a[4])
	case len(a) == 5 && a[1] == "loop":
		x, y := net.Pipe()
		done := make(chan struct{})
		go func() { recv(newAPI("127.0.0.1", 0, 0), y, a[4]); close(done) }()
		send(newAPI("127.0.0.1", 0, 0), x, atoi(a[2]), a[3])
		<-done
	default:
		fmt.Fprintln(os.Stderr, "pionbench send <ip> <sigport> <udplo> <udphi> <secs> <sendlog> | recv <ip> <sigport> <recvlog> | loop <secs> <sendlog> <recvlog>")
		os.Exit(1)
	}
}
