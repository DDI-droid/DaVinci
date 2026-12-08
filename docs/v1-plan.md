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
- [x] **M1 World.** 64-bit ids (device + counter, never reused, saved with the board; lookup is two hops: the device selects a dense table, the counter indexes it); type registry with field layouts and versions; the hybrid store (archetype tables, sparse pools, per-column dirty bits, parent links that never fragment); everything allocated from one arena that can live in shared memory at a fixed address; queries, systems in registered order, observers and events, deferred structural commands, `copy`; bulk column operations. Tests, and the 15 store workloads against the prototype's numbers.
- [~] **M2 Authority and sync.** Reopened 2026-12-08: the audit found it does not match the design (see "Design fidelity" below). "What each iPad holds" and state sync by cells were never built; they are built with M5. Shaders in the join sequence come with M6. Framework components (placement, logic, render, authority, audience, per-viewer overrides); owner write numbering; requests and their results; the move handshake with authority numbers; structural changes; live sync per element (latest value only); state sync by hashing changed cells; what each iPad holds (view plus margin, owned, ancestors, pinned); viewer elements and joining; presence; payloads by content hash with reference counts; a loopback link and a TCP dev link. Scenario tests with one node and three simulated iPads.
- [x] **M3 Saving.** Also the node executable (`davinci-node`): one board per process for now, saved continuously, served over TCP. Journal of every step plus snapshots; run id; load replays the journal; change history with who made each change; elements code marks as not saved.
- [~] **M4 Ready-made elements.** Ink (shaped once by its creator, tail-only updates, settled outline points streamed as they settle, final outline stored by hash), text (HarfBuzz on both devices, fonts as payloads), images, 3D models (glTF), video (component and playback clock; decoding with the renderer), timed lifetime; their create functions and replaceable systems; a board opens ready, on the node too.

## Design fidelity

Rule: before building a component, read its section of the design doc and build exactly that. A divergence is
raised with the user and, once decided, written into the doc. Nothing is marked done while a listed item is missing.

Decided 2026-12-08 and written into the doc:
- Stale writes (approved by the user 2026-12-08; doc rev 151, Time and order, "Moving an element"): writes with
  an old authority number from one device to one element merge into one request holding the latest value per
  component, tagged with the authority number and step they were written under. The library's default policy
  refuses stale values of components listed in the element's LiveSync ("live" is declared by code, never
  measured) and forwards the rest to the owner as requests. Agent code replaces the policy per board through the
  owner-decides hook; SyncRules' drop-all becomes one such policy.
- State sync sends what the sender knows changed at its low rate; hashes are compared less often and repair losses.
- Text layout is HarfBuzz on both devices, fonts shipped as payloads.
- State sync unit is the cell; each cell's hash covers its children, so the cell pyramid is the hash tree, and
  every iPad holds the coarsest levels.
- Id lookup: the node uses dense per-device tables (two hops); an iPad uses a hash table keyed by id, so its memory
  follows what it holds. To measure on the node machine and an iPad: lookup cost of both.
- Ink keeps its pen samples (confirmed by the user 2026-12-08; reverses the outline-only decision; doc rev 150,
  Rendering, Strokes). The outline
  stays the render data; the samples (x, y, pressure, time offset; tilt, azimuth, roll when reported) are a
  second payload hash on the stroke, never pushed, fetched only when code asks. Restyling or erasing reshapes
  from samples and stores a new outline. Live strokes grow by appending to the stroke (no chunk child elements).
  Cost about 0.2–4 GB of node disk per million strokes, nothing on the iPad link. Encoding chosen by measurement.
- Compiled library types are fixed per app build; agents extend ready-made elements by adding components and
  never reshape library types (doc rev 150, Ready-made elements).
