# DaVinci status, for Anshul

This is the short version, kept up to date. The design doc holds the details: https://claude.ai/artifact/HsFT6P9ne7azcBfnyp6Ato

## Waiting on you

Nine design questions from the doc audit are coming to you next: erasing (who deletes, partial erase), HUD remapping against input bypassing agent code, undo, where hold grants are recorded and holds on disconnect, custom interactions before iPad agent code, take versus move, events and Access, deleting elements you don't own, and which iPad id Access lists. (Memory comes back after a huge board is cleared: **you said yes**, 2026-12-08; now in the doc, the method will be surveyed, then built.)

## Things you need to know
- **Doc audit:** an independent check of the whole doc found 47 issues. Every wording fix that follows your decisions is applied (doc rev 288): one name for the board's agent process, "iPad" instead of "user", one "board step", "hold" only for interactions, the built store's real numbers, and the address reserve per platform. The nine questions above wait for you.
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
- **Ink:** decided and in the doc; it gets built after the sync work.
  - Pen samples are kept, packed to about 3 bytes per point: 0.26 GB of node disk per million strokes, and nothing extra goes to the iPad.
  - Strokes grow by appending blocks: 12 KB/s per viewer while drawing, down from 214 KB/s.
- **Sync stage 1** (reliable reconnects, lanes, catch-up) is built. A second round of fixes is in progress:
  - delete markers, so a reinstalled iPad can't delete its own old work;
  - full fixes for message numbering, live updates during big transfers, and big snapshots on slow links;
  - a randomized simulation test, short on every commit and long nightly on GitHub.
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

## Coming next
1. Finish the sync fixes and their review.
2. Stage 2: access and ownership.
3. The ink build.
4. Stage 3: the audit items (settings in the board moved to the next version).
5. M5: board streaming.

Later, a benchmark rerun on the real node machine. You'll be told when.
