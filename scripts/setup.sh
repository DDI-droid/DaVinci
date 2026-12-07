#!/usr/bin/env bash
# DEV-TIME BOOTSTRAP ONLY — not the production install path. A shipped release bundles
# everything below (eventually as a Docker image); nobody runs this script against a real
# deployment. It exists purely to track, in one place, every dependency actually installed
# across dev machines this build-out used, so that eventual packaging doesn't miss any.
#
# Bootstraps a fresh Ubuntu/Debian node with everything DaVinci needs to build and run.
# Every package here was actually installed, one at a time, across three real machines
# (a WSL laptop, a bare-metal GB10 node) while building native/, internal/ — this script
# just consolidates that into one reproducible, idempotent step. Re-running it is safe;
# apt/dpkg skip anything already at the right version.
#
# What this does NOT do, deliberately: install or touch the NVIDIA kernel/display driver
# itself. That's platform-specific and sometimes actively wrong to automate — WSL must
# never get one (NVIDIA's own guidance), a shared cluster's existing driver must never be
# touched (ask first, verify after). This script only adds build/dev packages on top of
# whatever driver is already there, and reports what it finds.

set -euo pipefail

log() { echo "==> $*"; }

log "Updating apt package lists"
sudo apt-get update -qq

log "Build toolchain + Go"
sudo apt-get install -y build-essential pkg-config cmake golang-go

log "EGL/GLES headers (native/render)"
sudo apt-get install -y libegl-dev libgles-dev

log "NVENC headers (native/encode) — nv-codec-headers, same ones FFmpeg builds against"
sudo apt-get install -y libffmpeg-nvenc-dev

log "Vulkan headers + tools (native/capture's hook layer, and vkcube for testing it)"
sudo apt-get install -y libvulkan-dev vulkan-tools

log "PipeWire client headers (native/capture's compositor-capture client)"
sudo apt-get install -y libpipewire-0.3-dev pipewire-bin

log "Headless desktop + screencast portal (native/capture §8: a real Wayland session with"
log "no monitor, so PipeWire screencast has something to capture from on a headless node)"
sudo apt-get install -y sway xdg-desktop-portal xdg-desktop-portal-wlr dbus-user-session

log "seatd — a headless/SSH-only login has no logind seat, so DRM device access (needed"
log "by sway's GLES2 renderer) must come through seatd instead of logind's dynamic ACLs"
sudo apt-get install -y seatd
sudo systemctl enable --now seatd
# No separate "seat" group — seatd's socket is root:video (confirmed: srwxrwx--- root video
# /run/seatd.sock), so the render/video group membership below covers this too.

log "GPU device group access (DRM render node + card, and seatd's socket above) — takes"
log "effect on next login, not this one"
sudo usermod -aG render,video "$(whoami)"

log "CUDA toolkit (native/encode's NVENC interop, native/render's CUDA-GL interop)"
if command -v nvcc >/dev/null 2>&1; then
  log "  nvcc already present ($(nvcc --version | tail -1)), skipping"
else
  . /etc/os-release
  ubuntu_code="ubuntu${VERSION_ID//./}"  # "24.04" -> "ubuntu2404"
  keyring_deb="cuda-keyring_1.1-1_all.deb"
  keyring_url="https://developer.download.nvidia.com/compute/cuda/repos/${ubuntu_code}/x86_64/${keyring_deb}"
  log "  fetching ${keyring_url}"
  tmp_dir=$(mktemp -d)
  curl -fsSL -o "${tmp_dir}/${keyring_deb}" "${keyring_url}"
  sudo dpkg -i "${tmp_dir}/${keyring_deb}"
  rm -rf "${tmp_dir}"
  sudo apt-get update -qq
  # cuda-toolkit, not cuda-drivers/nvidia-open — since CUDA 13.4 this installs no driver
  # component at all (NVIDIA's own WSL/Linux guidance); the driver is this node's own.
  sudo apt-get install -y cuda-toolkit
fi

log "GPU/driver status (informational only — nothing above touches this)"
if command -v nvidia-smi >/dev/null 2>&1 && nvidia-smi >/dev/null 2>&1; then
  nvidia-smi --query-gpu=name,driver_version --format=csv,noheader
else
  echo "  nvidia-smi not working — no NVIDIA driver reachable from this environment yet."
  echo "  Render-to-encode and hook capture need one; set it up per your platform before"
  echo "  expecting native/render, native/encode, or native/capture's probes to pass."
fi

log "Done. Build with: cd native && mkdir -p build && cd build && cmake .. && cmake --build . -j\$(nproc)"
log "Go side: go build ./... from the repo root."
log "NOTE: group changes (seat/render/video) only apply to a NEW login session — log out"
log "and back in (or open a fresh SSH connection) before expecting sway to actually work."
