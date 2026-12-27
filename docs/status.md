# DaVinci status, for Anshul

Short current summary. The design doc has the detail: https://claude.ai/artifact/HsFT6P9ne7azcBfnyp6Ato (export rev 461). This update is based on `origin/main` at `2dae57f` (2026-12-12).

## Waiting on you

**Agent code (provisional in the doc)**
- Each named agent system is one ordered board turn; an observer round with agent observers is another turn.
- The board saves agents' snippets, source and compiled code, in a hidden, unsynced session payload. A code process that starts loads the compiled code; only another build of DaVinci compiles the sources again. Code that has finished or was replaced, and that nothing uses, is left out.
- `once(fn)` is a system that runs once: it runs in the step its snippet arrives in, is removed, and does not repeat after a session reload.
- Q13: confirm the node-configured turn deadline that kills an overdue code process.

**D-A renderer design**
- Decision 2 (maker selection): choose explicit slots, a unique matching default plus slots (recommended), or all matches.
- Decision 3 (replacement): keep the previous ready output while a new definition prepares (recommended), or hide it until ready.

**Saving**
- Confirm the per-component save-rate policy, including immediate first values and iPad writes.
- Confirm clean-stop flush and the at-most-one-interval loss after a crash.
- Confirm quarantine/recovery or reporting for damaged packs.
- Confirm one writer lock per board folder.

**Rendering and DaVinciProcess**
- Confirm the minimum iPadOS version (18).
- Confirm packing four 16-bit atlas values into two 32-bit words, avoiding 16-bit storage.
- Confirm straight-alpha sRGB component colours convert to the linear Display P3 working space.
- Confirm the per-process Vulkan hook socket-pair connection.
- Confirm the Xwayland per-tree cookie.

**Other open items**
- R3: choose glyph-style coverage or cached per-stroke triangulation after the T4 measurements; band quads are 6.1 ms at 10,000 strokes against a 4 ms target.
- P5: decide whether `block_counts` should use one word per 256-item workgroup instead of four bytes per item.
- Node machine: set `Delegate=yes` in systemd.
- Node machine: allow user namespaces by the sysctl or an AppArmor profile.
- Node machine: provide a user session with `XDG_RUNTIME_DIR`.
- Node machine: load `uhid` and `joydev` at boot and set udev permissions for `/dev/uhid` and input nodes.

## On main today, by milestone

| Milestone | State on main |
|---|---|
| M1 World | Done. |
| M2 Authority and sync | Done with machine trees instead: every machine has its own tree, and sync keeps it the same as the main node's copy, both ways (PR #33). There are no owners, Access or routed writes. Events across machines (N5) are not built yet. |
| M3 Saving | Done. |
| M4 Ready-made elements | In progress; text and ink are in place. Erasers follow with stage 2. |
| M5 Board streaming / M8 node-rendered elements | Not started; cell streaming and surfaces to the iPad are still ahead. |
| M6 Renderer | GPU scene is on main; R3 and P5 are the remaining decisions above. |
| Input and devices | I3, D1a and D1b are merged. D1c (PR #24) is merged: Viewer removed, views and screens moved, and the iPad owns its screen part. I4 (sources and bindings, the pipe) is next; then I2 (node Linux devices from InputDevice elements). |
| M9 Agent code | Implementation is on main: per board, one agent process that compiles with Clang-REPL and one code process that runs what is compiled; CLI and crash restart. Process groups are deferred. |
| M10 DaVinciProcess | Supervisor, compositor, runtime gamepad hotplug and the Vulkan hook are on main. |
| iPad app | I1 done; I2 (Metal), I3 (input) and I4 (sync client) are partly done; I5 (stream surfaces) and I6 (agent code on iPad) are not started. |
| M11 Python connector | Not started. |

Since the last status (`0d47b86`), main also gained PRs #11 and #17 (one-line comments and CI check), #13 (move rules), #14 (board background), #15 (range allocator), #16 (CI package-source retry), #18 and #19 (HID devices and runtime hotplug), and #21 and #22 (device/part schema and elements). PR #12 (built-in controller kinds) and PR #20 (process groups) were closed without merging.

## Things you need to know

- **D-A renderer design.** It is about drawing any element kind, not only ink, text and images. Decision 1 is settled as A: agent code chooses who computes a kind's drawing; the node can give the iPad a recipe to render.

- **Comments.** Keep every node-repo comment to one short line. The `comments` CI job runs `.github/one_line_comments.py` and fails on multi-line comments.
- **Moves.** Nothing moves between trees automatically. The main node may change anything in any tree, so its code can move an entity from one tree to another; a machine changes only its own tree. When both move the same entity at the same time, the main node's move wins.
- **Input.** `InputDevice` is a node-owned element under a DaVinciProcess element, with the HID report descriptor and vendor/product ids; `hid::gamepad` is the builder. A source reaches a target only through a binding, which is the pipe delivering `Input` events. Readers decide what the events mean. Agent code sets up the target, binding and reader together; agent code itself is not in the input path. Pencil and touch keep their fast path; other sources use HID. When a board opens, only Pencil and touch are bound (to what is under the pointer). Mouse, keyboard and controllers are unbound until agent code binds them; an unbound source goes nowhere without an error. There are no built-in device kinds.
- **Devices, parts and views (principle 12).** PR #24 removed Viewer and moved views and screens into their own elements; the iPad owns its screen part. Devices connect directly to the node in a star. Each input/output part and view is its own element, and each screen has a screen-to-view component; the built-in iPad screen is bound to that iPad's view. External screens, keyboards and controllers connect to the node; no output is attached to an iPad, and the node draws external screens. Multiple screens may share one view.
- **Crash isolation (R1).** Keep one code process per board. PR #20 was closed by your choice; process groups are deferred. A crash restarts the code process and disables the behavior that was running. Structural changes are applied from the turn's command batch at turn end, so structure is not half changed; component values already written in place remain written after a crash. PR #20's branch is kept for a later revisit.
- **Compatibility.** The v1 app has never been used, and there are no saved boards or old protocol versions in use. Change formats and protocols freely; do not add migrations, converters or legacy cleanup paths.

The node's CI workflow runs on every branch push. No builds, tests or measurements are run on this laptop.
