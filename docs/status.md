# DaVinci status, for Anshul

This is the short version, kept up to date. The design doc holds the details: https://claude.ai/artifact/HsFT6P9ne7azcBfnyp6Ato

## Waiting on you

1. **Confirm the provisional decisions.** The coordinator or the agent took them against your bar; the doc marks each one "(provisional, pending confirmation)" (rev 409):
   - Agent code (six): structural changes go back as commands at the end of each turn, so a crash never leaves the store half changed (Bevy, Unity, flecs); each agent system is one turn at its place in the step; the agent session is kept in the world as a payload; a snippet's top-level code only declares, with one-off actions run once and never on reload; a behavior that crashed the agent process is disabled before the restart (Erlang's rule); a turn has a deadline.
   - Storage (two, built): damage found in data already written sets that pack aside and saving goes on, rewriting the payload from memory when the node still has it (ZFS, Ceph); one writer per board through a lock file (SQLite, LevelDB).
   - Storage (new, built): a save rate per component. While the node keeps changing a rated component, its value is saved at most once per interval and in the step after it settles. A component's first value and any change an iPad makes are never held back. A clean stop writes every held value in one last record; a crash loses at most one interval of them.
   - DaVinciProcess: each app's Xwayland asks every X11 client for the tree's own cookie, as mutter and KWin do, so another app cannot reach its display. This takes a seven-line patch to the pinned wlroots.
   - DaVinciProcess (new, built): virtual gamepads are uhid devices made before the app starts, and each tree sees only its own pads (Wolf does the same); pads cannot be added to a running app.
   - DaVinciProcess (new, on a branch): the Vulkan hook layer sends a frame once a thread of its own has seen the copy finish, so it never blocks the game; each process that uses Vulkan gets its own connection to the node through a new socket pair.
   - Renderer: colours on components (text, brush) are straight-alpha sRGB, as CSS gives them; the outline atlas packs its 16-bit values into 32-bit words, so no device needs 16-bit storage.
   - The iPad app's minimum: iPadOS 18.
2. **Two agent-code settings, still under discussion** (provisional in the doc until you decide):
   - the Clang CLI limits its clients: 16 at once, 64 MB a request, 256 MB of unread answers, as Redis and nginx limit theirs;
   - the address where the board's world is shared with the agent process is a node setting, and where it cannot be placed the board runs without agent code.
3. **The stream survey's questions** (13, each with a recommended answer; the full survey is survey-streams.md in the coordinator's scratchpad). They shape M8 and I5, how node-rendered elements reach the iPad:
   - video or lossless per region of a surface (64×64 tiles) rather than per element; the switching defaults as per-element settings, their numbers picked by replaying recorded damage on CI;
   - one lossless tile codec in the core for both devices, chosen by CI measurement (QOI-style or a row filter plus LZ4/zstd); lossless tiles kept as content-hashed payloads and reused as stand-ins;
   - alpha: HEVC's alpha layer first, packed alpha as the fallback; transport in v1: a stream lane on the TCP dev link with per-update acks;
   - show the newest decoded update at the next refresh, with an optional per-element lock to the step;
   - x265 and FFmpeg 8 as test-only dependencies, so CI can run encode to decode end to end;
   - when the session budget runs out, keep updating as lossless tiles at a capped rate; moving text at 4:4:4 deferred;
   - the iPad's decode budget by pixel rate, not session count; an app's frame rate following the controlling iPad's display; iPad surfaces as 8-bit sRGB textures.
4. **The R3 decision, once the coverage improvements are measured:** see-through strokes stay drawn by glyph-style coverage (hb-gpu), or fall back to a cached triangulation per stroke. Tighter geometry and a tile early-out are being measured first; the T4 numbers are in docs/v1-plan.md.
5. **The node machine, when it is set up:**
   - run the node under systemd with Delegate=yes;
   - allow unprivileged user namespaces: `kernel.apparmor_restrict_unprivileged_userns=0`, or an AppArmor profile that allows them for the node;
   - give the node a user session, so XDG_RUNTIME_DIR is set (/run/user/UID);
   - for virtual gamepads, load uhid, joydev, hid-playstation and hid-nintendo at boot (/etc/modules-load.d) and add the udev rule `KERNEL=="uhid", MODE="0660", GROUP="<node group>"` plus `SUBSYSTEM=="input", KERNELS=="uhid", MODE="0660", GROUP="<node group>"` and `SUBSYSTEM=="hidraw", KERNELS=="uhid", MODE="0660", GROUP="<node group>"`.
