package process

import (
	"bytes"
	"context"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// TestVulkanHookCapture launches the real vkcube binary with the real
// Vulkan capture layer (native/capture, §7) attached through
// DaVinciProcess — proving the abstraction itself, not just the layer
// in isolation, actually attaches the hook to a process it launches.
func TestVulkanHookCapture(t *testing.T) {
	vkcube, err := exec.LookPath("vkcube")
	if err != nil {
		t.Skip("vkcube not installed; see docs/node-framework-design.md §7 for setup")
	}

	layerDir, err := filepath.Abs("../../native/build/capture")
	if err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(filepath.Join(layerDir, "VkLayer_davinci_capture.json")); err != nil {
		t.Skipf("capture layer not built at %s — build native/ first", layerDir)
	}

	var out bytes.Buffer
	p, err := Start(Spec{
		Command:        vkcube,
		Args:           []string{"--c", "120"},
		Capture:        CaptureVulkanHook,
		VulkanLayerDir: layerDir,
		Stdout:         &out,
		Stderr:         &out,
	})
	if err != nil {
		t.Fatalf("Start: %v", err)
	}

	select {
	case <-p.Done():
	case <-time.After(5 * time.Second):
		ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
		defer cancel()
		if err := p.Stop(ctx); err != nil {
			t.Fatalf("Stop: %v", err)
		}
	}

	log := out.String()
	if !strings.Contains(log, "[davinci_capture]") {
		t.Fatalf("expected the capture layer's log output, got:\n%s", log)
	}
	if !strings.Contains(log, "hook active") {
		t.Fatalf("expected hook to report active, got:\n%s", log)
	}
}
