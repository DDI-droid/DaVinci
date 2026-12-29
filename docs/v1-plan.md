# DaVinci v1 — build plan

**History. Don't build from this file.** It is the plan of early December, and much of it was decided differently since. [`status.md`](status.md) says what holds today.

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
node/      Linux only: node process, board process, saving, Vulkan backend, streams (NVENC), DaVinciProcess
           and its compositor, the agent process with Clang-REPL, the code process, connectors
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
- [x] **M1 World.** 64-bit ids (device + counter, never reused, saved with the board; looked up through a slot table, see Decided); type registry with field layouts and versions; the hybrid store (archetype tables, sparse pools, per-column dirty bits, parent links that never fragment); everything allocated from one arena that can live in shared memory at a fixed address; queries, systems in registered order, observers and events, deferred structural commands, `copy`; bulk column operations. Tests, and the 15 store workloads against the prototype's numbers.
- [~] **M2 Authority and sync.** Reopened 2026-12-08: the audit found it does not match the design (see "Design fidelity" below). "What each iPad holds" and state sync by cells were never built; they are built with M5. Shaders in the join sequence come with M6. Framework components (placement, logic, render, authority, audience, per-viewer overrides); owner write numbering; requests and their results; the move handshake with authority numbers; structural changes; live sync per element (latest value only); state sync by hashing changed cells; what each iPad holds (view plus margin, owned, ancestors, pinned); viewer elements and joining; presence; payloads by content hash with reference counts; a loopback link and a TCP dev link. Scenario tests with one node and three simulated iPads.
- [x] **M3 Saving.** Also the node executable (`davinci-node`): a node process that starts the board process, and starts it again from its save after a crash, for each board that is opened, saved continuously, served over QUIC. Journal of every step plus snapshots; run id; load replays the journal; change history with who made each change; entities code marks as not saved.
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
  owner-decides hook; SyncRules' drop-all becomes one such policy. Superseded 2026-12-08 by "Writes and events"
  below: stale and offline writes are re-checked against Access on arrival; live values dropped; the rest applied
  if Access allows, otherwise dropped with a notice event. No request, no owner-decides hook.
- Access (approved by the user 2026-12-08, "add this in the design doc and I mean it"; doc rev 163, "Where things
  run": "Who may change an element is its Access", the one-writer rule, "The node is the board's home",
  Requests, the lasting device id, Several iPads row 24 and Q16). Survey: scratchpad survey-access.md.
  - Access is a component any element can carry, the board element included. Rights, separate: change the
    element's components, add child elements, remove the element, take ownership, change Access. Each granted
    to the element's owner (the iPad or node holding its Authority), listed iPads, or every iPad.
  - Nearest wins: an element without Access uses its nearest ancestor's (Godot process_mode INHERIT). Enforced
    Access applies to every element below it and cannot be overridden there; of several enforced, the highest
    wins (Group Policy "enforced"). Code can always ask where effective Access comes from; a recursive "stamp
    this subtree" helper is a tool, not the default.
  - Reparenting needs "add child elements" on the new parent; afterwards the element follows its new ancestors
    unless it carries its own Access.
  - Defaults on the board element: an element's owner may do everything to it; every iPad may add child
    elements; the node, as the board's home, may do everything. No separate maker stamp: Authority names the owner.
  - Ownership is per iPad, no person concept; agent code can reassign any element's owner. The iPad's id lives in
    the iOS Keychain, so a reinstalled iPad is recognised (iOS I4). Agent code sets Access through Clang.
  - Enforcement: each device keeps a local, never-synced tag component on every element it may change,
    recomputed when an Access, a parent or an owner changes. Writing systems query only tagged elements, so an
    action on an element the device may not change does nothing (no preview, no message, no network hop). Every
    edit path uses the same effective rule; the node re-checks every incoming write. (Unity Netcode's local write
    check and GhostOwnerIsLocal/Simulate tags.) This also answers the ownership filtering cost item: the tag
    gives a per-table filter.
  - Takes move an element's computation, at rest, when agent code decides (superseded for manipulation by holds,
    see Interactions below; the snap-back rule now applies to hold claims).
  - Requests shrink to two uses: edits where Access lets an iPad ask the owner, who stays in charge; and timing
    leftovers (offline edits, writes in flight across an ownership or Access change). Offline changes are
    re-checked against the current Access on arrival. Stale writes go on this same request path. (Superseded
    2026-12-08: requests are gone; see "Writes and events" below.)
- Interactions (approved by the user 2026-12-08, "lock it in"; doc rev 182, new "Interactions" section after
  Input, plus consistency fixes across the doc). Survey: scratchpad survey-interactions.md, sections 0-8.
  - Four layers: affordances are ordinary components (Draggable, Resizable, Rotatable, Erasable...) with settings
    (axes, limits, snapping, where the response runs, the components a hold may write), synced and saved under
    Access, added by agent code through Clang; recognizers are the existing input routing and gesture arena on
    each iPad; the interaction in progress is a hold plus phase events (began, changed, ended, cancelled,
    refused); the result is ordinary component writes as one undoable change. Resize and rotate are a drag on a
    handle element whose response writes its parent; erase is a one-touch hold per element hit; text editing is a
    long hold.
  - A hold is not ownership: Authority = who computes and writes; a hold = who is manipulating now. Holds are a
    Holds component on the iPad's own viewer element, written only by that iPad, never saved. One writer per
    component at any moment: a hold writes only the components its affordance lists (Placement for drag, resize,
    rotate); the owner writes the rest, and its writes to held components wait until release unless agent code
    cancels the hold. At release the owner's queued writes are rebased onto the holder's final values, never
    replayed. Constraints (limits, snapping) are data the holder checks locally; the owner never corrects at
    release. Undo of a held interaction reverts only what the hold wrote. While a hold lasts, anything the owner
    derives from Placement (child layout, the rendered frame) lags by one round trip. Precedents: SpatialOS
    per-component write access, Unity Netcode per-variable writer, Photon input vs state authority, RDP RemoteApp.
  - Claims: at touch-down, usually granted within the touch slop; the node arbitrates, first to arrive wins; the
    loser's local motion glides back (the only live visible correction). Ownership moves only by handoff at rest,
    when the computation should move (agent code decides); iPad-to-iPad handoffs go through the node. Remote
    motion is shown through a short buffer keyed by step.
  - Node-rendered elements: the iPad moves the element's streamed surface locally every frame; for resize and
    rotate it reprojects the last frame until one tagged at or after the latest Placement's step arrives.
  - Defaults: agent-made elements sit under an element whose Access lets every iPad change them; an iPad's own
    elements stay protected; agent code can change either. Built-in interactions run locally on the iPad; custom
    ones run on the node with the iPad predicting, until agent code runs on the iPad (I6). Nothing is drawn by
    default (no outlines, held marks or remote cursors); the refused event is there for later feedback.
  - Locks are enforced Access; only an iPad with the change-Access right removes one.
  - Doc consistency fixes (rev 182): one writer per component (Where things run, Speed, Writes); authority
    sentence; Access "take ownership" clarified and agent-made default; touching node-simulated content and Q3 now
    use a hold, not a handoff; node-home take sentences; scenario 22; several-iPads rows 24 and 26, mechanism 5,
    the closing paragraph and Q16; presence not drawn by default.
  - Requests for agent code were replaced by writes and events (below); settings in the board were deferred.
