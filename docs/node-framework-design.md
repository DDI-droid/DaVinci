# DaVinci node software — design

Status: proposal, not started, not committed. Written 2026-12-05. Lives in
the `DaVinci` repo (`~/davinci` in WSL — Linux-primary, §0 of the graphics
framework doc) once settled; staged here first because this editor's working
directory is the `canvas`/`DaVinci iOS` clone.

## 0. Why this document exists

The user's explicit, repeated correction: building one component (the
streaming spike) in isolation, as a disposable "prove it works" script,
without first holding the whole node-software system in view, is exactly
how a patchwork accumulates — a fix, then a fix to the fix — instead of one
robust system. See the `best-fit-not-patchwork` memory this correction was
just saved as. This document is the whole picture, written before any more
code: every piece the DaVinci node needs, how they compose, and — because
the user specifically pushed on this — a deliberate, evidence-checked
decision for *each* layer about how close to the hardware it needs to sit,
rather than defaulting to the most convenient library everywhere, or
swinging the other way and hand-rolling everything "to be safe."

Development effort is explicitly not a constraint here (per the same
memory). The constraint is: is this the actual best-fit, most-performant
design — checked against real evidence, not assumed either way.

## 1. What a DaVinci node actually is — the complete picture

A "DaVinci node" is not "the streaming thing." It's one process (today:
Python, `supervisor.py`/`server.py`) that is the complete server-side half
of the system, with the streamed element as *one* capability it offers
among several. The complete set, so nothing gets built blind to the rest:

1. **Board/scene relay** — today, the WebSocket/HTTP bridge between this
   process and the iPad's `WKWebView`, forwarding Claude's `draw`/
   `draw_remove`/`card_data`/etc. events. Once the iOS client's scene graph
   (graphics-framework-design.md §2, now being built) is real, this relay's
   job becomes carrying structured element create/mutate messages instead
   of JS-executable strings — same channel, richer payload.
2. **The agent-facing library (§10 of the graphics framework doc)** —
   `canvas.addInk/addSculpt/addChart/addStream/...` — lives *here*, in the
   node process, because this is the process Claude Code actually runs
   inside. Each verb turns into a message sent down the board/scene relay
   to the iOS client, or (for `addStream`) also starts the capture/encode
   pipeline below.
3. **The streamed-element pipeline** (graphics framework doc §9/§12) —
   capture → encode → WebRTC send, plus the input-injection channel back.
   One capability among several, not the whole node — this is the piece
   that was almost built in isolation; §3 below places it correctly.
4. **Local compute jobs** — the sculpt element's periodic voxel-remesh
   pass (§6), telemetry ingestion for chart elements (§7) — bounded,
   triggerable jobs the node runs on request, same shape as the streaming
   pipeline's capture/encode loop but not performance-critical in the same
   way.
5. **Cluster membership** (graphics framework doc §5) — Part B, later, not
   built now. But this document's process boundaries (below) are drawn so
   that "this node joins a star, maybe becomes master" is a configuration
   change to an already-modular process, not a rewrite.

These are not five separate programs. They're one orchestrating process
(Python stays the right choice for this — it's already what Claude Code
runs in, and none of 1/2/4/5 are performance-critical) with capability
boundaries drawn so each piece can be implemented at whatever level the
hardware actually demands, independently, without the others caring.

## 1a. This is general production software, not built around this one laptop

**Corrected 2026-12-05, same day.** Everything above and below must hold for
*any* workstation a user sets up as a DaVinci node — different GPU vendors,
different distros — connecting to *different* iPads, in production. This
WSL laptop is **test node #1**, not the reference architecture, and a
missing dependency here is not evidence against a design — it's just
something to install, the same way a real deployment installs whatever a
target machine needs. Concretely:

- **Capability detection, not a hardcoded hardware assumption.** At
  startup, a DaVinci node probes what it actually has: NVENC if an NVIDIA
  GPU is present, VA-API for Intel/AMD, a software encode fallback only if
  neither exists; PipeWire + portal DMA-BUF negotiation for capture, with a
  correctness-preserving shared-memory fallback if DMA-BUF negotiation
  fails on a given machine — the fast path is the goal everywhere, the
  fallback exists so a node without it still works, just not at the same
  latency. §2's per-layer decisions are *which backend a capable machine
  should prefer*, not *the only backend DaVinci supports*.