6. **On the laptop, to build the compositor** (run it yourself):

   ```
   pipx install meson==1.7.0
   sudo apt-get install -y ninja-build pkg-config bison libffi-dev libexpat1-dev libegl-dev libgles-dev libgbm-dev libvulkan-dev glslang-tools xwayland xkb-data libxcb1-dev libxcb-composite0-dev libxcb-ewmh-dev libxcb-icccm4-dev libxcb-render0-dev libxcb-res0-dev libxcb-xfixes0-dev libxcb-dri3-dev libxcb-present-dev libxcb-render-util0-dev libxcb-shm0-dev libxcb-xinput-dev
   ```

## On main today, by milestone

| Milestone | State | Landed since the last update (0d47b86) |
|---|---|---|
| M1 World | Done | |
| M2 Authority and sync | Stage 1 closing on its last soak seeds; stage 2a next | A returning iPad catches up from the first node step after the last it had; an iPad's own element made under one hidden from it still gets its delete; the soak's crash check counts only what was durable |
| M3 Saving | Done, and the storage list is done | A CRC32C on every journal record; a step index for history queries; a save rate per component (provisional); a snapshot once the journal reaches a set size; every whole file's fsync checked; pack appends gathered in a 1 MB write buffer. At a million strokes the macOS final flush fell from 61 s to 4.2 s, and the Linux worst step is 40 ms |
| M4 Ready-made elements | Text done; ink fixes in progress | A late Pencil force value updates its sample while the sample is still unsealed |
| M6 Renderer | Done through the GPU scene; the R3 decision waits on the coverage improvements | The review fixes; draw order by layer, then tree order; the GPU scene: text, ink and images in one draw list, culled and compacted on the GPU, with one shared outline atlas; the R3 gate measured on a Kaggle Tesla T4 (docs/v1-plan.md) |
| M7 Input | Done | |
| M9 Agent code | Done | The agent process sharing the board's world, Clang-REPL sessions, the Clang CLI, the command buffer, the session kept in the world, turn deadlines and the crash policy, with every review fix; CI runs it on arm64 and under ASan/UBSan and TSan |
| M10 DaVinciProcess | Pieces 1 and 2 and gamepads done; the Vulkan hook layer in progress | The compositor's input protocols (tablet pen, pointer lock, text input, touch, the cursor); X11 apps through Xwayland, with each tree's own cookie and X socket directory; virtual gamepads through uhid, each tree seeing only its own (provisional) |
| iPad app | I1 done; I2, I3 and I4 partly done; the board view started | |

## Things you need to know
- **Design doc caught up** (rev 409): a late Pencil force value updates its sample until the sample is sealed; virtual gamepads per tree; the Vulkan hook layer's capture and its connection per process; the save rate's rules; the compositor passing the hook layer's channel to its app. New provisional items are marked in the doc and listed above. One gap is still open: the shader compiler refuses a shader that mixes groupshared memory with draw entry points (Metal refuses it), and the doc's list of what iPad shaders may use does not name that yet.
- **R3 gate on a Tesla T4** (Kaggle): see-through strokes through the GPU scene on a 2732×2048 target take 1.6 ms for 1,000 strokes and 15.1 ms for 10,000. The draw is 98% of the GPU time, about 1.44 µs per stroke; culling adds about 22 ns per stroke. All 52 GPU tests pass on the T4. Details in docs/v1-plan.md.
- **Design doc caught up** (rev 403): the saver's and payloads' hash tables never pause a step; payload reference lists and a filter in each sealed pack; damaged packs set aside while saving goes on; draw order as the layer, then tree order, and the GPU scene's item makers, segments and shared outline atlas; what iPad shaders may use; how a failed agent snippet is undone (a fresh agent process takes over); the agent session hidden from every iPad; the Pencil, pointer lock and spare keys in apps; each app's own X socket directory. New provisional items are marked in the doc and listed above.
- **Saving at a million strokes:** steady hash tables and the reference lists cut the worst step from 419 ms to 39 ms on Linux and from 228 ms to 94 ms on the M1. The M1's slow final flush is fixed: each pack append was its own small write, so the writer thread fell behind. Appends now gather in a 1 MB buffer, as LevelDB and RocksDB do. The macOS final flush fell from 61 s to 4.2 s and its step p99 from 9.5 to 2.6 ms; the Linux worst step is 40 ms.
- **Design doc caught up again** (rev 383): built behaviour from every agent is in, including the escape gesture (a one-finger swipe in from the left edge, which iPadOS leaves to apps, as Moonlight and Parsec do), draw order per sibling (a parent before its children, then siblings by order key, then id), other iPads drawing over an element they may not change without changing it, the text language tag and paragraph direction, each app's private runtime directory and user namespace (Steam's pressure-vessel already runs games this way, so anti-cheat still holds), and the payload packs' torn-tail and rewrite rules.
- **Every open decision is approved and in the doc** (rev 357): draw order by an order key; one ordered draw list; ink outlines drawn like text (checked by a measurement first, with a fallback); iPad shaders through SPIRV-Cross; the input defaults (hit order follows drawing, only the Pencil draws, a reserved escape gesture, 8 steps of touch history); the DaVinciProcess choices (delegated cgroup, systemd-style stop, wlroots 0.20, one compositor and output per app, a desired-state component); and the text choices (direction and alignment, layouts pushed as render data, Thai-style word breaks later). The escape gesture's default is a one-finger swipe in from the left edge.
- **Design doc caught up** (rev 333, after a day it could not be reached): HarfBuzz's GPU path draws glyphs (HarfBuzz 15.2), colour emoji will use COLRv1 with exact blend modes, fonts stay light (Inter only for now), the App Store guideline 2.5.2 risk is listed under Deferred to survey before TestFlight, and built behaviour is now described: bidi and line breaking (SheenBidi, libunibreak), the iPad's device id made on the iPad and kept on it only, the iPad saving cleanly before suspension, and how sync orders and paces what it sends.
- **Bounds are worked out on each device** (you approved; in the doc, rev 319). Every device computes an element's bounds from its shape and never sends or saves them; the node does the same for every shape. This removes about 18% of live ink traffic and most of what the node saved per stroke. The same rule covers any data derived from other data.
- **Doc audit:** an independent check of the whole doc found 47 issues. Every wording fix that follows your decisions is applied (doc rev 288): one name for the board's agent process, "iPad" instead of "user", one "board step", "hold" only for interactions, the built store's real numbers, and the address reserve per platform.
- **Your nine answers are in the doc** (rev 314):
  - Erasers are ready-made tools on the iPad: an object eraser deletes whole elements, a partial eraser cuts strokes. On someone else's element (where Access allows) the delete or the cut goes to its owner, whose ink code reshapes the stroke.
  - Deleting, adding a child and reparenting are ordinary writes under Access. Sending an event needs the right to change the element.
  - Holds: your iPad writes its claims, the node records grants on the board element, and a disconnect ends your holds.
  - Ownership has one word, "move". iPads never take; holds replace takes. New elements belong to their creator, ink computes on the drawing iPad, heavy 3D on the node, and a disconnected iPad's elements move home to the node after the deadline.
  - Access names iPads by their device number, stable through the Keychain id.
  - Built-in drag, resize, rotate and erase run on the iPad; custom interactions run on the node until iPad agent code exists.
  - Undo is the agent's job; DaVinci groups each hold's changes so it can revert exactly them.
  - HUD button mapping is data the input path applies, so input to apps never runs through agent code.
