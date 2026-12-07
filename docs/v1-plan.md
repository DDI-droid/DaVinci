# DaVinci v1 — build plan

Source of truth for the design: the Claude Doc "DaVinci & DaVinci iOS — Design v1 (consolidated)".
This file turns it into milestones. Each milestone ends with its tests passing, a code review, and a push to `main`.

## Repos

| Repo | What lives there |
|---|---|
| `DDI-droid/DaVinci` (this repo) | The shared C++ core (compiled into the node and the iPad app), the node (Linux), shaders, tests, benchmarks. |
| `DDI-droid/DaVinci-iOS` | The iPad app. It takes this repo as a git submodule and compiles `core/` into the app. |

## Layout

```
core/      shared C++20: world, ids, types, sync protocol, input routing, board streaming,
           ready-made elements, render descriptions, bulk operations
node/      Linux only: main process, saving, Vulkan backend, streams (NVENC), DaVinciProcess
           and its compositor, the Clang-REPL harness process, connectors
shaders/   Slang sources (SPIR-V for the node, Metal source for the iPad)
tests/     unit and scenario tests (one node and several simulated iPads in one process)
bench/     benchmarks (the 15 store workloads and the rest of the Speed section)
```

## Where things are verified

| Where | What it can prove |
|---|---|
| WSL on the laptop | Everything CPU-side; Vulkan correctness on llvmpipe; NVENC and NVDEC on the RTX 5060 |
| GitHub Actions (Linux) | Clean build and the test suite on every push |
| GitHub Actions (macOS) | The iPad app and the core compile for iOS |
| The node machine (when provided) | GPU Vulkan, dmabuf zero-copy, cgroup delegation, uhid gamepads, encode timings |
| An iPad (TestFlight, later phase) | Metal backend, decode, Pencil latency, board streaming feel |

## Milestones

Status: `[ ]` not started, `[~]` in progress, `[x]` done (tests pass, reviewed, pushed).

### Node repo

- [x] **M0 Skeleton.** CMake build for Linux and iOS, pinned dependencies, test runner, CI.
- [x] **M1 World.** 64-bit ids (device + counter, paged, never reused); type registry with field layouts and versions; the hybrid store (archetype tables, sparse pools, per-column dirty bits, parent links that never fragment); everything allocated from one arena that can live in shared memory at a fixed address; queries, systems in registered order, observers and events, deferred structural commands, `copy`; bulk column operations. Tests, and the 15 store workloads against the prototype's numbers.
- [x] **M2 Authority and sync.** Done; shaders in the join sequence come with M6, the node-restart path is tested with M3, and a rejoin currently resends a full snapshot (resuming by hashes is a later optimization). Framework components (placement, logic, render, authority, audience, per-viewer overrides); owner write numbering; requests and their results; the move handshake with authority numbers; structural changes; live sync per element (latest value only); state sync by hashing changed cells; what each iPad holds (view plus margin, owned, ancestors, pinned); viewer elements and joining; presence; payloads by content hash with reference counts; a loopback link and a TCP dev link. Scenario tests with one node and three simulated iPads.
- [x] **M3 Saving.** Also the node executable (`davinci-node`): one board per process for now, saved continuously, served over TCP. Journal of every step plus snapshots; run id; load replays the journal; change history with who made each change; elements code marks as not saved.
- [ ] **M4 Ready-made elements.** Ink (perfect-freehand in C++, shaped once, tail-only updates, settled outline stored by hash), text, images, 3D models (glTF), timed lifetime; their create functions and systems; a board opens ready.
- [ ] **M5 Board streaming.** Cells in a pyramid of levels, stand-ins for coarse levels, load and keep radii, prediction, per-frame budgets, never blank, disk cache by hash. Simulated pan and zoom over 1M strokes.
- [ ] **M6 Renderer.** The render description (render graph as data, world bindings); Slang to SPIR-V and Metal source; the Vulkan backend (headless, RGBA, premultiplied, linear Display P3); GPU-driven culling for the ready-made elements. Image tests on llvmpipe.
- [ ] **M7 Input.** The ordered, lossless input stream; routing in the core (capture, hit test through the spatial index, stop / pass / ignore, gesture arena, phases, input actions in contexts, focus per iPad, content not loaded yet).
- [ ] **M8 Node-rendered elements reach the iPad.** Surfaces per element; changed regions through NVENC (HEVC, with alpha); still regions as lossless tiles; encoder session budget and atlas packing; only the visible part; fixed encode size across zoom; temporal layers; reference invalidation and intra refresh; frames tagged with their step.
- [ ] **M9 Agent code.** The world in shared memory; one harness child process per board; the step handoff (measured); the agent API (handles); Clang-REPL at -O2; components registered with layouts from the compiler; systems and observers from agent code; reshaping a component (convert by field name, background recompile, swap at a step boundary); retiring a session; crash and restart; agent code compiled to WebAssembly for the iPad; the Clang CLI tool.
- [ ] **M10 DaVinciProcess.** Launch specs; cgroup and pidfd supervision; pause and resume through the freezer; environment, preload and channel primitives; a wlroots compositor per app (xdg-shell, keyboard, pointer, relative pointer and locking, tablet-v2 pen, text-input-v3, dmabuf and shm buffers, Xwayland); app frames into M8 surfaces; input from M7; gamepads through uhid; the Vulkan hook layer rewritten.
- [ ] **M11 Python connector.** Columns through shared memory, commands through a socket; a Python package; a training-run style test pushing values into an element.

### iOS repo

- [ ] **I1 App skeleton.** Fresh app on `main`, the core as a submodule compiled into the app, Swift and C++ talking directly, CI building the app.
- [ ] **I2 Metal backend.** Executes render descriptions; Metal shaders from Slang; draws the ready-made elements.
- [ ] **I3 Input.** Touches and Pencil samples (coalesced, predicted, hover, double-tap, squeeze) into the core's routing; local ink; pan and zoom.
- [ ] **I4 Sync and board streaming client.** The dev link over Network.framework, state and live sync, cells and budgets, disk cache.
- [ ] **I5 Stream surfaces.** VideoToolbox HEVC with alpha into Metal textures, lossless tiles, lining frames up with steps.
- [ ] **I6 Agent code on the iPad.** wasm3 directing native bulk operations; GPU compute shaders.

## Performance to settle on the node machine

`bench/ecs/paired.cpp` runs the prototype store and the v1 store in one process, each workload on both in the same
frame, so a noisy machine affects both equally. On the laptop (memory under pressure from other apps) it showed:

| Workload | v1 / prototype |
|---|---|
| Systems over columns (velocity, full pass, three-component query) | 0.95–1.2× |
| Reads by id, viewport reads, children, events, reparent, delta collection | about 2–2.3× |
| Sparse attach and detach of 10k | 6.8× |

Finding an element's location goes through a page table (device, then page, then record) and costs 2.5× the
prototype's flat array; reading the component data itself was not slower. Candidates to measure on the node: a flat
location array per device, sparse membership bits so attach skips the index miss, and dropping the per-element sparse
count. The microbenchmark (`bench/ecs/store_micro.cpp`) showed the v1 store ahead of the prototype on reads when the
machine was quiet, so the node numbers decide.

## Deferred to later phases (from the design)

Networking and resource limits (gaps 19–23, Q10), the harness itself, audio with speech and conversation, iPad testing through TestFlight.