- **Dependencies are provisioned, not assumed present.** DaVinci ships with
  its own setup step that installs what a target machine needs (PipeWire
  dev packages, the NVIDIA Video Codec SDK where an NVIDIA GPU is detected,
  Go toolchain, etc.) — "this machine doesn't have X yet" is a setup-script
  gap to fix, never a reason to redesign around what happens to be
  preinstalled on this one dev machine.
- **§4's checks validate the detection logic, not this machine specifically.**
  Running them here (because this is the only real hardware available
  right now) proves the capability-detection path correctly finds and
  exercises the fast path on *whatever this machine turns out to have* —
  the same logic is what every other production node relies on to find
  *its own* fast path, whatever that machine has instead.

## 2. The real question the user is pushing on: which layers need to be close to the metal

Not "is Python itself bare metal" (it isn't, and doesn't need to be — 1/2/4/5
above are orchestration, not hot paths). The real question is scoped to
capability 3, the streaming pipeline, where every millisecond is the actual
product. Checked against real evidence (WebSearch, 2026-12-05), not assumed:

**Capture is actually two paths, not one — missing from the original
scoping, corrected here (2026-12-06).** Everything below this point in §2
was written assuming "capture" means screen capture. That's only true for
one of the two cases a DaVinci node actually has:

- **Self-rendered content (3D scenes, sculpt, charts, anything DaVinci's
  own renderer draws) — direct render-to-encode, no capture at all.**
  Render into an off-screen GPU surface and hand it to NVENC directly via
  GPU interop (CUDA-NVENC interop registering the texture, e.g.
  `cuGraphicsGLRegisterImage`/the Vulkan-CUDA equivalent) — no window, no
  compositor, no PipeWire, no portal. This is strictly less work than
  capture, not an alternative tradeoff: PipeWire's entire job is
  reconstructing a copy of a GPU surface through the compositor's
  buffer-export machinery, which is pointless when you're the one who
  just rendered that surface and already hold it. **This path needs only
  a GPU compute/graphics context — confirmed reachable on test node #1
  via `/dev/dxg` (§4) — so it gets true zero-copy here even though desktop
  capture doesn't.** This is the path for every element type in the
  graphics-framework doc except the streamed-host-app element.