- Writes and events (decided by the user 2026-12-08; doc rev 196, Time and order: "Writes reach the owner;
  nothing is answered" and "Events", replacing the Requests bullet). Survey: survey-interactions.md section 9.
  - Requests are gone from the library. Agent code reads and writes components, creates and destroys elements,
    changes ownership (a handoff at rest that moves computation) and sets Access; holds come from interactions.
  - A write applies directly if the writer owns the element; if Access allows it, it is routed internally to the
    owner and applied there, ownership unchanged; if Access does not allow it, it is refused locally (the call
    returns false) and nothing is sent.
  - Events are the one other path: ordered, lossless, step-tagged, like input events. Code emits them; systems
    react wherever the element lives. They cover intents applied against current state ("add 1"),
    all-or-nothing changes across several elements applied by one system, one-off effects, and notices such as
    a write dropped because its element is gone. Nothing is answered; results come back as component changes or
    further events.
  - Removed: the owner-decides hook, request outcomes (applied/refused/gone), base versions, deadlines and
    previews on requests. Policy is Access, which agent code changes at any time; checking after the fact is an
    observer.
  - Framework rules: pending routed writes are merged to the latest value per component and applied in each
    writer's order; a component the owner recomputes every step needs a hold, not a routed write.
  - Stale and offline writes are re-checked against Access on arrival: live values dropped; the rest applied if
    Access allows, otherwise dropped with a notice event.
  - A routed write shows on the writing device only once the owner has applied it, so it never snaps back;
    manipulation stays instant through holds.
  - Precedents: Figma, Firestore rules, Unity Netcode per-variable writers, SpatialOS; Croquet for events.
  - Doc fixes (rev 183-196): Requests bullet replaced by two bullets; "Moving an element" stale writes; the
    one-writer rule (write routed to the owner); Access "Checked locally" (allowed writes routed to the owner);
    delete bullet (dropped with a notice event); node restart (routed writes waiting are saved); scenarios 16,
    19 and 22; Q14; claim "granted" instead of "answered"; Deferred gains the two items below.
- Deferred to the next version (decided by the user 2026-12-08; doc rev 196, Deferred), with the DaVinci process
  and connection layer, not the library: settings and policies in the board (sync timing and save settings as
  board components); "an iPad joined" as an event (the "viewer joined" observer stands until then).
  In v1 the snapshot frequency, save rate and move deadline are node settings; StepRate is already read from the
  board element (root); SyncRules' drop-all is superseded by the Access-based stale handling (Writes and events).
- Doc consistency audit of rev 196 (scratchpad/review/doc-consistency.md, 47 findings), wording-only fixes applied
  in doc rev 197-288: rows 22 and 24 limited to agent-made or opened elements; reshaping converted per owner
  (row 15, step 5); a node-rendered game has no live sync; one name, "the board process" ("the code process" since 2026-12-26), with the
  harness outside sending C++ through the Clang CLI (Q13, tables); the authority number rises only when the owner
  changes; Q7 settled in rows 22 and 25; "only visible correction while a touch lasts", apart from prediction's
  smoothed resets; Open questions point to what is still open and Deferred; "hold" kept for interactions only
  ("has loaded", "keeps", "carries", "controls" elsewhere); stream and sync terms per Fixed parameter 10; "user"
  becomes "iPad"; one "board step"; "at rest" defined (no hold active); built store's CI numbers in the store
  paragraph, prototype table labelled; "(being measured)" and scenario 12's "Measuring" removed; joins already go
  out under the frame budget; Q11 and measurements: GPU on Kaggle and the node machine, never the laptop; owner
  writes made offline can be refused on return; dropped writes reported as notice events; deferred settings are
  node settings in v1; a recomputed component is changed by an event the owner's code applies or by moving
  ownership; one meaning of "event"; "the DaVinci process and connection layer" defined; added: memory comes
  back after a peak (method by survey) and the per-platform address reserve (1 TB node, 8 GB iOS, entitlement).
  Held for the user (not applied): erasing, scenario 4 HUD remapping, undo, hold grants and disconnect, custom
  interactions predicting before I6, take versus move and the "take ownership" right, events outside Access,
  deleting elements one doesn't own, which iPad id Access lists. (All nine answered, see the next entry.)
- The nine audit questions (answered by the user 2026-12-08; doc rev 289-314):
  1. Erasing: erasers are ready-made tool elements on the iPad, Freeform-style, each kind a component: an object
     eraser removes whole elements, a partial eraser cuts strokes. On the iPad's own elements they apply locally.
     On an element another device owns, where Access allows, a whole-element erase is a delete routed to the
     owner, and a partial erase is a "cut" event to the owner, whose ink code reshapes the stroke from its pen
     samples. The tool palette's UI is designed later, with the iOS work. (Doc: Interactions.)
  2. Structural changes are writes: delete, add a child and reparent follow the routed-write rule under Access's
     remove and add-child rights. (Doc: Writes bullet; Identity, delete bullet.)
  3. Events follow Access: sending an event to an element needs the right to change it, checked locally and
     re-checked by the node. (Doc: Events bullet.)
  4. Holds: an iPad writes its claims in its own Holds component; the node records grants in a component on the
     board element that only the node writes; when an iPad disconnects, the node ends its holds. A resize or
     rotate hold is recorded on the handle and writes the handle's parent (audit finding 18). (Doc: Interactions.)
  5. Ownership has one word, "move". The Access right is "move ownership", allowed by default to the owner and
     the node; iPads no longer take, holds replace takes. Ownership moves only when computation should move, as
     code decides: library defaults first, replaceable by agent code. The library's general moves: a new element
     is owned by its creator; a ready-made element kind can declare where it computes (ink on the drawing iPad, a
     heavy 3D view on the node); a disconnected iPad's elements move home to the node after the move deadline;
     agent code moves anything once agents exist (M9). Audit finding 12 applied: two settings (logic, render),
     authority follows logic; moving logic moves ownership (all three steps), moving only rendering uses steps 1
     and 3. (Doc: Where things run, Access, The node is the board's home, Writes, Claims, rows 1 and 19,
     scenario 19, Q14, the library bullet.)
  6. Access lists iPads by their device number on the board, kept stable through the Keychain id. (Doc: Access.)
  7. Custom interactions: until I6, built-in interactions (drag, resize, rotate, erase) run locally on the iPad;
     custom ones run on the node by default and the iPad shows the node's result; agent code can change this.
     (Doc: Interactions, Defaults.)
  8. Undo is the agent's job (Q4). DaVinci groups each hold's changes in the change history so agent code can
     revert exactly them; the "undoable change" overclaim is removed. (Doc: Interactions.)
  9. Scenario 4: the button mapping is data the input path applies and agent code sets; input to apps never runs
     through agent code. (Doc: scenario 4.)
  Also: "Moving to another parent" renamed "Reparenting"; Q13 and row 18 say "the board process" ("the code process" since 2026-12-26).
- Open decisions, all approved by the user 2026-12-09 (doc rev 334-357; each checked by the coordinator as proven
  in production or the most flexible general option):
  - Rendering, draw order: Placement gains an order key, a fractional index within the layer with ties broken by
    element id (Figma, tldraw, Excalidraw); bring-to-front rewrites one key. The renderer turns keys into dense
    ranks per layer and draws all built-in 2D kinds from one ordered list through one pipeline that branches on
    kind; batching by kind with overlap analysis (Skia Graphite, Rive) is a later optimization.
  - Ink outlines drawn by glyph-style coverage, the text path (hb-gpu, Slug), gated by a measurement of thousands
    of strokes on CI or Kaggle; fallback a cached triangulation per stroke (Rive). A see-through stroke that crosses
    itself shows the overlap once by default (PDF, tldraw, Excalidraw); accumulation is a later blend setting.
  - iPad shaders: Metal source made on the node by Slang -> SPIR-V -> spirv-val -> SPIRV-Cross -> MSL (Godot,
    MoltenVK, bgfx, SDL); both compiler versions pinned and in the shader hash; no pointers and no float3 buffers
    in iPad shaders; CI builds every shader both ways and runs test scenes on macOS Metal; Metal Shader Converter
    watched.
  - Input defaults (named settings agent code can change): hit order follows draw order; an element without input
    rules stops the touch, empty space goes to the board element; a reserved escape gesture always works (default
    one iPadOS doesn't intercept, being checked by the input agent); only the Pencil draws, fingers and mouse drag,
    resize, rotate (Freeform); the active tool lives on the iPad's viewer element; ready-made ink is Erasable by
    default; touches checked against 8 steps of placement history.
  - DaVinciProcess: delegated cgroup (Delegate=yes); stop = SIGTERM + SIGCONT, SIGKILL after the grace (systemd);
    a tree ends with its main process unless its spec sets outlives_main; Linux 5.14+ and glibc 2.39+; one
    compositor process per app in the app's cgroup (gamescope, cage); wlroots 0.20 pinned as a subproject; one
    output per app with fullscreen buffers passed straight through; a desired-state component the node
    reconciles (Kubernetes), reset to not running when a board loads.
  - Text: Thai, Lao, Khmer and Myanmar word breaks deferred with the non-Latin font work; a stored layout this
    build can read is drawn as stored, the owner lays out again only what it can't read; a direction setting
    (Auto, LTR, RTL) and Start/End alignment (CSS, Flutter, Android); layouts pushed as render data.
  - Also applied from scratchpad/doc-pending-edits.md (all entries now marked APPLIED or NO DOC CHANGE): the M9
    agent's built behaviour (code process started by fork+exec and mapping the world first, kernel address
    range check, links per snippet, session takeover at a board step, turn watching), the M7 input agent's
    (dynamic AABB tree, actions placed after intercept, merging only hover/mouse/axis positions, refusal events
    local), the DaVinciProcess supervision text, and the text agent's glyph runs and older-layout sentences.
- Bounds are derived, local data (approved by the user 2026-12-08; doc rev 319: "Derived components are local"
  after the component layers, Framework components, Strokes, Saving "What is saved"). An element's bounds are
  computed on each device from its shape (a stroke's outline) and never synced or saved: iPads compute them for
  what they have loaded; the node, which holds every shape, computes them for board streaming's cells; after a
  saved board loads they are recomputed from the shapes; while a stroke grows its box widens as blocks arrive.
  General rule: derived components are local, using the existing NoSync/NoSave type flags, and maintained by a
  library system from the data they derive from. Precedents: tldraw, Figma, Unity, Unreal, Godot. Why: bounds
  were about 18% of live ink traffic and most of what the node saved per stroke (see the ink measurements).
- State sync sends what the sender knows changed at its low rate; hashes are compared less often and repair losses.
- Text layout is HarfBuzz on both devices, fonts shipped as payloads.
- State sync unit is the cell; each cell's hash covers its children, so the cell pyramid is the hash tree, and
  every iPad holds the coarsest levels.
- Id lookup (user 2026-12-08: "measure, then do it"; measured on CI, see Measurements; doc rev 156, Identity and
  structure, Ids; store paragraph): permanent ids stay the only stored identity. Each process gives a live element
  a recycled local slot; records sit in fixed 4096-slot pages that never move. One id-to-slot table: linear
  probing, at most half full, mixing hash, grown incrementally. Node and iPad use the same structure. Handles,
  query results and the spatial index carry a slot hint checked against the slot's id. Store-internal links
  (kids, parent, pool membership) hold slots; sparse membership is keyed by slot. Replaces the dense per-device
  tables, the iPad hash of whole records and the approved dense/hash switch. Built 2026-12-08 (4964019, 329158a,
  124e45d); the spatial index gets its hints when it exists (M7). The id window on new ids now goes by role: the
  node bounds its peers' counters, an iPad (which holds part of the board) does not, as before.
  Review fixes (1774c84): a kept Kids range ends instead of yielding other elements after a slot is reused;
  children() is exact for any change made in its callback and yields handles; Store and World take a Handle in
  every per-element call (an Id converts without a hint); World::write looks the element up once.
- Table growth (closes the divergence found 2026-12-08; doc rev 164, store paragraph): table columns, their ids
  and slots, and pool arrays are heap blocks up to 256 KB, then move once into an address range the arena reserves
  from the top of its address space, and grow there as pages are first written, so columns stay contiguous. A
  range is at least 1/256 of the arena's reserve; an array that outgrows it moves to one four times larger, and
  with no address left it goes back to the heap. Ranges keep to the top half of the reserve and an eighth of it
  clear of the heap. The id table touches its next size at 256 bytes per change from 3/8 full, so a switch never
  waits on page faults; between 3/8 and 1/2 full it holds that table too (about 40% of board sizes). zero()
  replaces whole pages on every platform. The reserve is per platform and checked at start: 1 TB of address on the
  node and macOS (a column grows in place to 4 GB), 8 GB on iOS; a world reports when it got less than it asked.
- Memory after a peak (user 2026-12-08: "reuse the lowest free slots first so live elements pack at the start and
  empty pages at the end go back to the system; survey before building"; survey in the session scratchpad,
  survey-memory-return.md; doc rev 316, store paragraph, and rev 322, Ids; measured on CI, see Measurements). New elements take the
  lowest free slot from a six-level bitmap (1 bit per slot), which replaces the LIFO list. Memory that has held
  nothing for 120 board steps goes back at the end of World::step, at most 8 MB a step, counted in whole 2 MB
  pages:
  - record pages, 16 at a time, in one 2 MB range with huge pages;
  - pool membership pages, one 16 KB page at a time, in 2 MB ranges kept to small pages, so a sparse pool never
    commits a whole huge page and a scattered survivor keeps only its own page;
  - whole 2 MB pages of table columns and pool arrays above the most entries they held after the step a give-back
    was queued in. Large tails go back top down over several steps;
  - id tables that a resize dropped, after the same 120 steps. A resize takes a dropped table of its size that is
    still waiting before it reserves new address (a growing table clears it at the touch rate); tables of 2 MB or
    more come from ranges, reused by size, and a range's free-list link lives in the heap, so listing it commits
    none of its pages again.

  The waiting queue holds at most one entry per unit, table or pool, in step order. Given-back record and membership pages
  leave the page directory, so a hint never reads one (on the shared arena a read would fault a page back in), and
  the page returns at the same address when used again. The calls:
  - Linux private memory: MADV_DONTNEED.
  - The shared arena: MADV_REMOVE.
  - Apple: MADV_FREE_REUSABLE, then MADV_FREE_REUSE before the page is written again.
  - Memory that goes back to the arena's own free lists (freed blocks, released ranges, dropped id tables) gets
    fresh pages on every platform, so whoever takes it next needs nothing.

  After a peak, the page directory, the free-slot bitmap and the tables' change bits stay, about 1 bit per slot or
  row. A board that shrinks by scattered deletes keeps the pages its survivors sit on, and lowest-first reuse packs
  them as new elements arrive.

  The id table resizes a few buckets per change and, on idle steps, under the give-back budget (doc rev 322, Ids):
  - A shrink moves buckets 4x faster, at most 32 per change.
  - The next shrink starts in the change that empties the old table.
  - On a step with no inserts or erases, a resize goes on at 128 bytes of budget per bucket moved, so a shrink the
    deletes left unfinished still ends.
  - Per-change rules alone left up to 1.6 GB at 10M (scratchpad idsim.py), and a shrink stalled at 262,143 live
    kept 32 MB (second review).

  Built 2026-12-08 (11bdba4, 736f289, 0c28d4c; budget ba3346c). Review fixes (scratchpad
  review/review-memory-return.md, 886f944 and 495e950):
  - the real cap;
  - the tail peak;
  - the 120-step wait for dropped id tables;
  - one queue entry per group;
  - fresh pages for the free lists on Apple;
  - membership pages in their own ranges.

  Second-review fixes (probe scratchpad memrev_probe2.cpp):
  - idle-step resizes;
  - membership pages back one by one;
  - waiting tables reused;
  - the pace capped at 32;
  - the queue kept in step order;
  - range links in the heap.
- Ink keeps its pen samples (confirmed by the user 2026-12-08; reverses the outline-only decision; doc rev 150,
  Rendering, Strokes). The outline
  stays the render data; the samples (x, y, pressure, time offset; tilt, azimuth, roll when reported) are a
  second payload hash on the stroke, never pushed, fetched only when code asks. Restyling or erasing reshapes
  from samples and stores a new outline. Nothing on the iPad link.
- Ink encoding and live strokes (measured on CI, see Measurements; doc rev 156, Rendering, Strokes): samples and
  outline points share one codec. Fields are quantized (positions 1/64 pt at the drawing zoom, pressure 1/1024,
  time 0.01 ms, angles 1/2048 rad), predicted from the one or two values before, and the residuals bit-packed in
  blocks of 16. That is about 3 B per sample (5 with tilt) and 2 per outline point, and about 0.26 GB of samples
  per million strokes. While drawing, the settled outline grows the outline payload in whole sealed blocks of
  16 points. Old bytes stay a prefix, so payload extension sends only new bytes, and the same blocks are stored on
  disk. The unsettled end goes live, and zero packing makes it cost only its used part. No chunk child elements.
  Built 2026-12-08 (f92ea3a; review fixes abffc9a, b30492f, 8e3144b; see Measurements, "Built ink"). Erasers wait
  for stage 2:
  - `dv::packed` (core) is the codec for any growing list of numeric records, over a schema (each float field's
    offset and step). A stream is a header (fields held, the stream's own step) and blocks of up to 16 records in
    one of four lanes; each lane predicts from its own last two values, and a lane's first value is written as its
    difference from the record before it. Added blocks leave the old bytes a prefix. Values that are not finite or
    too far off are refused on encode; a peer's stream must name known fields, carry a step in range and decode to
    finite values under a record limit. Ink keeps only its two schemas.
  - The pen samples are a field of the stroke, `Stroke::samples`, on request beside the pushed outline
    (`DV_DELIVERIES` gives each payload field its own delivery): x, y, pressure, time, plus altitude and azimuth or
    roll when the `ink::Pen` reports them. Sealed in blocks of 16 as the stroke is drawn, so the drawing device and
    the node save them as it goes.
  - The outline payload's lanes are the settled left and right sides, then the rest of the polygon before and after
    the reversed right side. Whole blocks of 16 settled points per side extend it while drawing; the finished
    outline appends the rest, so the sealed blocks stay its prefix (packed anew when the finished polygon does not
    keep them, such as after code restyles mid-draw).
  - `ink::Unsettled` holds the packed unsettled end in a fixed 2 KB buffer, synced live and never saved. It names
    the sealed points per lane it follows and joins only onto exactly those (`packed::join`).
  - Shaping uses samples as they are kept, so reshaping stored samples gives the same outline.
  - An unfinished stroke carries a saved tag. Its owner finishes it from the samples it holds; an iPad without them
    hands it to the node; the node takes home one whose iPad has been away 30 s (stage 2's move deadline replaces
    this) and finishes it. Nothing is deleted except a stroke with no samples anywhere, reported.
  - The library's live rate is 60 Hz; finishing removes only the library's own live policy.
  - On disk the blocks are stored once, as extensions in pack files (see Decided, "Payload packs").
- Payload packs (asked for by the user 2026-12-08; survey scratchpad survey-payload-store.md; doc rev 321, Saving,
  Payloads; built c0c1c43, f72d692): payloads are records appended to one pack at a time, each with its hash and a
  CRC32C; a full pack (32 MB) is sealed behind a sorted, checksummed index that is mapped, not loaded. An extension
  of a payload in the same pack is its new bytes and a base reference; chains are capped at 32 and never cross
  packs. The writer makes a batch's payloads durable with one fsync before the journal records that name them.
  Collection rewrites the oldest sealed packs past 50% garbage into one, writes a kept version whole once the
  versions before it go, and deletes packs with nothing kept; its swap is refused if a record named a dropped
  payload meanwhile. Open cuts a torn tail, finishes an interrupted rewrite and packs loose files from older boards.
- Review of the ink rework (scratchpad review/review-ink.md), each finding and its fix:
  - H1 recover deleted a stroke on a fresh-world rejoin: never deleted; finished where the samples are (abffc9a).
  - H2 a finished stroke reached viewers without its end: an iPad applies a step's changes to an element with the
    pushed payloads they name (doc rev 320, Sending) (b30492f).
  - H3 a live end joined onto older blocks: it joins only onto exactly the blocks it follows (b30492f).
  - M1 unfinished strokes after a node restart: a saved tag finds them; the node takes home and finishes orphans.
  - M2 every version on disk whole: payload packs. M3 half-decoded outlines: nothing is drawn. M4 copies mid-draw:
    finished by their owner. L1-L4 zoom, non-finite values and peer data: held and validated in `dv::packed`.
    L5 reported once. L7 live rate and policy. L8 empty strokes removed. L9 counts clamped (8e3144b).
  - L6 decoding on every outline() call: still open; the renderer (M6) keeps drawn geometry per version.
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
    takes and moves, all or none; who may take is set by Access (replaces the ownership-mode presets, see Access);
    requests with base versions, deadlines and previews (removed 2026-12-08 with requests, see Writes and events);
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
    code process maps the store first or starts by fork; arm64 address bits checked at start. (Sparse
    membership keyed by slot goes with the ids decision.)
  - Text (Rendering): runs by script and direction, bidi and UAX #14 line breaking before M6's Noto work; a
    layout version; glyphs drawn by DaVinci's renderer on both devices; COLRv1 colour emoji.

Done in the working tree (audit items): two-hop record lookup; ids and device numbers never reused, saved; parent
gone event with a replaceable default; one payload store per world, refcounts rebuilt on load, sweep over
candidates only; text layout only for changed text; change collection proportional to changes; bulk operations on
world columns that mark changes; one-line comments; step rate set by code; placement mask; element references with
board id; video component; ink per the design; node opens the library; saving off the step thread; payload files
removed when nothing kept refers to them; layout mismatch converts by field name or reports, never aborts.

Done (sync, 2026-12-08; built against doc rev 164 and since superseded: the design is now one writer per
component, and requests are replaced by routed writes plus events): one writer per element (explicit writes by a
non-owner become requests); every request answered (results name id ranges for merged Sets); the node's held requests are saved elements; an offline iPad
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

Done (review of c22bd79, 2026-12-08; doc rev 153):
- An iPad's own deletes stand: the node never sends a device the elements it made unless it holds nothing; a
  device's deleted ids are never re-created from a peer; the merged outbox keeps every delete.
- Welcome resumes numbering from what the node applied (batches and messages) and acknowledges what is on disk;
  per-device counts live in memory, so a replaced link's last batch is counted before the new Hello is answered.
- Peer input is checked before it reaches the store: id counters (zero, deleted, past a window), chunk sizes,
  payload sizes, hashes, truncated values.
- The node's messages use the same MessageLog as the iPad's; numbering resumes past what the iPad applied after a
  node crash. The iPad acknowledges node messages, and saves its step cursor, only once its world has them on disk.
- Races fixed: the session writer's starting mark, and link callbacks that outlive the server.
- Lanes are real: input and messages first within budgets; live newest-only and dropped while a link has not
  drained; payload chunks only into drained capacity, payloads in turns. Structure, whole elements, snapshots and
  catch-ups go through the frame budget (the join is streamed under it).
- Value steps are compared per component.
- Payload delivery is a per-field registry setting (pushed, on request, pulled when drawn), declared by the type,
  changeable on the node, sent to iPads and saved. Ink outlines are pushed; pen samples are on request, synced and
  saved on the node, and kept on finished strokes (folded into one payload).
- Transient is gone: presence is LiveSync + NotSaved + the library's Presence, which the board's home takes back
  and deletes once its owner disconnects; a take or move of an absent owner's element completes from the node's copy.
- StepRate and SyncRules are read from the root (framework `Root`); live intervals follow it on both ends.
  (SyncRules' drop-all is superseded by the Access-based stale handling, decided 2026-12-08.)
- Shared code: live frames, live gaps, payload prefix, resume and serve, the hash backstop, one tree walk for
  snapshot and catch-up. Every size is a Timing setting. Client state is in named structs.

Done (re-review of 9e41c86 and a9ede98, and the simulation, 2026-12-08):
- Deletes are tombstones, never inferred from a counter: the node keeps its own delete record, an iPad the deletes in
  batches the node has not applied (the node names its applied count in every StepBegin).
- Hello carries both counts of node messages (applied, for numbering; saved, for acknowledgements). Messages are numbered
  when they first go out, so a restored or fresh device never reuses a number the other side applied.
- Lanes: input, messages, live, then bulk in drained room, with the kernel's unsent bytes counted (TCP_NOTSENT_LOWAT);
  snapshots and the backstop go through the drained budget; a step larger than the backlog goes on an empty link.
- Snapshots resume: StepEnd carries the resume point, Hello returns it, changes since the base follow as a catch-up.
- Presence returns to the iPad that reconnects inside the take window; a take from an away owner completes once what it
  sent is on disk; answered or retargeted requests leave the message log.
- Found by the simulation (`tests/simulation_test.cpp`, 200 seeds per commit, a nightly soak on GitHub):
  changes made in publish hooks were lost; requests behind a move or on a deleted element never finished; a request
  was decided twice across a node restart (owners now answer a repeat from their unacknowledged results, and the node
  keeps answers that outlive its run); repair ranges dropped elements whose take was in flight; payloads arriving after
  their reference were never saved, and a restarted node never pulled what it lacked; device numbers could be handed
  out twice after a crash; ids and request numbers repeated after a crash (now skipped past, durably); a wiped device
  was never asked again; requests a node applied never reached their requester; authority numbers rolled back by a
  node restart refused the owner's writes.
- Lane::Input waits for M7's Pencil input stream; nothing writes it yet.

Done (stage 1 closed, 2026-12-08; doc rev 316):
- Found by the soaks on GitHub: a move ask this view had not caught up with, or for an element not here yet, waits
  for it (298809c, a899a60); who owned an element is kept past its delete, so an offline delete is sent; a move whose
  element already arrived or went elsewhere finishes or follows it; after a crash the node skips only its own ids
  (f477c6d); merged requests keep their numbers rising (3b0f68d); the id window is 2^36, room for repeated crashes
  (43fd127).
- Rev 316 replaces requests with routed writes and events, and takes with holds, so the simulation's default mix and
  the nightly soak run the session layer: numbering, tombstones, catch-up, snapshot resume, lanes and backpressure,
  the offline outbox, crashes and restarts, NotSaved elements, fresh worlds on the same key. Requests, takes and moves
  run only with DV_SIM_OWNERSHIP=1 until stage 2 replaces them (9dd4558).
- The re-review probes are unit tests: NotSaved through a node restart, an iPad restored from an older save, a live
  value every step beside a large payload (42e17de).
- Closing soak, default mix: 28,052 seeds on Linux and 5,315 on the M1 runner, none failed (run 48088329534).
- Numbered messages carry only requests, results and releases today, so the default mix soaks batch numbering but not
  the message log; events take that lane in stage 2 and join the default mix then.

Done (stage 1 closed again, 2026-12-11; doc rev 409, "Sending", "Saving and recovery", "Identity and structure"):
- Soak seeds found after the first close, each fixed generally:
  - 9001198 and 2: writes lost after an iPad restarts from its save. The session file keeps the board's type numbers;
    the Welcome carries the node's last applied seal and the iPad seals past it; taking the node copy of its own
    element, an iPad lays its queued, unapplied writes over it (23baec5).
  - 14001593: a returning iPad's catch-up missed what changed in the first node step after its last (c6dac5b), and a
    placement no own element sits under any more goes after a catch-up as it would live (4a500e4).
  - 17001465: a write made in the tick an iPad reconnected was lost under the node's copy; own writes not yet in a batch
    go over any node copy the iPad takes (c6dac5b).
  - 23001322: a parent an iPad names in a write is one it holds: the node anchors it while hidden and sends its delete
    if it is gone, so an iPad's placements always end in a node anchor or a delete (5e0236c, fcc08d5).
  - The simulation oracle: a node crash keeps only what the node held at its durable step (2a6e319).
- Code quality: dead code, named constants, shared iPad and node session code, one Stage per peer (3b2c57e).
- Closing soak, default mix, on fcc08d5: 16,558 seeds on Linux and 8,620 on the M1 runner, none failed
  (run 48700566212).

Still open from the doc (not built yet): additive per-viewer cell hashes (M5); move deadlines (stage 2); Timing as
replicated root settings (waits on the policies decision). The ink stage is built (see Decided, "Ink encoding and live
strokes").

Next sync stages:
- Stage 2 (doc rev 316): Access with its local tags; writes routed to the owner plus events, replacing requests;
  holds replacing takes; moves at rest by handshake, with deadlines and group moves; stale and offline writes
  re-checked against Access. It replaces the request, take and move-ask code.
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

Patchwork audit of 87559b2: no instance-specific code in the framework. Its findings, as general mechanisms
(2026-12-08: the request, owner-decides and "gone" items are superseded by Writes and events; policies in the
world and "viewer joined" as an event are deferred to the next version, see Decided):
- Policies live in the world, where the code process running agent code can reach them: request decisions and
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
- Finishing a stroke reaches others in one piece: the finished outline extends the sealed blocks the viewer holds;
  tested over a node and two iPads, where the viewer reads either the drawing or the finished stroke at every step.
  Under a backed-up link the last extension waits behind bulk traffic, and until it arrives the viewer draws the
  sealed blocks without the end.
- Unfinished iPad-owned strokes stay visible from their sealed outline blocks without the unsettled end, and are
  finished after join too.
- Store::children stays safe when the callback deletes children (hashed index moves entries).
- Each unbound C++ type gets its own placeholder id; observers registered while unbound fire after rebind.
- Type versions: the retired flag is saved; the chain survives reload and join; registering an earlier layout
  converts; a failed reshape never applies queued writes of the dead type; integer conversion stays exact.
- State sync hashes values in the newest layout, so a reshape with an offline owner does not loop resends.
- Saving: payload files written during a collection are protected; I/O errors stop the journal and are
  reported, never leave torn records followed by good ones; load checks for step gaps.
- ink::outline validates counts that come from peers.
- Node id tables under churn: superseded by slots plus one id-to-slot table (Decided, doc rev 156).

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
- Bounds of a growing element (found by the ink measurements): a stroke being drawn writes its Placement every
  step to widen its bounds, about 4.7 KB per stroke on the wire and in the journal, more than its outline. General,
  not ink-specific: any element whose bounds grow each step pays it. Candidates: the per-component save rate and
  the live lane for Placement while it changes, or bounds derived by the receiver from the data it already holds.
  The doc does not decide it; waiting on the user (survey 2026-12-08). tldraw, Unity, Unreal, Godot and Figma derive
  bounds from geometry the receiver holds and never sync them; Excalidraw stores width and height and resends them
  with every point, the cost seen here. Fat margins (Box2D, Bullet, Godot's cull margin) are used locally inside the
  index that reads the bounds, never on the wire. Recommended: bounds derived on each device from the element's
  render data, with a local margin; the risk is a reader without that data (node-side culling, a journal reader).
  Decided 2026-12-08: bounds are derived, local data (see Decided; doc rev 319). Built (cb035d8): a framework
  `Bounds` component (NoSync, NoSave) that the library derives from each kind's shape when it changes, when a payload
  it needs arrives, and for every element after a load; `Payloads::held` reads only what the device keeps. Measured
  (runs 48095567567 before, 48096249085 after, same runners): live 60 Hz to a viewer 22.3 to 18.3 KB/s, at the
  library default 34.1 to 28.2 KB/s, drawing iPad to node 31.6 to 27.7 KB/s, node journal 6.33 to 3.37 KB/stroke.
- Generality audit after c22bd79: scratchpad review/audit-generality.md (top five: policies and settings in the
  world; applied or refused(reason); Audience synced plus held sets; split Transient; per-field delivery and
  importance x age).

Survey outcomes (all four in, 2026-12-08). Nothing in the design needs replacing except as marked.
User's answers (2026-12-08): ids, measure the candidates and build the winner; ink, keep samples and find the best
encoding and streaming by experiment (samples confirmed); stale writes, approved (live = the components in the
element's LiveSync list, declared by code, not measured); library types, agreed; refinements, all adopted. The
node is the board's home: it holds the saved copy and completes timed-out moves from it.
Measurements run on CI runners (Linux x86, Apple-silicon macOS) and later the node machine, never the laptop.
Ink, stale writes, library types and the refinements are in Decided above (doc rev 151). Still open from the
surveys:
- Ids, ink encoding and the live-stroke carrier: measured and decided (Decided above, doc rev 156); the id index is
  built (see Decided).

Surveys (2026-12-08): every decision is checked against deployed systems before it is built or kept.
Results land in the session scratchpad as survey-ids-store.md, survey-sync.md, survey-authority.md and
survey-saving-ink.md; adopted changes go to the user, then the design doc, then code. All four are in and
adopted into the doc (rev 151); the sync rebuild builds them.
- [ ] **M5 Board streaming.** Cells in a pyramid of levels, stand-ins for coarse levels, load and keep radii, prediction, per-frame budgets, never blank, disk cache by hash. Simulated pan and zoom over 1M strokes. The join is streamed nearest first, so a large board never hits the dev link's 64 MB send limit.
- [ ] **M6 Renderer.** The render description (render graph as data, world bindings); Slang to SPIR-V and Metal source; the Vulkan backend (headless, RGBA, premultiplied, linear Display P3); GPU-driven culling for the ready-made elements. Text: fallback between fonts, Noto fonts for scripts Inter lacks, colour emoji. Image tests on llvmpipe.
- [ ] **M7 Input.** The ordered, lossless input stream; routing in the core (capture, hit test through the spatial index, stop / pass / ignore, gesture arena, phases, input actions in contexts, focus per iPad, content not loaded yet).
- [ ] **M8 Node-rendered elements reach the iPad.** Surfaces per element; changed regions through NVENC (HEVC, with alpha); still regions as lossless tiles; encoder session budget and atlas packing; only the visible part; fixed encode size across zoom; temporal layers; reference invalidation and intra refresh; frames tagged with their step.
- [ ] **M9 Agent code.** The world in shared memory; one code process per board (the harness stays outside and sends C++ through the Clang CLI); the step handoff (measured); the code-process API (handles); Clang-REPL at -O2; components registered with layouts from the compiler; systems and observers from agent code; reshaping a component (convert by field name, background recompile, swap at a step boundary); retiring a session; crash and restart; agent code compiled to WebAssembly for the iPad; the Clang CLI tool.
  - AI agents and the harness are not built yet.
  - Agents' C++ is compiled in the agent process (`davinci-agent-process`, one per board), which never runs any of it. The
    code process loads what is compiled and runs it, and holds neither Clang nor LLVM. Every snippet is compiled in a
    forked child, so an error, a missing brace or a crash of Clang costs only that compile. Later snippets know a
    snippet's names once it has started. One that throws or crashes as it starts leaves nothing behind. The compiler
    knows which earlier snippets each one uses, and takes in only those, so its time and memory don't grow with the board.
  - Compiled code is saved beside its source and counts for one build of DaVinci and one kind of processor. A code process
    that starts loads it and compiles nothing. For another build the sources are compiled again while the board steps,
    and a source that no longer compiles gives its author a notice. If the agent process dies, agents' systems run on.
    A snippet that ran once and has finished, or whose systems and observers were all replaced, and that no other code uses,
    is left out: its text stays, and later code that uses it brings it back.
  - A snippet that defines a component of the board with other fields changes it for everyone. All snippets that use it are
    compiled again and started beside the code that runs. Then, between two steps, every value gets the new fields and the
    new code runs in place of the old: fields of the same name keep their values, new ones start with the value the
    definition gives them. If code that goes on running doesn't fit the new fields, or a value would be lost because
    a field's type can't hold it, nothing changes, and the author is told why and whose code it is. A snippet can bring
    replace_system code for the systems that don't fit. Variables of code that was compiled again start afresh, and
    observers hear nothing of the change itself. A component that contains the changed one changes with it. Nothing else
    gives a component other fields: code that has its own idea of them writes nothing to it, and its author is told.
  - Systems of agent code: a snippet's top level adds one with `dv::code_process::system(name, fn, how_often)`;
    it is kept only if the snippet compiled and started. Its behavior is its name in its snippet's text, the same in every process
    that loads the session. On the main node each is a system of the board's world, last in Systems, that runs in a turn
    of the code process: alone in it if it takes the `World`, while short ones that take queries share one. One that
    throws is told once, and so is one that takes longer than a whole step.
  - Code that takes the `World` has the same calls, names and results as in DaVinci's own C++: `system`,
    `system_before`, `system_after`, `replace_system`, `set_how_often`, `enable_system`, `remove_system`,
    `enable_author`, `on`, `on_add`, `on_set`, `on_remove` and `remove_observer` too, by the rules below. When its turn is
    over the board does what it asked of the systems and observers and what else it left, in the order it was written, and
    tells the author what it refused: with the snippet's answer if that waits for the turn, else as a notice.
  - Agent code for an iPad: the same calls with the machine first, `system(dv::Machine{ipad}, name, fn, how_often)`,
    `replace_system` and `on<E>`, from the top level or a turn, put it into that iPad's tree. The agent process compiles
    the snippet, with those it uses, to WebAssembly too. That goes into the list of the tree's systems, which is saved
    and synced, so the iPad runs it also while it is disconnected and has it again when it comes back; the C++ stays on
    the main node. Its name is a string literal and stands for one system or one observer in that tree. The code is a
    function by its name, or a lambda of the snippet, which can't use what the function around it declares, such as a
    `constexpr`; what only the main node can do belongs in another snippet. Each system there has its own copy of a
    snippet's globals, and `every(N)` starts over when the app is opened again or new code arrives, because an iPad stores
    nothing of a board. When a component it uses gets other fields, it is compiled again with the main node's code, and
    the iPad knows the fields before the code. What crashes there or takes longer than 0.1 s is off until corrected code
    is handed in for it, and its author is told; what an agent wrote is off there too while the agent is switched off. An
    asynchronous system stays on the main node. The main node's observer `on_join_ipad` puts DaVinci's own into a new
    iPad's tree; agent code that takes its place must also name `dv.receive_events` and `dv.send_events`, or wires to
    that iPad carry nothing.
  - The code of a system or an observer is a plain function, or a lambda that captures nothing: a code process that
    starts again finds functions by name, but not what a lambda had captured. One that captures doesn't compile, and the
    message says what to do instead: keep the value in a component, or find the entity in the function.
  - What a turn makes (entities, new components, copies, a new order among siblings) is there to read from the next turn
    on. A value written to a component that is there already can be read at once, unless the turn removed the component
    first. So an `on_set` that a turn hands in hears what the same turn makes after it, but not what it writes to a
    component that was there before: it hears the next write.
  - `w.try_write<T>(id)` gives nothing to write when the entity or the component is gone, where `w.write<T>(id)` ends the
    process; `w.single<T>()` is the one entity with a `T`, none if there are none or several; `w.step_seconds()` is the
    measured time since the machine's last step, and 0 in an iPad's first step after its app was in the background;
    `dv::describe(w, id)` is an entity's components and values as text.
  - `dv::order::to_front(w, id)`, `to_back` and `place_above` need no index in agent code: they go to the board process
    as commands, which finds the key among that one parent's children. `dv::order::children(w, parent, f)` gives them in
    their order.
  - What a finger or the pen holds is left alone with `.without<dv::input::Held>()` in the query, not with an `if` in the
    loop: held entities are then never visited, so nothing about them is written or marked as changed.
  - How often a system runs, the same call for DaVinci's own and for agent code: every step unless it says otherwise,
    `once()`, `every(seconds)` or `once_after(seconds)`, and `set_how_often(name, how_often)` later. Seconds are counted in
    board steps at the machine's own step rate, from when the system was added, set or last ran. Counting goes on over a
    restart; time while the main node is off doesn't count. One that couldn't run when it was due runs once when it can.
    One that runs once is removed after it ran and its name is free. Agent code can't tell a system of DaVinci's own that
    no agent replaced to run once.
    `dv::code_process::once(fn)` is such a system without a name. A snippet's answer waits for all the code it runs once
    now, named or not, and brings what that printed, that it threw, or why it won't run. What other code prints is told
    to its agent: when it ran once later, and else when it is something new. That is at most once a second for each system
    and observer. What comes sooner is in the next notice, which holds up to 4 KB of that and says how many more there
    were. What goes wrong is told the same way, apart from what it prints. The last 64 notices of each agent are kept.
  - Several systems at the same time, DaVinci's own and agents': a system is a function of the whole `World`, which
    runs alone, or of the queries it works on, such as `[](Query<Pos, const Vel> moving, Commands& c)`, where `const`
    means that it only reads. Those that don't touch the same components run at the same time, and two that do keep the
    order they were added in, so a step ends the same on every run with any number of threads. What such a system creates
    and deletes it writes into its `Commands`, which are done before the next system that was added after it.
    `query.par_each(f)` splits one big loop. The main node gives its systems the cores that the two pools beside the steps
    leave, and wakes another thread only for 50 us of work; an iPad keeps to one thread. A system starts as soon as those
    it needs are done. Agents' systems that take queries have turns at the same time, on threads of the code process, but
    not beside DaVinci's own: on one thread, and on another for each 50 us of work beside the longest chain of systems that
    wait for each other. A system of 50 us or more has a turn of its own, and shorter ones share one up to that; with less
    than 50 us beside the longest system, all share one.
  - A name belongs to one system. `system` with a taken name is refused, and its author is told who has it.
    `replace_system(name, fn)` gives a system new code, which runs from the next time it is due: it keeps its place, how
    often it runs and whether it is on, and its author is the new code's. Agent code can replace one of DaVinci's own
    too, which is that agent's from then on. DaVinci's own code never runs in its place: not while no code process is
    attached, not after a crash, not while its author is off, and not after it ran once, also not when the board opens again.
  - DaVinci's library is all of its own systems and observers by name, each with its phase and its place in the step,
    whether it runs or not: `World::library()`. One leaves the step when agent code removes or replaces it, and never comes
    back by itself. `w.system("dv.ink.shape")`, a name without code, starts it again at its place, as DaVinci adds it.
    What agent code stopped stays stopped when the board opens again, and what it set on one of DaVinci's own, such as how
    often it runs, stays set.
  - Agent code can't change eight of DaVinci's own in any way, on any machine, and its author is told why: `dv.save`,
    `dv.payloads`, `dv.derive` and `dv.text.changed` have to see every step, `dv.load` reads the board's files, and
    `dv.code_process`, `dv.code_process.observers` and `dv.running` run agent code. DaVinci's own C++ can change them.
  - DaVinci's asynchronous systems are in the library too. One that is stopped ends, and started again it begins from the
    top. `dv.running`, which writes what they handed in, comes after every other system in Systems, also after one placed
    after it. Agent code can stop such a system, start it and switch it on and off, but not yet give it new code or say how
    often it runs, and a turn can't add one yet; its author is told so.
  - A crash, or a turn past its deadline, switches off that code and not the system: new code for it runs at once.
  - `enable_author(agent, on)` switches everything with one author, systems and observers. Agent 0 is DaVinci itself and
    can't be switched off. `World::systems()` lists the systems of all four phases with how often they run, whether they
    are on, their author, and whether their code crashed; agent code reads that list, and the library, as they were when
    the step began.
  - The board's session keeps the snippets, which give the code back, and the systems the board runs of them: name,
    behavior, author, how often and from which step its seconds count, on or off, and whether it replaced one of
    DaVinci's own; and in the same way its observers, wherever code added them. A board that opens again runs exactly
    those, so nothing that ran once runs again, and what was removed stays removed. It also keeps which of DaVinci's own
    are gone and the authors that are off.
  - Agent code's world is deferred (provisional decision 1, on the core's deferred mode): it reads and writes the values
    of components elements already carry in place; creates, deletes, adds, removes, reparenting, copies, types new to the
    board, payloads it stores, routed writes and events go back with the turn's answer as commands, payloads first,
    and the board process applies them as the board's own writes, so Access applies and other devices' entities are
    routed to their owners. New elements have their ids at once, reserved from the board's counter. A struct agent
    code defines is a component laid out by the compiler (the core's compiled-layout lookup, keyed by its C++ name),
    registered the first time agent code uses it, with its source; the board's own types keep their layouts. The
    board process trusts nothing it is sent: ids the code process never reserved, wrong sizes and unsound layouts are
    refused.
  - Observers of agent code: a snippet's top level registers one by name with `dv::code_process::on<E>`, `on_add<T>`,
    `on_set<T>` or `on_remove<T>`, and a turn with the `World`'s calls of the same names, for every entity or, with an
    entity first, for that one, whose end it doesn't outlive; `system` takes an entity in the same way. An observer
    is kept only if the snippet compiled and started; its type is described from the compiler once the snippet compiled and registered
    on the board as agent code's types are. `on_set` hears a value only when it is new or really different, `on_remove`
    hears the last one, and `also_existing` has an observer hear what is already there when it is added, not when its code
    loads again. On the node each is an observer of the board's own world, and what one round of them heard goes to the
    code process as one turn at the round's end (the system `dv.code_process.observers`), one turn for each agent whose
    observers hear it, written as that agent, so what the observers change or send is heard in the next round of the same
    step. Each observer runs named as running, so a crash or a missed deadline switches it off and its agent is told, with
    event_step() the step the event was sent at; one that throws is told once. What happens while there is no code process
    waits, also while the board opens again, and is told in order once there is one; after a crash that is also what came
    after the event that crashed, but nothing for the observer that is off. So by the time an observer runs, the component
    or the entity can be gone. A name belongs to the agent that has it: another agent's observer of that name is refused
    and its author is told, as is one with a name of DaVinci's own, also while that one is stopped, and the same agent gives
    its own observer new code. `w.remove_observer(name)` takes one away, for good. Notices such as WriteDropped are ordinary
    events to it.
  - Shaders of agent code: `dv::code_process::shader(w, slang)` gives a shader for a render description's pipelines. The
    text is a string literal, which the agent process compiles with the snippet to SPIR-V and Metal source; an error in it
    comes back with its line, and the snippet is refused. The bytes are payloads that stay, in memory and in saves, while
    an entity is drawn by a description that names them. An entity whose new description isn't all on a machine yet keeps
    its look there. Where its description can't be drawn, it is drawn as its kind is, that machine sets `RenderFailure`
    on it with the reason, which is never saved, and the agent that brought the shader is told.
  - The code process and the agent process end with the board process through a pidfd on it, watched by a thread of their
    own, so which node thread started them no longer matters (review L5; PR_SET_PDEATHSIG followed that thread).
  - Several iPads on one board: agent code makes an entity once, under the board of any one iPad, and `dv.share` copies it
    under the others'. Each iPad has its copy, and what is written to one of them reaches all. A query meets the entity and
    all its copies; with `.without<dv::share::Copy>()` it visits each once. A tap with a wire to the main node is heard once,
    on the entity agent code made, whichever iPad was tapped; that iPad is `dv::machines::machine_of(w, tap.viewer)`.
    `dv::share::keep_own(w, id)` keeps an entity and all under it for the one iPad whose board it is under, and
    `keep_own(w, id, types)` only those components of it. (`davinci/lib/share.hpp`)
  - Clang CLI limits decided by the user: 1024 clients at once, 64 MB a request, 256 MB of unread answers, one request
    at a time. The node raises its soft limit on open files to the hard limit at start, as Redis does, and serves fewer
    clients, logging why, where the limit cannot hold them beside the node's own 256.
  - World address decided by the user: where the board's world cannot be placed (outside the user address range, or
    already held), the node opens the board without agent code, logs it, and answers every Clang CLI client with the
    cause and `--code-process-world-address`.
  - Known limit: a component can't go back to exactly the fields it had before (the core binds each layout once), and its
    author is told so.
- [~] **M10 DaVinciProcess.** Launch specs; cgroup and pidfd supervision; pause and resume through the freezer; environment, preload and channel primitives; a wlroots compositor per app (xdg-shell, keyboard, pointer, relative pointer and locking, tablet-v2 pen, text-input-v3, dmabuf and shm buffers, Xwayland); app frames into M8 surfaces; input from M7; gamepads through uhid; the Vulkan hook layer rewritten.
  - Supervisor built (`node/include/davinci/process`; survey in the session scratchpad, survey-process.md). The node
    takes over a cgroup systemd delegates to it (checked by systemd's delegate attribute, one node per cgroup through
    a lock), keeps itself in a `node` leaf and starts each tree straight into its own cgroup under `apps` with glibc
    2.39's `pidfd_spawn` (CLONE_INTO_CGROUP). `davinci-launch` then gives the tree its own user, mount and cgroup
    namespaces, with its own cgroup2 view, and becomes the app. A tree is tracked by its pidfd and `cgroup.events`.
    Stop is SIGTERM and SIGCONT to every process, then `cgroup.kill` after the spec's grace. Pause and resume write
    `cgroup.freeze` and report once `cgroup.events` agrees. Limits: memory.max (with swap closed) and high, cpu.max
    and weight, pids.max; OOM kills are reported. A launch spec carries argv (looked up in the app's PATH),
    environment sets and unsets, working directory, log, preloads (a library through LD_PRELOAD; a Vulkan layer added
    to the loader's search path and enable list, never replacing the user's) and channels (socket pairs, non-blocking
    on the node's side; the app reads each fd number from a variable). Trees an earlier run left are killed at start
    and removed without waiting. Tests run real trees in a delegated cgroup, also under ASan and UBSan (CI job
    `process`). Review fixes: scratchpad review/review-process.md.
  - Compositor, first piece: wlroots 0.20.2 pinned and built with meson (`cmake/Wlroots.cmake`,
    `-DDV_BUILD_COMPOSITOR=ON`, CI job `compositor`). `davinci-compositor` runs one app as its child, headless, with
    one output the app fills; each committed output buffer goes to the node on the display channel as dmabuf or
    shared-memory fds until the node returns FrameDone, and Resize, Key, PointerMotion and PointerButton come back
    (`display.hpp`, the seam for M8 surfaces and M7 input). Tested on CI: an app's frame reaches the node with its
    pixels, and a key reaches the app.
  - Compositor input and Xwayland (survey sections 7 and 8): relative pointer and pointer constraints (the iPad keeps
    the pointer position; the compositor reports locks, confinement and its own moves), tablet-v2 pen and eraser
    (`display::pen_tilt` as Moonlight's iPad client and Sunshine; pointer emulation over apps without tablet support,
    as sway), text-input-v3 (the compositor is the input method; apps without it get characters on keys the iPad's
    layout leaves empty), the iPad keyboard layout by XKB names, native multitouch, scrolling, xdg popups, and the
    cursor (named shape or image) sent to the node to draw on the iPad. X11 apps run through a lazily started
    Xwayland that requires the tree's own cookie (a seven-line patch to the pinned wlroots adds -auth). The node reads
    every compositor message with `display::receive`.
  - Gamepads (survey sections 6 and 9, option 3, provisional): a launch spec lists pad slots by kind, and the
    supervisor makes each slot a uhid device before the app starts. Kinds are data (report descriptor, ids,
    encoder); the first is a plain HID gamepad. Every tree gets its own /dev/input and /run/udev holding only its
    pads, marked as joysticks as Wolf marks them, so libudev and SDL list exactly the tree's pads. Tested on CI with
    real uhid. The node machine needs a udev rule for /dev/uhid and the pads' input nodes (the README).
  - The Vulkan hook layer, rewritten (survey section 10; readiness and connections provisional): `node/vkhook`,
    added to a launch spec by `hook::add`. Dispatch kept; vkCreateDevice is looked up with the owning instance.
    Each present of the process's current swapchain is copied (or blitted to BGRA8) behind the app's semaphores
    into a ring of dmabuf images, and a thread per device sends each as `display::Frame` once its fence has
    signalled, so the node reads hook frames with `display::receive` as it reads the compositor's. Each process
    opens its own connection by passing a socket pair over the shared channel (`hook::accept`). A full ring skips
    the capture and a closed connection ends it; the game never waits and never gets SIGPIPE. Tested on CI with a
    real Vulkan app on lavapipe, headless and through davinci-compositor (Wayland surface), where its frames reach
    the node both from the compositor and on the hook's own connection. Apps that ask for Vulkan 1.0 are not captured.
  - Known limits: an X11 app can read a character's first use on a spare key before Xwayland has its keymap update,
    so that first character may arrive as the key's old symbol.
  - Next: DualSense and Switch kinds, the desired-state component.
- [ ] **M11 Python connector.** Columns through shared memory, commands through a socket; a Python package; a training-run style test pushing values into an element.

### iOS repo

- The iPad app needs the Extended Virtual Addressing capability (`com.apple.developer.kernel.extended-virtual-addressing`)
  before boards outgrow the world's 8 GB default reserve on iOS. Without it xnu caps an app's address map at
  0xFC0000000 (about 63 GB), and developers report usable space from a few GB to tens of GB by device; Apple
  documents the entitlement but no numbers. With it the app may pass a larger reserve to World::create.
- [ ] **I1 App skeleton.** Fresh app on `main`, the core as a submodule compiled into the app, Swift and C++ talking directly, CI building the app.
- [ ] **I2 Metal backend.** Executes render descriptions; Metal shaders from Slang; draws the ready-made elements.
  - Metal's tracked resources on a command queue (Metal 3); Metal 4's explicit barriers wait for the device floor.
  - Recheck with Metal's shader validation on a real Apple GPU. CI runs only API validation: GitHub's macOS runners
    have a paravirtual GPU, on which shader validation reports a usage mismatch for every texture a fragment stage
    reads, though it has ShaderRead, and reads zero.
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
array. Lookup then followed the earlier design: two hops, a dense table per device indexed by counter, with memory of
fully dead id ranges released (superseded by slots plus one id-to-slot table, see Decided and Measurements). Still to measure on the node: the new lookup against the prototype, sparse membership bits so
attach skips the index miss, and dropping the per-element sparse count. The microbenchmark (`bench/ecs/store_micro.cpp`) showed the v1 store ahead of the prototype on reads when the
machine was quiet, so the node numbers decide.

## Measurements (2026-12-08)

Run by `.github/workflows/bench.yml` on GitHub runners: Linux x86 (Xeon Platinum 8573C, 4 vCPU) and Apple M1
(3 vCPU, the iPad's CPU family). Never on the laptop. Sources: `bench/ids/id_index.cpp`, `bench/ink/ink_bench.cpp`.
Runs 48028793721 (both) and 48023659443 (M1). Shared runners are noisy; ratios matter more than absolute values.

**Ids.** General problem: map a permanent id to its record under heavy churn. Ids rise per device and are never
reused; lookups come from the wire, disk and code. 1M live elements. Under ink churn, 9 ids are issued per survivor
and chunks are deleted 60 steps later; with no churn, every id stays alive. Each frame runs every candidate in
rotating order. Medians are ns per op, Linux / M1.

| Candidate (ink churn) | read by id, cold | warm | by handle hint | viewport | 10-deep tree | sparse attach | create+delete | bytes/live | worst growth step |
|---|---|---|---|---|---|---|---|---|---|
| dense per device (node today) | 32 / 25 | 7 / 7 | – | 5 / 4 | 145 / 204 | 52 / 40 | 16 / 17 | 322, then 435 after 1 min of churn | 0.6 / 8 ms |
| hash of whole records (iPad today) | 30 / 27 | 7 / 8 | – | 22 / 15 | 117 / 125 | 155 / 159 | 90 / 66 | 166 | 145 / 56 ms |
| slots + linear probing, mixing hash | 54 / 41 | 13 / 12 | 25 / 32 | 23 / 19 | 124 / 150 | 58 / 33 | 71 / 69 | 126 | 71 / 41 ms |
| slots + Robin Hood | 60 / 40 | 14 / 10 | 25 / 29 | 30 / 19 | 123 / 125 | 59 / 33 | 102 / 86 | 92 | 38 / 17 ms |
| slots + Swiss groups | 82 / 56 | 21 / 13 | 25 / 30 | 41 / 26 | 122 / 136 | 81 / 54 | 115 / 71 | 95 | 22 / 20 ms |
| the same, grown incrementally | +5–25% reads | | | | | | | same | 29 / 11, 21 / 13, 11 / 9 ms |

- With no churn, the dense table stays fastest and smallest (38 B/live), and slots + hash take 70 B/live. Under one
  minute of sustained churn (10k ids per step, 60 steps/s), the dense table's reserved address space grows from
  0.6 GB to 2.2 GB, about 1.6 GB a minute, so it reaches a 64 GB arena in about 40 minutes. Every slot candidate
  stays flat.
- A locality hash (a device's counters kept adjacent in the table) goes quadratic once counters wrap the table:
  single steps of 10–37 s. A mixing hash is required. Those candidates run only with `--all`.
- Swiss groups lose on both CPUs for 16-byte entries. The control bytes and the entry are two cache misses, and NEON
  has no movemask.
- Paged records (4096 slots a page, one directory) against one reserved flat range: flat reads by id are about 10%
  faster, but reserve 2.4 GB of address per store and make the hint path slower on x86 (two TLB misses). Keep pages.
- Incremental growth (8 old buckets moved per change) halves or better the worst step. The 9–29 ms that remain are
  probably first touches of the new table's pages and unmapping the old table; to verify on the node machine.
  Incremental tables also measured 5–25% slower on cold reads, cause not found; to recheck on the node machine.
- Chosen: slots in fixed pages plus one id-to-slot table (linear probing, at most half full, mixing hash, grown
  incrementally), on node and iPad.
  - Linear probing is fastest on x86 in every column, ties on M1, and is today's `IdTable` with 16-byte entries.
  - Robin Hood saves 34 B per live element at 10–40% more time; it is the fallback if memory gets tight.
  - Handles, query results and the spatial index carry the slot hint. By-id reads alone regress 1.6–1.8× against
    the dense table, past the survey's 1.3× bar; with the hint they cost 25–32 ns, within 1.3× on M1 and faster on x86.
  - Tables keep the id column beside the slot, because collecting changes through a slot gather cost 2× (63 against
    34 ns on x86).

**The integrated store** (`bench/ids/store_ids.cpp`). It runs the same workloads on `dv::Store` alone in its
process; the model runs nine candidates in one process, so cache pressure differs. Read each row against the model
row from the same job. Timings are from run 48037293756; memory is from run 48038530469, after the sizing fix
124e45d. A later run on the same CPU model was 2–2.7× slower across the board: shared runners.

| ns per op, ink churn, Linux / M1 | store | model slots + linear (same job) |
|---|---|---|
| read by id, cold | 23.5 / 35.1 | 44.0 / 30.0 |
| read by handle | 17.6 / 26.3 | 25.3 / 14.3 |
| viewport 64 × 3000 | 11.3 / 13.3 | 22.4 / 10.4 |
| transforms, 10-deep tree, by handle (by id) | 64.9 (112.5) / 117.2 (178.6) | 120.4 / 70.6 |
| collect 10k changes | 15.1 / 18.8 | 49.2 / 17.4 |
| sparse attach + detach (store also logs and moves values) | 45.3 / 80.1 | 52.4 / 20.8 |
| create + delete (store also fills rows and logs) | 64.1 / 84.5 | 64.6 / 41.6 |
| bytes per live element, ink / no churn | 125.6 / 69.7, flat after 36M ids of churn | 125.6 / 69.8 |

- Walking children by handle instead of by id saves 35–42%.
- The store's worst growth step was 8–24 ms (one noisy M1 run reached 109 ms). Table columns grew by copying;
  see "Table growth" below for the fix and its measurements.

**Table growth** (`bench/ecs/store_growth.cpp`: a table growing to 4M rows of 96 + 16 + 16 + 4 bytes, 10k rows a
step; worst steps in ms, column passes in ns per row). Before: runs 48041894750 (Linux Xeon 8573C, M1). After: run
48050122875 (Linux Xeon 8573C, the same as before, M1). Runner CPUs vary between runs, so compare shapes more than absolute values.

| | Linux before | Linux after | M1 before | M1 after |
|---|---|---|---|---|
| four worst steps, 4M-row table | 77, 40, 23, 10 | 7.1, 7.0, 6.9, 6.7 | 287, 170, 88, 40 | 36, 36, 31, 29 |
| worst step, store under ink churn (1M live) | 9.4 | 6.8 | 96 | 81 |
| worst step, store with no churn (1M live) | 10.1 | 6.3 | 42 | 29 |
| column passes: read one / read two, write one / 96-byte + 16-byte | 1.12 / 1.67 / 5.79 | 1.24 / 1.86 / 5.10 | 1.28 / 1.29 / 3.72 | 1.02 / 0.81 / 2.00 |

- Before, the worst steps fell where a table doubled and copied its columns. After, columns stay contiguous and
  the passes are unchanged within noise.
- On the way, two pauses outside the columns: the id table's switch waited on the OS to fault in and zero the new
  table (62 ms on Linux, 148 ms on M1 at 2.1M elements), and on macOS zero() wrote every byte. Both are fixed
  (447d82a, 8727db6, and the fixed touch rate). A narrower prepare band (15/32) touched about 10 MB per step and
  cost up to 116 ms on the M1 runner, so the rate per change is fixed instead.
- The id table holds its prepared next size between 3/8 and 1/2 full: the no-churn bench ends there and shows
  136 B per live element instead of 70.
- The M1 runner is noisy: its worst steps now fall while the next id table is touched (3.16M rows), 29-36 ms here,
  where an earlier run of nearly the same code showed 4.5 ms. To check on an iPad, which uses the 8 GB reserve.

**Memory after a peak** (`bench/ids/store_peak.cpp`)
- Workload: 10M elements in a 112-byte table, half of them also in a sparse pool, 10k changes a step. They are
  deleted in random order, then the board idles for 600 steps, then grows to 10M again.
- Runs 48075854213 (the store before, branch memory-before) and 48075860772 (after) were dispatched together.
- Memory is the resident set on Linux, and on the M1 the physical footprint, which iOS counts.
- The Linux runners differed: Xeon 8370C before and Xeon 6975P-C after, which read 1.65x faster on unchanged
  paths. Compare memory directly and timings only roughly.

| | Linux before | Linux after | shared arena before | shared after | M1 before | M1 after |
|---|---|---|---|---|---|---|
| at the 10M peak (MB) | 2587 | 2344 | 2577 | 2318 | 2526 | 2346 |
| right after the clear (MB) | 2014 | 601 | 2000 | 586 | 2037 | 693 |
| after the idle steps (MB) | 2014 | 42 | 2000 | 24 | 2037 | 131 |
| grown to 10M again (MB) | 2631 | 2350 | 2617 | 2322 | 2585 | 2349 |
| heap address grown again / at the first peak | 1.72 | 1.04 | 1.72 | 1.04 | 1.72 | 1.03 |
| worst step (ms): grow / clear / idle / grow again | 9.2 / 14.6 / 0 / 9.0 | 6.4 / 6.0 / 0.7 / 6.9 | 21 / 49 / 0 / 24 | 16 / 22 / 2.7 / 17 | 102 / 447 / 0 / 96 | 137 / 650 / 2.1 / 53 |

- **Memory.** A process starts at 6 MB on Linux and 1 MB of footprint on the M1. Before, the heap address grew 72%
  on growing again, from id tables that no longer fit the holes the earlier ones left. On the M1 the resident size
  stays near 2.8 GB, because reusable pages stay resident until the system wants them. The footprint drops.
- **Shared arena.** Steps are slower in both versions, about 15 ms at p99 while growing, because shmem faults
  pages in 4 KB at a time with no huge pages.
- **M1 clear.** The worst clear steps run 450-860 ms in both versions. An earlier pair of runs (48068871546 and
  48073992526, the bench's own id list still resident) showed 860 before and 572 after. The give-back steps cost
  at most 2.1 ms. The runner is noisy: unchanged read paths took 45 ns in one run and 77 in the other. To check on
  an iPad.
- **Budget.** The runs above gave back 16 MB a step. Main's run 48078375316 (AMD EPYC 9V74) repeated them, with
  idle steps at most 2.6 ms on the private arena. On the shared arena, where a 16 MB hole punch cost up to 7.6 ms
  (p99 3.7), the budget is now 8 MB a step. Memory then comes back in about 7 s after a 10M clear at 60 steps a
  second, instead of 4 s.
- **At 8 MB a step** (run 48080447556, AMD EPYC 9V74):
  - Linux, private arena, worst step: grow 3.7 ms, clear 6.5, idle 1.3, grow again 5.9. Resident memory after the
    idle steps is 42 MB.
  - Shared arena: idle steps at most 3.7 ms (p99 2.3), and 24 MB after them.
  - M1: idle steps at most 1.8 ms, and 131 MB of footprint.
- **Per-op cost.** That run used the same CPU model as the first before-run, 48068871546, so bench_store_ids
  compares directly (ink churn / no churn, ns per op). Within runner noise, nothing is slower:

  | | before | after |
  |---|---|---|
  | create + delete | 166 / 177 | 156 / 153 |
  | sparse attach + detach | 168 / 203 | 135 / 147 |
  | read by id, cold (code unchanged) | 90 / 95 | 77 / 78 |
  | 4M-row growth bench, worst step (ms) | 4.3 | 3.5 |

  - Bytes per live element under ink churn fell from 125.6 to 121.7: 1 bit per free slot instead of 4 bytes.
  - Scaling across the different CPUs of the paired runs had suggested up to 10-15% more per create plus delete,
    which reads as an upper bound.
- **After the review fixes** (run 48095567567, AMD EPYC 9V74, the CPU model of the old store's run 48068871546;
  the shared arena now maps at 0x200000000000, because 0x7e0000000000 collided with a library on one runner):

  | 10M board | Linux private | shared arena | M1 |
  |---|---|---|---|
  | after the idle steps (MB, footprint on M1) | 34.8 | 14.6 | 91.4 |
  | worst step (ms): grow / clear / idle / grow again | 3.8 / 16.0 / 0.6 / 3.9 | 28 / 36 / 2.1 / 45 | 11 / 40 / 1.9 / 27 |
  | heap address grown again / at the first peak | 1.00 | 1.00 | 1.00 |

  - Membership pages and large id tables now all come from ranges, so the heap no longer grows at all.
  - The same store code measured a 7.8 ms worst clear step in run 48093362124 (p99 7.2). Here it was 16.0 (p99
    9.5), with the median up as well: runner noise. The old store's clear on this CPU model was 10.2.
  - Steps that only give memory back stay under 0.6 ms on Linux, 2.1 ms on the shared arena and 1.9 ms on the M1.
  - Without the id table's shrink pace, the same bench kept 299 MB after the idle steps: a 256 MB id table the
    clear never finished shrinking (run 48090463142).
- **After the second review** (run 48103507989, Xeon 6975P-C):

  | 10M board | Linux private | shared arena | M1 |
  |---|---|---|---|
  | after the idle steps (MB, footprint on M1) | 18.0 | 15.3 | 92.0 |
  | worst step (ms): grow / clear / idle / grow again | 6.5 / 6.9 / 0.7 / 7.1 | 16 / 25 / 1.5 / 17 | 44 / 205 / 1.3 / 106 |

  - Ranges grow back in exactly the same place. The heap (9.6 MB) holds the range links, among other things.
  - Linux private dropped from 34.8 to 18 MB once a released range was no longer faulted back in by its own
    free-list link.
  - The M1's 106 ms regrow step is a single outlier (p99 18.7). The earlier run measured 27.

**Pen samples.** 20,000 synthetic 240 Hz strokes (median 60 samples, sensor noise, tilt drift), plus 778 real strokes
from the old canvas app. The real strokes were byte-counted once locally and are never committed. They have no
per-sample time or tilt, and positions on a 0.73 pt grid.

Quanta: x and y to 1/64 pt, pressure to 1/1024, time to 0.01 ms, angles to 1/2048 rad.

| Encoding | B/sample x,y,p | x,y,p,t | + tilt, azimuth | GB per 1M strokes (x,y,p,t) | max x,y error | decode ns/sample (x86 / M1) |
|---|---|---|---|---|---|---|
| raw f32 | 12.0 | 16.0 | 24.0 | 1.32 | 0 | 1.6 / 1.6 |
| f32 first + f16 deltas (tldraw) | 6.1 | 8.1 | 12.2 | 0.67 | 0.002 pt | 6.0 / 5.3 |
| quantized deltas, varint | 3.6 | 5.6 | 7.7 | 0.46 | 0.0078 pt | 8.3 / 12.0 |
| quantized 2nd order, varint | 3.1 | 4.2 | 6.3 | 0.35 | 0.0078 pt | 6.7 / 14.2 |
| **quantized, order 1 or 2 per block of 16, bit-packed** | **2.3** | **3.1** | **4.7** | **0.26** | **0.0078 pt** | **11.8 / 11.3** |
| deflate on raw / on 2nd-order varint | 12.2 / 3.2 | 16.2 / 4.2 | | | | |

- Real strokes, x,y,p,t: packed is 3.7 B/sample and 0.24 GB per 1M strokes. Deflate gains nothing on noisy floats.
- Each 4× finer position quantum costs about 0.5 B/sample: 2.7, 3.1, 3.6 and 4.1 B for 1/16, 1/64, 1/256 and 1/1024 pt.
  1/128 pt of error is 1/64 px at the drawing zoom on a 2× screen. The quantum is therefore relative to the zoom the
  stroke was drawn at.
- Outlines with the same codec: 1.9 B/point synthetic and 2.3 real, against 8 B raw today. There are 1.4 outline
  points per sample synthetic (3.2 on the real, coarse data). Packed samples plus a packed outline come to about half
  of today's raw outline alone.

**Live stroke carriers.** Driven through the real `freehand::Live`: steps at 120 Hz, live sync at 60 Hz, one viewer,
synthetic strokes.

| Carrier | wire KB/s while drawing | KB/stroke | elements/stroke | journal KB/stroke |
|---|---|---|---|---|
| Tail at full size + chunk elements (today) | 214 | 57.3 | 1.3 (4.1 on real strokes) | 1.44 |
| Tail by used count + chunk elements | 33 | 8.3 | 1.3 | 1.44 |
| Append op on the stroke + live end | 26.7 | 7.0 | 0 | 2.32 |
| **Append op, points quantized + packed** | **12.4** | **3.1** | **0** | 1.99 |
| Sealed outline blocks + live end | 37.7 | 8.5 | 0 | **1.14** |

- No finished outline failed to start with the points already settled: 0 of 20,000 synthetic and 0 of 778 real.
  Appending is therefore safe, because settled points never change.
- Appends cost journal space only because each step writes its own record. Sealing the appended list into blocks on
  disk (or the per-component save rate) brings it to the sealed figure.
- Found on the way: a growing stroke's bounds cost 4.7 KB per stroke on the wire and in the journal, one Placement
  per step. That is more than the outline itself, the same for every carrier, and to be fixed with the save rate and
  live-lane work.

**Built ink** (`bench_ink` section (c), run 48084459957; Linux EPYC 7763 and M1 give the same bytes). The same
20,000 synthetic strokes; the live run draws 3,000 of them on one iPad, seen by a second through a real node that
saves the board, on counted loop links. Steps at 120 Hz. KB/stroke here is a mean; the carriers table above used
the median.

| | built | plan's figure |
|---|---|---|
| B/sample x,y,p,t / with tilt | 3.12 / 4.65 | 3.1 / 4.7 |
| B/outline point | 1.91 | 1.9 |
| samples per 1M strokes | 0.258 GB | 0.26 GB |
| max x,y error | 0.0078 pt | 0.0078 pt |
| encode / decode, ns per sample (Linux; M1) | 43.5 / 18.8; 26.8 / 17.9 | decode 11.8; 11.3 |
| node to viewer while drawing, live 60 Hz | 22.0 KB/s, 7.62 KB/stroke | 12.4 KB/s |
| the same without the bounds | 18.1 KB/s | |
| node to viewer, library default (live every step) | 33.9 KB/s, 11.72 KB/stroke | |
| drawing iPad to node, live 60 Hz | 31.5 KB/s (27.5 without the bounds) | |

- Per stroke to a viewer at live 60 Hz: the unsettled end 3.48 KB, bounds 1.35, live frame headers 0.71, stroke and
  samples values 0.62, outline blocks 0.41, element create 0.15, other traffic 0.91. Idle traffic (11.1 KB/s of
  step framing and summaries) is taken out.
- Above the plan's 12.4 KB/s for three reasons. The plan's carrier appended settled points every step; sealing in
  blocks of 16 keeps up to 15 settled points per side in the live end. Its model counted about 18 B of live
  framing; a real Live frame has 37. It left out the bounds and the stroke and samples values that ride each step.
- All 3,000 finished outlines reached the viewer as extensions only: it received exactly the finished outline's
  bytes (0.218 KB/stroke).
- Node disk: journal 6.30 KB/stroke, mostly the bounds. Payload files 0.93 KB/stroke in 4.5 files, because every
  version of a growing outline and of the samples is its own file until history is collected; the finished pair
  is about 0.41 KB.
- With derived bounds (run 48096249085): 18.3 KB/s to a viewer at live 60 Hz (6.34 KB/stroke), 28.2 KB/s at the
  library's old default of live every step; journal 3.37 KB/stroke. The library's live rate is now 60 Hz.

**Payload packs** (`bench_packs`, run 48098308795, before the bookkeeping fix f72d692). A million strokes through
the real saver, ten a step, each growing like ink's (6 outline versions of 36 B, 4 sample versions of 50 B),
snapshots every 5,000 steps keeping one.

| | Linux EPYC 9V45 | M1 |
|---|---|---|
| payload files | 45 | 32 |
| bytes per stroke (finished data 416 B) | 706 | 747 |
| step p50 / p99 | 1.16 / 4.16 ms | 0.95 / 3.05 ms |
| worst step | 502 ms | 411 ms |

- Before packs: 4.5 files and 0.93 KB per stroke, so about 4.5 million files at this size.
- Bytes stay above the finished size while history keeps earlier versions, each with a 40-byte record header.
- The worst step was collection's bookkeeping: the rewrite marked every dropped payload under the saver's lock, and
  the step forgot them all at once. f72d692 marks them in slices and forgets at most 8192 a step.

**R3 gate: see-through strokes through the GPU scene** (`scene bench` in `tests/gpu/scenes_test.cpp`, Kaggle kernel
at 44183d2: Tesla T4, NVIDIA 580.178.04, Vulkan 1.4). Wandering strokes of 60 samples, brush 3, alpha 0.8, all on a
2732x2048 screen at 1:1. Wall time is a whole rendering, CPU and GPU, waited on; GPU time comes from a timestamp after
each step, as medians of 10 frames. The second of two runs; the first ran while the GPU clocked up from idle.

| Strokes | wall p50 / p90 / max | GPU | cull | scan, compaction, draw counts | draw | atlas | first frame |
|---|---|---|---|---|---|---|---|
| 1,000 | 1.60 / 1.65 / 1.74 ms | 1.45 ms | 0.04 ms | 0.012 ms | 1.40 ms | 5.8 MB | 60 ms |
| 5,000 | 8.91 / 9.00 / 9.02 ms | 7.36 ms | 0.11 ms | 0.012 ms | 7.24 ms | 29 MB | 254 ms |
| 10,000 | 15.07 / 15.15 / 15.62 ms | 14.67 ms | 0.21 ms | 0.012 ms | 14.44 ms | 58 MB | 514 ms |
| 20,000 | 29.93 / 30.03 / 31.36 ms | 29.19 ms | 0.45 ms | 0.019 ms | 28.72 ms | 117 MB | 1,038 ms |

- The draw (vertex and fragment) is 98% of the GPU time, about 1.44 µs per stroke. The cull adds about 22 ns per
  stroke; scan, compaction and the draw counts stay near 4 µs each.
- The first frame is CPU work, about 51 µs per stroke making items and atlas blobs; its GPU time is a steady frame's.
- The macOS runner's paravirtual GPU gave 3.4–6.3, 7.5–18.7 and 15.2–34.9 ms at 1k, 5k and 10k strokes, noisy by 2x.
- All 52 GPU tests pass on the T4, with and without the validation layer.
- The fallback, a cached triangulation per stroke, is not built; the decision is the user's.

**R3 gate in device memory, by band quads** (Kaggle T4 at e39b402, the same strokes; second of two runs). The scene's
arrays and atlas now live in GPU memory (review M6), and each outline item draws one quad per hb-gpu band over the x
range its curves reach (render/cover.hpp), pixel-exact against whole boxes. GPU draw time and fragment shader
invocations per frame:

| Strokes | whole boxes, host memory (above) | whole boxes, device memory | band quads | fragments, whole → bands | wall p50 by bands |
|---|---|---|---|---|---|
| 1,000 | 1.40 ms | 0.76 ms | 0.58 ms | 2.87M → 1.29M | 0.76 ms |
| 5,000 | 7.24 ms | 4.15 ms | 3.16 ms | 14.3M → 6.56M | 7.47 ms |
| 10,000 | 14.44 ms | 7.91 ms | 6.12 ms | 28.6M → 13.1M | 6.69 ms |
| 20,000 | 28.72 ms | 15.80 ms | 12.49 ms | 57.3M → 26.2M | 13.26 ms |

- Device memory alone is 1.8x. Bands halve the fragments but save only 23% of the time: the pixels they drop are
  far from the curves, where hb-gpu's loops end early.
- Classifying band-grid cells as outside, inside or edge (as Pathfinder and Vello class tiles) ran slower than bands
  alone for these thin strokes (6.41 against 6.24 ms at 10k) and cost 86 µs a stroke to class, so it was dropped.
- The first frame is back to about 53 µs a stroke; the cover adds nothing measurable.
- The target put to the user, 10,000 visible see-through strokes at 120 Hz on the iPad, is about 4 ms on the T4.
  Bands reach 6.1 ms.

## Deferred to later phases (from the design)

Networking and resource limits (gaps 19–23, Q10), the harness itself, audio with speech and conversation, iPad testing through TestFlight.

Next version, with the DaVinci process and connection layer (decided 2026-12-08): settings and policies in the
board (sync timing and save settings as board components); "an iPad joined" as an event.
