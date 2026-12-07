// Package process supervises external, non-cooperative software DaVinci onboards — games,
// third-party apps — as opposed to DaVinci's own code calling its library directly.
package process

import (
	"context"
	"fmt"
	"io"
	"os"
	"os/exec"
	"sync"
)

// Capture names which hook/capture mechanism, if any, should be attached to the launched process.
type Capture string

const (
	CaptureNone       Capture = ""
	CaptureVulkanHook Capture = "vulkan-hook"
)

// Spec describes what to run and how.
type Spec struct {
	Command string
	Args    []string
	Env     []string // extra vars, appended to the inherited environment

	Capture Capture
	// VulkanLayerDir holds VkLayer_davinci_capture.json and its .so; required
	// when Capture is CaptureVulkanHook.
	VulkanLayerDir string

	// Stdout/Stderr default to os.Stdout/os.Stderr when nil.
	Stdout io.Writer
	Stderr io.Writer
}

// DaVinciProcess supervises one external process's lifecycle.
type DaVinciProcess struct {
	cmd *exec.Cmd

	mu      sync.Mutex
	exited  bool
	exitErr error
	doneCh  chan struct{}
}

// Start launches the process per spec and returns once it has actually
// started — not once it exits.
func Start(spec Spec) (*DaVinciProcess, error) {
	env := append(os.Environ(), spec.Env...)
	if spec.Capture == CaptureVulkanHook {
		if spec.VulkanLayerDir == "" {
			return nil, fmt.Errorf("process: CaptureVulkanHook requires VulkanLayerDir")
		}
		env = append(env,
			"VK_LAYER_PATH="+spec.VulkanLayerDir,
			"VK_INSTANCE_LAYERS=VK_LAYER_DAVINCI_capture",
		)
	}

	cmd := exec.Command(spec.Command, spec.Args...)
	cmd.Env = env
	cmd.Stdout = spec.Stdout
	if cmd.Stdout == nil {
		cmd.Stdout = os.Stdout
	}
	cmd.Stderr = spec.Stderr
	if cmd.Stderr == nil {
		cmd.Stderr = os.Stderr
	}

	if err := cmd.Start(); err != nil {
		return nil, fmt.Errorf("process: start %q: %w", spec.Command, err)
	}

	p := &DaVinciProcess{cmd: cmd, doneCh: make(chan struct{})}
	go p.wait()
	return p, nil
}

func (p *DaVinciProcess) wait() {
	err := p.cmd.Wait()
	p.mu.Lock()
	p.exited = true
	p.exitErr = err
	p.mu.Unlock()
	close(p.doneCh)
}

// Done is closed when the process has exited.
func (p *DaVinciProcess) Done() <-chan struct{} {
	return p.doneCh
}

// Exited reports whether the process has exited yet, and its exit error (nil on clean exit).
func (p *DaVinciProcess) Exited() (bool, error) {
	p.mu.Lock()
	defer p.mu.Unlock()
	return p.exited, p.exitErr
}

func (p *DaVinciProcess) PID() int {
	return p.cmd.Process.Pid
}

// Stop signals the process to terminate and waits (bounded by ctx) for it to exit.
func (p *DaVinciProcess) Stop(ctx context.Context) error {
	if exited, _ := p.Exited(); exited {
		return nil
	}
	if err := p.cmd.Process.Signal(os.Interrupt); err != nil {
		_ = p.cmd.Process.Kill() // Interrupt unsupported here; go straight to Kill
	}
	select {
	case <-p.doneCh:
		return nil
	case <-ctx.Done():
		_ = p.cmd.Process.Kill()
		return ctx.Err()
	}
}
