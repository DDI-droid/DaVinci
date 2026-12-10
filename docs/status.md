# DaVinci status, for Anshul

This is the short version, kept up to date. The design doc holds the details: https://claude.ai/artifact/HsFT6P9ne7azcBfnyp6Ato

## Waiting on you

1. **Confirm the provisional decisions.** The coordinator or the agent took them against your bar; the doc marks each one "(provisional, pending confirmation)" (rev 403):
   - Agent code (six): structural changes go back as commands at the end of each turn, so a crash never leaves the store half changed (Bevy, Unity, flecs); each agent system is one turn at its place in the step; the agent session is kept in the world as a payload; a snippet's top-level code only declares, with one-off actions run once and never on reload; a behavior that crashed the agent process is disabled before the restart (Erlang's rule); a turn has a deadline.
   - Agent code (two more, new): the Clang CLI limits its clients (16 at once, 64 MB a request, 256 MB of unread answers, as Redis and nginx limit theirs); the address where the board's world is shared with the agent process is a node setting, and where it cannot be placed the board runs without agent code.
   - Storage (two, now built on main): damage found in data already written sets that pack aside and saving goes on, rewriting the payload from memory when the node still has it (ZFS, Ceph); one writer per board through a lock file (SQLite, LevelDB).
   - DaVinciProcess (new): each app's Xwayland asks every X11 client for the tree's own cookie, as mutter and KWin do, so another app cannot reach its display. This takes a seven-line patch to the pinned wlroots.
   - Renderer (new): colours on components (text, brush) are straight-alpha sRGB, as CSS gives them.
   - The iPad app's minimum: iPadOS 18.
2. **The agent-code branch (M9)** needs your OK to go to main. All its review fixes are in; CI is still running on the last of them.
3. **The node machine, when it is set up:**
   - run the node under systemd with Delegate=yes;
   - allow unprivileged user namespaces: `kernel.apparmor_restrict_unprivileged_userns=0`, or an AppArmor profile that allows them for the node;
   - give the node a user session, so XDG_RUNTIME_DIR is set (/run/user/UID);
   - for virtual gamepads, load uhid and joydev at boot (/etc/modules-load.d) and add the udev rule `KERNEL=="uhid", MODE="0660", GROUP="<node group>"` plus `SUBSYSTEM=="input", KERNELS=="uhid", MODE="0660", GROUP="<node group>"`.
4. **On the laptop, to build the compositor** (run it yourself):

   ```
   pipx install meson==1.7.0
   sudo apt-get install -y ninja-build pkg-config bison libffi-dev libexpat1-dev libegl-dev libgles-dev libgbm-dev libvulkan-dev glslang-tools xwayland xkb-data libxcb1-dev libxcb-composite0-dev libxcb-ewmh-dev libxcb-icccm4-dev libxcb-render0-dev libxcb-res0-dev libxcb-xfixes0-dev libxcb-dri3-dev libxcb-present-dev libxcb-render-util0-dev libxcb-shm0-dev libxcb-xinput-dev
   ```

## On main today, by milestone

| Milestone | State | Landed since the last update (552b164) |
|---|---|---|
| M1 World | Done | |
| M2 Authority and sync | Stage 1 closing: its last fix is on main and a final soak is running; stage 2a next | Writes an iPad makes after relaunching go over the node's copy it takes; pacing, lanes and backlog limits; the held-element fixes; board identity; the session code cleaned up (one peer lifecycle, shared iPad and node code, named constants); a soak that replays named seeds |
| M3 Saving | Done; refinements in progress | One writer per board folder; damaged packs set aside while saving goes on; payload reference lists; steady hash tables in the saver and payloads; a filter in each sealed pack; a step that needs its changes durable never waits on the snapshot thread |
| M4 Ready-made elements | Text done; ink fixes in progress | A partial eraser's cut is applied by the stroke's owner; a shape waiting for its payload is retried only when one arrives |
| M6 Renderer | Render description, Vulkan backend, order keys and the Metal path done; review fixes, then the GPU scene, on branches | The Metal device and pipelines, with the GPU scenes run on both backends and Metal matching lavapipe |
| M7 Input | Done | |
| M9 Agent code | On a branch, waiting for your OK | |
| M10 DaVinciProcess | The supervisor and the compositor's first piece done; input protocols and X11 apps on a branch | |
| iPad app | I1 done; I3 and I4 partly done; I2 in progress | |

## Things you need to know
- **Design doc caught up** (rev 403): the saver's and payloads' hash tables never pause a step; payload reference lists and a filter in each sealed pack; damaged packs set aside while saving goes on; draw order as the layer, then tree order, and the GPU scene's item makers, segments and shared outline atlas; what iPad shaders may use; how a failed agent snippet is undone (a fresh agent process takes over); the agent session hidden from every iPad; the Pencil, pointer lock and spare keys in apps; each app's own X socket directory. New provisional items are marked in the doc and listed above.
- **Saving at a million strokes:** steady hash tables and the reference lists cut the worst step from 419 ms to 39 ms on Linux and from 228 ms to 94 ms on the M1. One bench showed the M1's final flush slower (3.6 s to 66 s); it is being rechecked.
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
1. **Sync:** close stage 1 once the final soak on main passes clean, then stage 2a: Access, writes routed to the owner, events, ownership moves and the input lane (started on a branch).
2. **Storage list:** recheck the M1's slow final flush; checksums on every journal record, a step index for history, a save rate per component and snapshots by journal size, which the doc describes but are not built yet; land two commits from the storage branch (a late Pencil force value updating its sample, every file the saver writes made durable).
3. **Renderer:** the review fixes land first (branch render-fixes, CI green), then the GPU scene (branch scene): text, ink and images in one draw list, culled on the GPU, and the timing gate for see-through strokes.
4. **DaVinciProcess:** the compositor's input protocols (tablet pen, pointer lock, text input, touch, the cursor) and X11 apps through Xwayland, on branch process; the X11 tests still fail in CI.
5. **Agent code:** the review branch waits for your OK to land.

## Coming next
1. Stage 2b: holds and interactions, erasers.
2. Stage 3: the audit items (settings in the board moved to the next version).
3. M5: board streaming.

Later, a benchmark rerun on the real node machine. You'll be told when.