- **Memory after a peak:** built, as you approved: the lowest free slots are reused first, and pages left empty go back to the system. The survey agreed and added a short wait and a cap per step, as allocators do.
  - A cleared 10M-element board falls from 2.0 GB to 18 MB on Linux, and to 15 MB in the node's shared memory. On the M1, the memory iOS counts falls from 2.0 GB to 92 MB. It takes a few seconds after the clear.
  - It grows back in exactly the same place, even right after the clear.
  - Giving memory back costs a step at most 1.5 ms. Creating and deleting elements is no slower, within measurement noise.
  - A second review found a shrink that could stall. The id table now also finishes a shrink on idle steps, under the same budget; the doc says so (rev 322).
  - An independent review found real gaps: the 8 MB cap, a timer, the waiting queue, Apple accounting, and the id table not shrinking all the way. All are fixed and tested.
- **Access:** approved and in the doc (rev 163).
  - Access is a component any element can carry. An element without one uses its nearest ancestor element's Access, and enforced Access overrides everything below it.
  - Defaults: an element's owner can do anything to it, every iPad can add elements to the board, and the node can do everything.
  - An iPad simply cannot change what it isn't allowed to, so nothing blinks.
  - Ownership is per iPad. The iPad's id survives a reinstall through the iOS Keychain.
- **Interactions:** locked in and in the doc (rev 182, new "Interactions" section).
  - Drag, resize, rotate and erase are ordinary components on elements; agent code adds them.
  - **A hold is not ownership.** The owner keeps computing; the holding iPad writes only what the interaction changes (Placement), so a drag stays smooth on the iPad. One writer per component at any moment.
  - Two iPads grabbing the same element: the first to reach the node wins, and the other's motion glides back.
  - Node-rendered elements move locally on the iPad; resize and rotate stretch the last frame until the new one arrives.
  - Elements the agent makes are open to every iPad; your own stay protected. Nothing is drawn by default (no outlines, no cursors).
  - The whole doc was checked and brought in line (one writer per component, holds instead of takes for dragging, presence not drawn).