- **Third-party content (an existing app/game DaVinci didn't render) — not
  limited to one mechanism either.** Two real options here, not an
  extension of direct render-to-encode (there's no surface to register —
  we never called the render API):
  - **Compositor-level capture, zero per-app setup, works on anything.**
    PipeWire+portal DMA-BUF on a real Linux node (scoped below) — ask the
    compositor for its composited output, no per-app code at all. NVIDIA's
    native equivalent, NVFBC, captures straight to GPU/CUDA memory per
    NVIDIA's own FAQ, but is licensing-gated for commercial use and X11-only
    on Linux — a secondary option, not the default.
  - **Per-app hook capture, lower latency, one hook per graphics API, not
    per app.** Inject into the target process and intercept its own
    present call — `IDXGISwapChain::Present` (D3D11/D3D12) or
    `vkQueuePresentKHR` (Vulkan) — grabbing a shared GPU texture before
    compositing even happens. This is exactly how OBS's Game Capture
    works (DXGI shared-texture handle on Windows, DMA-BUF via
    `obs-vkcapture`'s Vulkan layer on Linux) — real, production-proven,
    not exotic. Worth building once a specific target app/game justifies
    the per-API hook work; not needed for the generic case.
  §12's "play a game on the laptop, on the iPad" spike starts with
  compositor-level capture via PipeWire — the generic, zero-setup path —
  and is the only reason PipeWire appears in this document at all.

**Capture (third-party-content path) — PipeWire, kept, not gone lower.**
PipeWire's screen-capture path
carries DMA-BUF handles (GPU buffer references), and DMA-BUF removes the
blit/copy step entirely once negotiated
([KDE ticket](https://phabricator.kde.org/T12863)); exporting via GBM gives
direct GPU access with no copy
([wlroots discussion](https://gitlab.freedesktop.org/wlroots/wlroots/-/issues/709)).
Writing a capture layer "more bare metal than this" would mean
re-implementing compositor buffer-export negotiation and GPU driver interop
that PipeWire already is — strictly worse, not more performant. **Real,
specific risk, not a vague one:** an OBS/Mutter bug thread found no portal
implementation with proper GPU-buffer negotiation for NVIDIA specifically
([Mutter issue #2532](https://gitlab.gnome.org/GNOME/mutter/-/issues/2532))
— an old report (status since unverified). Test node #1's GPU happens to be
NVIDIA (RTX 5060 Laptop), so this is exactly the case §1a's capability
detection must handle generally: if DMA-BUF negotiation fails on an NVIDIA
box, fall back correctly rather than assume every future node hits the
same result. **Verified against real hardware, not decided on paper either
way** — see §4.

**Encode — the direct NVIDIA Video Codec SDK (NVENC), not FFmpeg.** This is
the one layer where going lower than the convenient default is backed by
real evidence, not instinct: NVIDIA's own programming guide recommends the
direct NVENCODE API over FFmpeg specifically for low-level, granular control
over encode parameters
([NVENC Programming Guide](https://docs.nvidia.com/video-technologies/video-codec-sdk/13.1/nvenc-video-encoder-api-prog-guide/index.html)).
One developer traced FFmpeg's default ~2-frame output delay to its
`async_depth` buffering and reported ~1ms encode delay at 1080p using the
SDK directly
([NVIDIA developer forum](https://forums.developer.nvidia.com/t/nvenc-hevc-ultra-low-latency-with-ffmpeg-libraries-what-should-be-my-expectations/143954/5)).
Counter-evidence worth holding onto honestly: FFmpeg's own NVENC
integration can reach zero-copy too, if its delay settings are tuned
([obs-StreamFX wiki](https://github.com/Xaymar/obs-StreamFX/wiki/Encoder-FFmpeg-NVENC)).
**Decision: direct SDK** — not because FFmpeg categorically can't do it, but
because the direct path removes an entire class of "did we tune the wrapper
correctly" risk for the one layer where latency is the whole point.

**Transport — WebRTC via Pion, kept; its real limitation named, not ignored.**
Writing our own ICE/DTLS/SRTP/RTP stack is the one place "bare metal" would
actually be unjustified — reimplementing a complex, security-critical
protocol suite for no evidenced latency gain. Pion is pure Go, used in
production by LiveKit and ion-sfu "with tuning"
([LiveKit presentation](https://docs.google.com/presentation/d/1DIG7EXYkZDWXukEMOKXCjp5_1K52oGeXtJYLnwtITCU/htmlpresent)),
and one commentator argues the real bottlenecks in this class of system are
network/congestion/memory/scheduling, not the API surface. **Its real,
named gap:** Pion's own high-performance roadmap (2021) states it
internally copies buffers and found no path to zero-copy demuxing
([Pion roadmap](https://github.com/pion/webrtc/wiki/HighPerformancePion/Road-Map)),
and its own media-API design notes flag gaps blocking some production
hardware-accelerated workloads
([Pion MediaAPI doc](https://github.com/pion/webrtc/wiki/MediaAPI/Big-Ideas)).
Current (2025+) resolution status: not found — needs checking against
Pion's actual current release, not 2021 notes, before trusting it blindly.
**Fallback already identified, not yet needed:** `libgowebrtc` wraps native
libwebrtc's codec path behind Pion's own `TrackLocal` interface, combining
Pion's networking/API with native hardware-encode support, if pure Pion's
copying turns out to matter once measured.

**Net:** no component here is being scoped down to "whatever's easiest."
Each layer's abstraction level is a deliberate call, checked against real
sources, with the two genuinely open risks (NVIDIA+PipeWire portal
negotiation; Pion's current zero-copy status) named as things to verify on
real hardware — not assumed safe and not assumed broken.

## 2a. Build order, decided 2026-12-06

Graphics (the node's own off-screen renderer, producing a real GPU surface)
comes first — everything else needs it to exist before it means anything.
Then three capture backends, in order, all as implementations of the same
`StreamSession` boundary (§3) — plug-ins into one framework, never
separate systems:

1. **Direct render-to-encode** — once the renderer exists, this is the
   easy part: register its render-target surface with NVENC via GPU
   interop, no capture subsystem at all.
2. **Per-app hook capture** — added later as a second, pluggable backend
   inside the same framework ("place the hook" on a target process),
   not a rebuild.
3. **Compositor-level capture (PipeWire/NVFBC, §2)** — the third backend,
   built as an extra, not dropped: the only one of the three that covers
   arbitrary anti-cheat-protected games or whole-desktop capture, which
   backends 1 and 2 structurally can't do (§2's third-party-content
   breakdown). Comes after 1 and 2 are real, same `StreamSession`
   boundary, registered as a third `target` type rather than special-cased.

## 3. Where the streaming pipeline actually sits (correcting the near-miss)

Capability 3 (§1) is implemented as its own internal module with a narrow
boundary: `StreamSession.start(target, quality) -> handle`,
`StreamSession.stop(handle)`, plus the input-injection channel the handle
owns. The orchestrating process (§1) calls this exactly the way it will
later call a cluster-aware version of the same thing (graphics framework
doc §5/§11 Part B phase 10) — the boundary is drawn now specifically so that
later change is a parameter, not a rewrite. This is the concrete difference
between "a spike" and "a framework piece": the same code either way, but
built inside the one real module boundary from the start, not as a
free-standing test script that would need to be rehomed later.

## 4. What was verified on test node #1 (checked 2026-12-05)

Both items below are now checked against this real machine, not left as
open questions.

**Addendum (2026-12-06) — real GPU rendering confirmed, via a WSL-only
mechanism that does not belong in the general code.** After the CUDA
toolkit install, `headless_probe`'s `GpuDevice` enumeration still reports
one device with no DRM node — correct, because WSL has no native NVIDIA
Linux EGL driver at all. Real GPU-accelerated rendering here goes through
Mesa's `d3d12` Gallium driver (OpenGL translated to DirectX 12, which
`/dev/dxg` supports), selected via environment variables:

```
GALLIUM_DRIVER=d3d12 MESA_D3D12_DEFAULT_ADAPTER_NAME=NVIDIA ./headless_probe
```

Confirmed: `GL_RENDERER=D3D12 (NVIDIA GeForce RTX 5060 Laptop GPU)`,
correct output pixels. Without `MESA_D3D12_DEFAULT_ADAPTER_NAME`, Mesa
picked this laptop's Intel integrated GPU instead — this machine has
both, a real hybrid-graphics laptop, not just the 5060.

**This stays a dev-environment note, not a code change.** A real
bare-metal Linux node has an actual NVIDIA driver exposing a real DRM
render node and PCI vendor ID, which `gpu_device.cpp`'s existing
enumeration already handles correctly with no WSL-specific logic at
all — adding the d3d12/adapter-name env vars into the general code would
be exactly the "built with respect to this one machine" mistake this
project is explicit about avoiding. The env vars above are for running
tests on this laptop only.

**1. PipeWire DMA-BUF screen capture: architecturally unavailable in
WSLg, not just unconfirmed.** Two independent, hard blockers, both
confirmed on test node #1 directly:

- **No DRM render node.** `/dev/dri` does not exist in this WSL
  instance. The only GPU device node present is `/dev/dxg` — WSL2's
  paravirtualized WDDM device, which backs CUDA/NVENC compute access but
  is not a Linux DRM/KMS device. PipeWire's/Wayland's `linux-dmabuf`
  zero-copy protocol has nothing to bind to without a DRM node.
- **No screencast portal.** `xdg-desktop-portal` (and any backend such
  as `-wlr`) is not installed and isn't part of WSLg's own compositor
  stack. That portal is the actual mechanism a Linux app calls to
  negotiate a PipeWire screencast node in the first place — without it,
  there is no API surface to request a capture stream through at all,
  DMA-BUF or otherwise.
- **Why:** WSLg's own screen is composited by `weston`, running inside a
  separate hidden system distro, and reaches Windows over FreeRDP — there
  is no local real framebuffer for a DRM-based capture path to read from
  by design.
- **What does work, confirmed:** PipeWire itself starts and runs fine
  (`pipewire.service` active, `pw-cli` responsive) once started; NVENC is
  reachable (`nvidia-smi` reports live encoder session stats against the
  RTX 5060 through `/dev/dxg`). So hardware *encode* is fine here —
  it is specifically the *capture* path that's blocked, and specifically
  by WSLg's architecture, not by the GPU/driver.

  This is not a nuance to tune — §1a's capability-detection logic should
  treat "no `/dev/dri`" as a hard, permanent signal to use the
  shared-memory capture fallback on this class of node, not retry or
  wait. A real bare-metal or VM-with-DRM-passthrough Linux node hits
  neither blocker; this is a property of WSLg specifically, confirmed
  here so it's not mistaken for a general platform limitation later.

**2. Pion's zero-copy status for a pre-encoded H264 track: partially
confirmed, one layer still open.** Read `pion/webrtc`'s
`track_local_static.go` directly (2026 `master`, not relying on the 2021
roadmap page):

- `TrackLocalStaticSample.WriteSample` does **not** copy `sample.Data` at
  the call site — it's passed straight into
  `packetizer.Packetize(sample.Data, curTicks)` by reference, and the
  resulting packets' payloads are forwarded to `WriteRTP` by reference
  too (only the RTP *header* is cloned per binding, not the payload).
- **Still open:** whether `pion/rtp`'s packetizer/payloader (the H264
  payloader specifically) allocates new slices *per packet* while
  splitting one NAL unit across RTP packets, or slices into the original
  buffer. Not yet read. Doesn't change the architectural call — Pion's
  send path is copy-light where it matters (no full-frame copy), and any
  remaining per-packet slice allocation is a profiling-time detail, not a
  design-time blocker. `libgowebrtc` remains the named fallback if this
  ever actually shows up in a profile.

**Conclusion for Spike 1:** build the real capture→encode→send pipeline
now, using the shared-memory capture fallback on this machine (PipeWire
still structures it — same node graph, same API, just no DMA-BUF leg)
feeding NVENC hardware encode, into Pion's sample writer. The
DMA-BUF-negotiation code path still gets written and still runs on any
production node that actually has `/dev/dri` — it's just not exercised
end-to-end on this particular dev machine, and that gap is now recorded
rather than silently assumed away.

## 5. Render-to-encode built; CUDA-GL interop blocked on WSL specifically (2026-12-06)

`native/render`, `native/encode`, `internal/transport` are built and each
individually proven: real GPU device enumeration + negotiated GL context
+ render target (`headless_probe`), a real NVENC session against a real
CUDA context with H264 confirmed (`nvenc_probe`), a real Pion WebRTC
send/receive loopback (`go test ./internal/transport/...`).

Wiring render straight into encode (`e2e_probe`: register the render
target's GL texture with CUDA via `cuGraphicsGLRegisterImage`, hand the
mapped `CUarray` to NVENC) fails with `CUDA_ERROR_OPERATING_SYSTEM` —
confirmed the same failure against both Mesa's software renderer
(`llvmpipe`) and the real RTX 5060 via Mesa's `d3d12` Gallium driver
(§4's addendum). Same error either way isolates the cause precisely:
CUDA-GL interop requires the GL context itself to be the NVIDIA driver's
own implementation, so CUDA and GL share the same underlying resource
handles. Mesa's GL — software or D3D12-translated — is never that,
regardless of which physical GPU ends up doing the rendering. This is a
structural property of WSL (no native NVIDIA EGL/GL driver exists here
at all, per §4), not something fixable by picking a different backend or
device on this machine.

**What this means for the plan:** the render-to-encode *code* is real,
general, and already written to the same standard as everything else —
it needs a Linux node with NVIDIA's actual driver stack (EGL/GL and CUDA
both from NVIDIA, bare metal or a VM with real GPU passthrough, not
WSL) to actually prove the interop step. That's a different, sharper
requirement than "any node with an NVIDIA GPU" — worth confirming
before assuming any given machine can validate this.

## 6. Render-to-encode proven end to end, real hardware (2026-12-06)

Confirmed on a bare-metal GB10 (Grace Blackwell) node — real NVIDIA
driver, no code changes from the WSL version, only a missing
`render`/`video` group membership stood in the way (device files
`/dev/dri/card0`/`renderD128` are group-owned; fixed with
`usermod -aG render,video`, takes effect on next login):

```
headless_probe: GL_RENDERER=NVIDIA GB10/PCIe GL_VENDOR=NVIDIA Corporation
nvenc_probe:    PASS — real NVENC session, H264 confirmed
e2e_probe:      encoded 102 bytes — PASS: render-to-encode produced a real H264 bitstream
```

`gpu_device.cpp`'s enumeration correctly found and preferred the real
NVIDIA device by PCI vendor ID with zero special-casing — the same code
§5 ran against WSL's absent DRM node. `e2e_probe`'s full chain — render
into a GPU texture, `cuGraphicsGLRegisterImage` into CUDA, hand the
mapped array to NVENC, encode — produced real H264 bytes. §5's
conclusion holds exactly as stated: this needs NVIDIA's real driver
stack, not a WSL workaround, and now it's verified, not just argued.

## 7. Per-app hook capture built and proven (2026-12-06)

`native/capture/vk_hook_layer.cpp`: a real Vulkan explicit layer
(`VkLayer_davinci_capture`), enabled purely via `VK_LAYER_PATH`/
`VK_INSTANCE_LAYERS` — no process injection, Vulkan's own supported
extension point (§2's distinction from the Windows DXGI-hook case).
Dispatch mechanics (the `memcpy`-based dispatch key, the `pNext` chain
walk for `VK_LAYER_LINK_INFO`) verified against LunarG/VulkanTools' own
reference layer source (`layersvt/screenshot.cpp`,
`layersvt/vk_layer_table.cpp`), not written from memory.

Tested against `vkcube`, completely unmodified, on the WSL laptop:

```
[davinci_capture] instance created, hook active
[davinci_capture] intercepted present #1, 1 swapchain(s)
```

Clean exit, no crash, every real `vkQueuePresentKHR` call intercepted
and correctly passed through. Anti-cheat tradeoff from §2 confirmed more
precisely: the mechanism is legitimate (a documented Vulkan API, same
one RenderDoc/MangoHud use), but not invisible — the loaded `.so` is
still a real module in the target process, visible to module
enumeration regardless of how legitimately it got there.

**Not yet built:** wiring an intercepted frame into the same GPU-texture
→ NVENC path §6 proved for render-to-encode — currently the hook only
observes and logs, it doesn't yet export or encode the presented image.

## 8. Compositor-level capture: client mechanics proven, portal path blocked everywhere available (2026-12-06)

`native/capture/pipewire_client.cpp`: connects to the real PipeWire
daemon, enumerates every registered node via the real registry/sync
protocol (`pw_core_sync` + `done` event, not a fixed sleep). Tested on
the WSL laptop against the real running daemon:

```
found 3 node(s):
  id=29 name=Dummy-Driver media.class=?
  id=30 name=Freewheel-Driver media.class=?
  id=36 name=auto_null media.class=Audio/Sink
PASS: connected to PipeWire and enumerated nodes
```

Matches `pw-cli ls Node` exactly on the same machine.

**What's still missing, and why it can't be closed here:** a real
screencast (§2's actual goal for this backend) needs the
xdg-desktop-portal ScreenCast flow, which needs a desktop compositor
that implements it. Neither available environment has one: the WSL
laptop's compositor (`weston`) doesn't implement the needed Wayland
screencast protocols at all (§4); the GB10 node (n2) is a headless
compute box with no desktop session running — there's nothing to
capture *from*. This needs an actual desktop Linux session (GNOME/KDE,
or a wlroots compositor) to finish, the same way §6 needed a non-WSL
Linux node to finish CUDA-GL interop.

## 9. Headless desktop attempted on n2 — real root cause found, not yet unblocked (2026-12-06)

Tried building §8's missing piece directly: a headless `sway` session
(`WLR_BACKENDS=headless`, a virtual `HEADLESS-1` output, no monitor) on
n2, specifically so PipeWire screencast would have something real to
capture from. Full recipe tried, each step verified, not assumed:

- `sway`, `xdg-desktop-portal`, `xdg-desktop-portal-wlr` installed —
  dry-run checked first, zero CUDA/driver packages touched, confirmed
  by SHA256 diff of the same driver libraries checked in §6.
- Headless sway launches, creates a real virtual output (`swaymsg -t
  get_outputs` confirms `HEADLESS-1`, 1920×1080, active) — but only
  with `--unsupported-gpu` (sway's own disclaimer: NVIDIA proprietary
  isn't a supported combination at all).
- `xdg-desktop-portal-wlr`'s `output_name` config option needs
  `chooser_type=none` alongside it or it still launches an interactive
  picker (`slurp`/`wofi`/`bemenu`) even with a single pinned output —
  documented in its own man page, not obvious from the option
  description alone.
- A real D-Bus ScreenCast client (`native/capture/test_screencast_portal.py`,
  driving `CreateSession`/`SelectSources`/`Start` directly) gets past
  session creation and source selection cleanly, then `Start` fails.

**Root cause, isolated by elimination, not guessed:** sway's debug log
shows the actual failure is `DRM_IOCTL_MODE_CREATE_DUMB: Permission
denied` while allocating the headless output's swapchain buffer.
Checked and ruled out in order:
- Not a `video`/`render` group gap — both already held, confirmed via `id`.
- Not `seatd` missing — installed, dry-run checked (one package, zero
  driver impact), enabled, confirmed active via `systemctl is-active`.
- Not `LIBSEAT_BACKEND` picking the wrong backend — forced explicitly
  to `seatd`, no change. `seatd`'s own journal shows it started and
  created a seat, but never logged a connection from sway at all.
- Not a render-node-vs-primary-node mix-up — wlroots' GBM allocator
  picked `/dev/dri/renderD128` (confirmed in the debug log); forcing
  `WLR_DRM_DEVICES=/dev/dri/card0` explicitly made no difference.

What's left standing, and most likely the real explanation: `seatd`'s
own log describes the seat it created as "**VT-bound**" — meaning DRM
master status (which `CREATE_DUMB` requires) is granted through actual
virtual-terminal ownership/activation. A pure SSH session has no VT to
activate at all. Combined with sway's own "NVIDIA proprietary
unsupported" disclaimer, this looks like a structural limitation of
*this exact combination* — headless, console-less SSH access + NVIDIA's
proprietary DRM driver + wlroots — not a configuration gap closeable
with more env vars or group grants.

**Status: genuinely unresolved, not abandoned.** Render-to-encode (§6)
and hook capture (§7) are both proven and generalize to any Linux node
with a real driver. PipeWire's client mechanics are proven (§8). Only
the specific "headless virtual desktop on a console-less NVIDIA box"
piece remains blocked, and the block is now precisely characterized
rather than mysterious. Real next options, none tried yet: a machine
with actual local console/VT access (not pure SSH) to test whether that
resolves it; or researching whether this specific wlroots+NVIDIA+no-VT
combination has a known upstream fix, which would need dedicated
investigation, not another quick env-var guess.

Confirmed (2026-12-06): on a genuine desktop Linux install (real local
console, someone actually logged in), none of this applies — logind
grants a real seat the instant a local session starts, no VT tricks
needed, the same way screen-sharing already works today in Discord/Zoom/
OBS on real Linux desktops. The GB10 nodes are a headless-appliance
edge case (serial console only, confirmed no functional VT subsystem at
all — `openvt` itself silently no-ops there), not a general Linux
limitation. A VM with its own virtual display device (`virtio-gpu` or
similar) sidesteps this entirely, since the guest manufactures its own
functional console regardless of the host's — see §10's `vm-desktop`
environment kind, the planned eventual fix for exactly this class of
host.

## 10. `DaVinciProcess` and Harness — the two things graphics work actually sits inside (2026-12-06)

Everything in §§1–9 — render-to-encode, hook capture, PipeWire capture —
solves "how do we get pixels from a GPU/app onto the iPad." A question
that came up building it: is *everything* that touches a board one of
these, including the agent calling `canvas.addImage()` or a training
loop pushing a chart update? No — and conflating them would have been
exactly the kind of patchwork this project has been explicit about
avoiding. Two separate things, deliberately not one:

**`DaVinciProcess` — supervises external, non-cooperative software.**
The test for whether something is a `DaVinciProcess`: did DaVinci itself
have to *spawn and own the lifecycle* of this as a separate OS-level
unit, because it has no idea DaVinci exists and can't call its library
directly (a game, a third-party GUI app — the canonical case is "run
Roblox and put it on a board")? If yes, `DaVinciProcess`: it may need an
environment provisioned (direct launch, a headless-but-functional
virtual desktop, or eventually a VM with GPU passthrough when the host
has no usable console — see §9's finding), and it needs a capture
mechanism attached (the Vulkan hook today — §7 — with other hook kinds
and environment types as later, not-yet-built extension points, not
designed speculatively now). Output is always a pixel stream, feeding
the same render/encode/transport pipeline as everything else.

**Not a `DaVinciProcess`:** anything that is DaVinci's own code calling
its own library directly — the Harness drawing on a board, pushing a
chart point, writing text — cooperative by construction, no process
spawned, no capture needed, regardless of whether it's one image or a
continuous stream. Lifecycle ownership is the test, not output shape. A
process DaVinci *did* spawn on the user's behalf (e.g. a training script
launched because the user asked for it) is still a `DaVinciProcess` even
if that same script also calls the library cooperatively to push a
chart — the two facts (who owns its lifecycle; how its output reaches
the board) are independent.

**Terminology fix, since "process" was doing double duty:** a *board
session* (everything live for one board — scene graph, agent context,
any `DaVinciProcess`es it owns) is in-memory state and a goroutine
inside the one running `davinci` binary — never an OS process itself.

**Harness — deliberately out of scope here, recorded so it isn't lost.**
The agentic subsystem (Claude Code/Codex/future SDKs as pluggable
backend engines behind one uniform interface, deep DaVinci-native
context — which board, cluster state — multiple subagents per board) is
a separate, first-class piece, not a kind of `DaVinciProcess` and not
built yet. Lives primarily on the master node (where boards are); slave
nodes can run it too, without board ownership, for distributed subagent
compute. Worth checking the existing swarm-harness work from the
CyberGym side before designing this from scratch — real, relevant prior
art may already exist. Deferred deliberately, not forgotten.

**What's actually being built now:** `DaVinciProcess` only, scoped
exactly to external-process onboarding — lifecycle (start/stop/monitor),
and attaching the already-proven Vulkan hook (§7) to a launched process.
Environment provisioning beyond "launch directly" (virtual desktop, VM)
is a real extension point, intentionally not built in this first pass.

## 11. Corrected mental model, and real to-dos from design discussion (2026-12-06)

**The five rendering methods, as actually agreed:** (1) render-to-encode
of DaVinci's own content, (2) Vulkan hook, (3) PipeWire/compositor
capture — a fallback mode *of* hook-based app onboarding, not a peer of
it, used when hooking isn't possible or when the target already has its
own desktop so no virtual one needs provisioning, (4) `DaVinciProcess`
launching into an app's *own* existing desktop when it has one (prefer
this over always provisioning a virtual desktop — §9/§10 already
established the virtual-desktop path is for when the host has nothing
usable), (5) native iOS rendering. `internal/stream`'s three-way
`Backend`/`Register` map (§10) is the wrong shape and should be
replaced: there is no independent "hook backend" or "desktop backend" —
there is `DaVinciProcess` (the one real primitive) plus one real
outward-facing library call ("run this app, capture it, stream it")
built on top of it, with PipeWire/own-desktop as internal fallback modes
of that one call, not separate peers.

**Conversion between rendering methods is a data-vs-pixels question, not
a transition-engineering question.** Anything whose source of truth is
*data* (ink strokes, scene-graph elements, chart values) can move freely
between native and streamed rendering — same underlying data, just a
different engine drawing it, which is exactly why the scene graph is
shared state in the first place. Anything whose source of truth is
*pixels from a process we don't control* (hook/compositor-captured
third-party software) cannot ever become native — structural, not a gap.

**TO-DO, deliberately deferred, not forgotten:**
- **Fluid transition between rendering methods for DaVinci-owned content**
  (not third-party apps): cross-fade handoff (iOS keeps showing its last
  native frame until the first streamed frame decodes, then swaps), a
  live scene-graph sync between iOS and the node, and a negotiation
  protocol for which engine currently has rendering authority over a
  given element. Real engineering, explicitly after graphics is solid.
- **Network/connection layer** (signaling, STUN/TURN, auth) — paused
  deliberately (see the signaling discussion this same day) to finish
  graphics first. The honest architectural answer to bad connections
  isn't a network-layer fix at all: default everything that *can* be
  native to native rendering, so interaction quality doesn't depend on
  network quality in the first place; streaming is reserved for what
  genuinely requires desktop compute. Tackle real network optimization
  only once graphics is done.

**The library is the whole DaVinci framework, not just graphics.**
Confirmed explicitly: rendering/graphics is one capability among several
the eventual library exposes (process onboarding including arbitrary
third-party software a user hooks and registers themselves — e.g. "I
downloaded Blender, applied hooks, ran it as a `DaVinciProcess`, wrote
library code so it renders on my iPad" — plus a conversational API,
plus whatever else the Harness needs). **DaVinci iOS is confirmed to be
only the interface** — nearly everything of substance (rendering,
processes, agents, the conversational layer) lives in DaVinci itself.
This reframing doesn't change anything already built; it changes what
"the library" needs to become later, and confirms `internal/` Go
packages are correctly internal plumbing, not the external API surface
(§10's `internal/` visibility point stands).