- Proven refinements from the four surveys, all adopted (doc rev 150; details and sources in the scratchpad
  survey-*.md files):
  - Sync (Time and order, "Sending"): one pipeline per element (rate, priority that grows while waiting, per-frame
    budget; live is a high rate on a lossy lane, quantized only there); values carry their step, older never
    overwrites newer; per-viewer step cursor as the main catch-up, additive cell hashes as the backstop; resend
    messages only, never superseded state; outbox keeps the latest per element and component; dedupe by
    per-device high-water mark; session epoch; lanes (input, messages, live, bulk); a cap on one link's share of
    a step; held sets are cells in range plus a list of exceptions. (Array, append and payload delivery: see the
    three 2026-12-08 entries below, doc rev 153.)
  - Zero packing (approved by the user 2026-12-08; doc rev 153, "Sending"): runs of zero bytes are packed out of
    every value sent, as Cap'n Proto's packed encoding does, so a fixed-size array costs only its used part with
    no format change. Code that shortens an array zeroes the freed slots. Replaces "fixed arrays sent by used count".
  - Payload extension (approved by the user 2026-12-08; doc rev 153, "Sending"): a payload that extends one the
    receiver already holds is sent as only its new bytes and checked against its hash, so a growing list or a
    stroke being drawn sends only its new items. Replaces the separate append op for list fields.
  - Payload delivery (approved by the user 2026-12-08; doc rev 153, "Sending" and "The board tree holds
    everything"): each payload field has a delivery setting, chosen by its type and changeable by code. Pushed:
    sent unasked to each iPad that holds the element and cannot already have it (made by another device after it
    joined); render data such as stroke outlines is pushed, so a finished stroke never blanks. On request:
    fetched only when code asks (pen samples). Otherwise announced by hash and pulled when drawn, with the margin
    around the view fetched ahead. Nothing is pushed blind. Replaces "hint-then-pull payloads".
  - Authority (Time and order): the node is the board's home (saved copy, arbitrates moves); move deadlines, a
    timed-out or orphaned move completes from the node's copy at the old owner's last acknowledged write; group
    takes and moves, all or none; ownership modes (fixed, takeover, request, locked) as library policies;
    requests carry their base version and an optional deadline (expiry ends refused); optional request preview;
    prediction resets and replays the iPad's inputs, smoothing only the drawing; hit tests against a code-set
    history of placements.
  - Saving (Saving and recovery): per-component save rate; snapshots triggered by journal size; CRC32C per
    record, load stops at the first failing record; group commit; fsync results and directory fsync checked,
    disk errors stop saving; step index for history; payload reference lists per snapshot and closed journal;
    BLAKE3 before the networking phase; large payloads in blocks, images and meshes per level of detail.
  - Types (Identity and structure; Changing a component's shape): registry-assigned field numbers with declared
    renames; conversion one version at a time; automatic conversion only when nothing is lost (widening);
    writes in an older layout keep current values for missing fields; namespaced type names.
  - Store (The world, store paragraph): no unmarked write path; tables grow without copying whole columns; the
    agent process maps the store first or starts by fork; arm64 address bits checked at start. (Sparse
    membership keyed by slot goes with the ids decision.)
  - Text (Rendering): runs by script and direction, bidi and UAX #14 line breaking before M6's Noto work; a
    layout version; glyphs drawn by DaVinci's renderer on both devices; COLRv1 colour emoji.

Done in the working tree (audit items): two-hop record lookup; ids and device numbers never reused, saved; parent
gone event with a replaceable default; one payload store per world, refcounts rebuilt on load, sweep over
candidates only; text layout only for changed text; change collection proportional to changes; bulk operations on
world columns that mark changes; one-line comments; step rate set by code; placement mask; element references with
board id; video component; ink per the design; node opens the library; saving off the step thread; payload files
removed when nothing kept refers to them; layout mismatch converts by field name or reports, never aborts.

Done (sync, 2026-12-08): one writer per element (explicit writes by a non-owner become requests); every request
answered (results name id ranges for merged Sets); the node's held requests are saved elements; an offline iPad
persists its unacknowledged batches and meta; audiences and overrides keyed by viewer id; arrival order through a
receive thread; write-batch sequence numbers (skip replays, Release waits for the last batch); live sync policy;
capabilities in Hello; takes and moves (competing takes become requests to the new owner); LogicOn moves
authority; hides never delete (Msg::Hide, placement-only anchors); held requests keep their payloads; client sweeps
payloads; wants are retried.

Done (sync rebuild stage 1, the reliable session, 2026-12-08; doc rev 151, Time and order, "Sending"):
- One session layer for node and iPad (`core/session.hpp`): lanes (input, messages, live, bulk); numbered messages
  kept until acknowledged, resent after a reconnect, skipped by high-water mark; a session epoch per connection
  fences off a replaced one; a write batch is applied only once whole and skipped by its number; the node
  acknowledges only what is on disk (`World::durable_step`, set by the saver).
- The iPad outbox keeps the latest value per element and component: unsent batches merge (create then delete
  cancels); on reconnect everything the node has not applied merges into one batch. The session file is written
  off the step thread; node messages are acknowledged once their effects are on the iPad's disk.
- One send queue per element and peer, the same on node and iPad: a rate, longest-waiting first, a per-step byte
  budget. Live is that queue at the LiveSync rate on the live lane, carrying the rest of its step, listed components
  rounded. StepEnd names the step through which every change has gone out.
- Every value carries its step (live frames tagged; batch numbers from the iPad); older never overwrites newer.
- Catch-up by step cursor: the iPad says the step it has everything through; the node sends what changed since
  (last change per element, highest per bucket, deletes kept `catch_up_steps`), or a snapshot when the cursor is
  older. The hash backstop stays until M5's cells; tests check it repairs nothing after a catch-up.
- Fair apply: a link over its share of the step's apply budget waits for the next step.
- Component values travel with zero runs left out, so a fixed array goes by its used part.
- Payloads are announced and pulled; pushed unasked only to a receiver that cannot have them (made after it joined,
  by another device); chunked on the bulk lane within a per-step budget, resumed from an offset; a payload that
  extends one the receiver holds goes as its new bytes.
- Registry entries a returning device already holds in this run are not resent.

Next sync stages:
- Stage 2: the ownership state machine (item 2 below) with move deadlines, group moves, base versions and
  deadlines on requests, stale writes merged per component under the LiveSync policy, ownership modes as policies.
- Stage 3: the patchwork-audit fixes below, including sync timing (`Timing`) as root components.
- M5: cells, held sets, additive per-viewer hash corrections, the streamed join.

Review of 87559b2 (24 findings) traced to three missing general mechanisms; build these, not per-finding patches:
1. Reliable session between node and each iPad: every frame numbered in both directions, the receiver
   acknowledges the highest contiguous number it applied, unacknowledged frames are resent after a reconnect,
   duplicates are skipped; a write batch applies whole or not at all; requests and results are idempotent by
   request id (a repeat gets the same answer, never a second application); the node acknowledges a batch only
   once it is durable; replaced sessions are cleaned up like dropped ones; client persistence runs off the step
   thread and keeps its outbox and meta in step with acknowledgements. Done in stage 1.
2. One ownership state machine per element on the node: owned by X, or moving from X to Y. Takes, moves, LogicOn
   changes, deletes, disconnects and requests are events on it. Requests wait on the element (not on an owner)
   and go to whoever owns it when the move ends; a move or take during a move queues behind it; a delete during
   a move answers everything gone; the old owner stops writing when asked to release; the new owner learns of
   its authority before any request forwarded to it; only the node writes Authority.
3. What each viewer holds (M5): hides, anchors and audience become one per-viewer held set (view cells, owned,
   ancestors, pinned, minus audience), which replaces the anchor special case.
4. Done in stage 1 (one send queue per element). A step's changes to an element travel together: once any part of an element's step goes out, all of that
   step's changes to it go with it; live sync adds frequency, never splits a step (fixes the node's live limiter
   starving a second component, and the finished-stroke blank).

Patchwork audit of 87559b2: no instance-specific code in the framework. Its findings, as general mechanisms:
- Policies live in the world, where agent code (a separate process) can reach them: request decisions and
  "viewer joined" as world events or observers with library defaults; sync timing, payload grace and save
  settings (snapshot frequency, retention, fsync) as root components, read from the root, never by scanning.
- Node-owned takes go through the same owner-decides hook as everything else.
- Writes to a dead or unheld id become requests that end "gone", never a crash.
- Audience and per-viewer overrides sync like any component, written by the element's owner; the node filters.
- Transient's three behaviours are separate settings; delete-on-disconnect is a replaceable library observer.
- Stale-write handling is part of the request the owner's policy sees (board-wide "drop" is just a policy).
- No fixed sizes: live-sync component lists, payloads held by a request (derived from the value's fields),
  device capabilities (a list, so a missing feature can be named), observer cascades (budget reported, rest
  carried to the next step).
- Element references are a reflected field kind; copy has an on-copy hook.
- Bulk operations cover f64 and i32 columns and 3D (Placement.pos is a double vector).
- Payloads are fetched when drawn by default; pushing ahead is a policy (M5 pushes to viewers that draw them).
- Library: WorldPlacement is written through World; text's change tracking lives in text::install.

Also: one live-rate limiter shared by node and iPad (the node's starves a second component); a Create from a
device below the node's high-water counter for that device and not alive is a deleted element, never
re-created; ~Server waits for loop-link deliveries; a move checks Viewer.caps once render features exist (M6).
- State sync rebuilt on cells, hashed once for the shared board plus each iPad's overrides (with M5).

Review of 3080f76, to fix after the sync work lands (hide-as-destroy, request payload refs, iPad sweep and
want retry went to the sync work):
- Board time on iPads: library logic (video position, lifetime) uses the board step, not the iPad's local step count.
- Finishing a stroke reaches others in one piece: the complete outline goes out before the chunks are removed.
- Unfinished iPad-owned strokes stay visible from their chunks without a Tail, and are finished after join too.
- Store::children stays safe when the callback deletes children (hashed index moves entries).
- Each unbound C++ type gets its own placeholder id; observers registered while unbound fire after rebind.
- Type versions: the retired flag is saved; the chain survives reload and join; registering an earlier layout
  converts; a failed reshape never applies queued writes of the dead type; integer conversion stays exact.
- State sync hashes values in the newest layout, so a reshape with an offline owner does not loop resends.
- Saving: payload files written during a collection are protected; I/O errors stop the journal and are
  reported, never leave torn records followed by good ones; load checks for step gaps.
- ink::outline validates counts that come from peers.
- Node id tables under churn: each device's table is dense while its ids are mostly alive and switches to the
  hash table once most are dead (approved 2026-12-08; written into the doc after the survey confirms it).

Done 2026-12-08 (after 87559b2): board step on iPads; values travel with structure in the same batch; writing
queries visit only owned elements; unfinished strokes drawn from chunks and finished after join; children() safe
under deletes; a placeholder per unbound type; type chain rebuilt from next_version; saving stops cleanly on disk
errors and loads stop at gaps; outline input validated; stale writes reported as WriteResult events; node
requests in arrival order; held payloads without a cap; live-sync type lists of any length; iPad saver binds
after join; Inter as default font with weights; strokes of any length.

Open:
- Ownership filtering cost: writing queries check the Authority pool per row whenever any element carries
  Authority (always, once viewers exist). Needs a per-table answer (see the store survey) so owned tables keep
  whole-column speed.

Survey outcomes (all four in, 2026-12-08). Nothing in the design needs replacing except as marked.
User's answers (2026-12-08): ids, measure the candidates and build the winner; ink, keep samples and find the best
encoding and streaming by experiment (samples confirmed); stale writes, approved (live = the components in the
element's LiveSync list, declared by code, not measured); library types, agreed; refinements, all adopted. The
node is the board's home: it holds the saved copy and completes timed-out moves from it.
Measurements run on CI runners (Linux x86, Apple-silicon macOS) and later the node machine, never the laptop.
Ink, stale writes, library types and the refinements are in Decided above (doc rev 151). Still open from the
surveys:
- Ids (being measured): keep permanent ids; replace the dense table (and the approved dense/hash switch) with
  recycled local slots in fixed pages plus one permanent-id-to-slot hash, on node and iPad (flecs, Bevy, Unity,
  Mass; Unreal NetGUID map); sparse membership keyed by slot. The experiment fork measures the candidates on CI,
  writes the winner into the doc's Ids paragraph, then it is built.
- Ink sample encoding and live-stroke carrier (being measured): the doc says "chosen by measurement".

Surveys (2026-12-08): every decision is checked against deployed systems before it is built or kept.
Results land in the session scratchpad as survey-ids-store.md, survey-sync.md, survey-authority.md and
survey-saving-ink.md; adopted changes go to the user, then the design doc, then code. All four are in and
adopted into the doc (rev 151); the sync rebuild builds them.
- [ ] **M5 Board streaming.** Cells in a pyramid of levels, stand-ins for coarse levels, load and keep radii, prediction, per-frame budgets, never blank, disk cache by hash. Simulated pan and zoom over 1M strokes. The join is streamed nearest first, so a large board never hits the dev link's 64 MB send limit.
- [ ] **M6 Renderer.** The render description (render graph as data, world bindings); Slang to SPIR-V and Metal source; the Vulkan backend (headless, RGBA, premultiplied, linear Display P3); GPU-driven culling for the ready-made elements. Text: fallback between fonts, Noto fonts for scripts Inter lacks, colour emoji. Image tests on llvmpipe.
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

Those numbers were taken with a three-hop page table (device, then page, then record), 2.5× the prototype's flat
array. Lookup now follows the design: two hops, a dense table per device indexed by counter, with memory of fully dead
id ranges released. Still to measure on the node: the new lookup against the prototype, sparse membership bits so
attach skips the index miss, and dropping the per-element sparse count. The microbenchmark (`bench/ecs/store_micro.cpp`) showed the v1 store ahead of the prototype on reads when the
machine was quiet, so the node numbers decide.

## Deferred to later phases (from the design)

Networking and resource limits (gaps 19–23, Q10), the harness itself, audio with speech and conversation, iPad testing through TestFlight.

Placeholders that wait for those phases:
- The dev TCP link closes a peer that leaves more than 64 MB unsent; the networking phase replaces it with real limits.