- **Writes and events replace requests** (in the doc, rev 196).
  - Agent code just writes. If it owns the element, the write applies at once. If Access allows it, the write goes to the owner and is applied there. If not, the call returns false and nothing is sent.
  - A write to someone else's element shows on your iPad once the owner has applied it, so it never snaps back. Dragging stays instant through holds.
  - Events are the one other path: intents like "add 1", all-or-nothing changes, one-off effects, and notices such as "your write was dropped". Nothing is answered; results come back as changes or more events.
  - Offline and stale writes are checked against Access when they arrive: live values are dropped, the rest applied if allowed, otherwise dropped with a notice.
- **Deferred to the next version:** settings in the board (sync timing and save settings as board components) and "an iPad joined" as an event. Both belong to the DaVinci process and connection layer, not the library.
- **Ids:** replaced with recycled slots plus one id table, built and on main.
  - It uses 126 bytes per live element instead of 322–435, and stays flat under churn.
  - Reads with the slot hint are as fast as before.
  - A review found no core bugs. Its fixes are done: handles everywhere, safe child lists, cleanup and more tests.
  - Tables now grow without copying. Worst pause on Linux dropped from 77 ms to 7 ms; the M1 runner still shows about 30 ms, to check on a real iPad.
  - The iPad reserves 8 GB of address space (1 TB elsewhere). Going past 8 GB needs Apple's extended-addressing entitlement in the iPad app.
  - A trade-off: the next id table is prepared early to avoid a pause, so some board sizes briefly hold about 2x id-table memory.
- **Ink:** built, and the independent review's findings are fixed and tested.
  - A stroke is never deleted when its iPad comes back empty: an iPad without the samples hands the stroke to the node, which finishes it. The node also finishes a stroke whose iPad has been gone 30 seconds.
  - A viewer always draws a consistent stroke. If a piece of it arrives late, the viewer keeps showing the stroke as it was until that piece is there, so a finished stroke never loses its end and a late viewer never draws a false line.
  - Pen samples are kept, packed to 3.1 bytes each (4.7 with tilt): 0.26 GB of node disk per million strokes. Other iPads get them only when code asks.
  - While drawing, a viewer receives 18 KB/s at 60 live updates a second, down from 22 now that bounds are worked out locally. The node writes 3.4 KB of journal per stroke, down from 6.3.
  - The packing is now a general tool any growing list can use; ink only describes its fields.
  - Still to do: drawing reuses decoded outlines (with the renderer); erasers (with stage 2).
- **Payloads on disk are packed into a few large files** (in the doc, rev 321). Before, every saved version of a growing stroke was its own small file: a million strokes meant about 4.5 million files. Now a million strokes fit in 32–45 files. A growing payload is stored as only its new bytes, and old versions are cleaned out by rewriting the oldest files.
- **Sync stage 1** (reliable reconnects, lanes, catch-up, resumable snapshots, delete markers): **done**.
  The final 30-minute simulation passed clean on GitHub (33,000+ random scenarios, Linux and Mac). A last
  independent review of it is running; stage 2a (Access, writes, events) has started.
- **Memory back after a big board is cleared:** built, and the review fixes are done. There is a real 8 MB-per-step cap, the 120-step wait applies everywhere, the queue no longer grows under churn, and the id table shrinks all the way. The numbers are above.
- **Measurements** run on GitHub's machines (Linux and an Apple M1), never on your laptop.
- **Standing rules, saved in memory:**
  - survey deployed systems before every solution;
  - general mechanisms only, with scenario details left to agent code;
  - never derail from the doc, using DaVinci's own terms;
  - code must match the doc.

## Decided by you (record)
- Stale writes: live values dropped, the rest applied if Access allows (now part of writes and events).
- Ink pen samples kept.
- Library component types are fixed per app build.
- All the survey refinements: sync, authority, saving, types, store, text.
- Zero-byte packing; growing payloads sent as only their new bytes; delivery set per payload field.
- Ids: measure, then build the winner.
- Access: nearest ancestor element wins, plus enforced; keyed on the iPad; the defaults above.
- Interactions: affordance components, holds separate from ownership (one writer per component), claims at touch-down, nothing drawn by default.
- No requests: writes routed to the owner plus events; a routed write shows once applied.
- Deferred: settings in the board and "an iPad joined" as an event.

## In progress
1. **Sync:** close stage 1 on its last soak seeds, then stage 2a: Access, writes routed to the owner, events, ownership moves and the input lane.
2. **Renderer:** the coverage improvements for see-through strokes (tighter geometry, a tile early-out), measured on Kaggle before the R3 decision.
3. **DaVinciProcess:** the Vulkan hook layer (branch vkhook): capture over the display protocol, a waiter thread per device, a connection per process; tests pending in CI.
4. **iPad app:** the board view.

## Coming next
1. Stage 2b: holds and interactions, erasers.
2. Stage 3: the audit items (settings in the board moved to the next version).
3. M5: board streaming.

Later, a benchmark rerun on the real node machine. You'll be told when.
