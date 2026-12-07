// Package capture is the one real outward-facing call: run an external app, capture it,
// stream it. Built entirely on internal/process (lifecycle) and internal/hookstream (the
// frame IPC) — not an independent mechanism.
package capture

import (
	"context"
	"fmt"
	"os"
	"path/filepath"
	"time"

	"github.com/DDI-droid/DaVinci/internal/hookstream"
	"github.com/DDI-droid/DaVinci/internal/process"
	"github.com/DDI-droid/DaVinci/internal/stream"
)

// AppSpec names the external app to onboard.
type AppSpec struct {
	Command        string
	Args           []string
	Env            []string
	VulkanLayerDir string // see native/capture — the built VkLayer_davinci_capture.{json,so} dir
}

const hookSockEnvVar = "DAVINCI_HOOK_SOCK"

// RunAndCapture launches app with the Vulkan hook attached and returns both the
// process handle (for lifecycle control) and a stream.Handle carrying its captured
// output. Blocks until the hook connects, the process exits first, or ctx is done.
func RunAndCapture(ctx context.Context, app AppSpec, want stream.Quality) (*process.DaVinciProcess, stream.Handle, error) {
	sockPath := filepath.Join(os.TempDir(), fmt.Sprintf("davinci-hook-%d.sock", time.Now().UnixNano()))
	listener, err := hookstream.Listen(sockPath)
	if err != nil {
		return nil, nil, err
	}

	proc, err := process.Start(process.Spec{
		Command:        app.Command,
		Args:           app.Args,
		Env:            append(append([]string{}, app.Env...), hookSockEnvVar+"="+sockPath),
		Capture:        process.CaptureVulkanHook,
		VulkanLayerDir: app.VulkanLayerDir,
	})
	if err != nil {
		listener.Close()
		return nil, nil, err
	}

	type acceptResult struct {
		h   stream.Handle
		err error
	}
	acceptCh := make(chan acceptResult, 1)
	go func() {
		h, err := listener.Accept()
		acceptCh <- acceptResult{h, err}
	}()

	select {
	case r := <-acceptCh:
		listener.Close() // the one expected connection is in; the listening socket itself is done
		if r.err != nil {
			stopCtx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
			defer cancel()
			proc.Stop(stopCtx)
			return nil, nil, r.err
		}
		return proc, r.h, nil

	case <-proc.Done():
		listener.Close()
		_, exitErr := proc.Exited()
		return nil, nil, fmt.Errorf("capture: process exited before the hook connected: %w", exitErr)

	case <-ctx.Done():
		listener.Close()
		stopCtx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
		defer cancel()
		proc.Stop(stopCtx)
		return nil, nil, ctx.Err()
	}
}
