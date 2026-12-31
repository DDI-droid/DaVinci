# DaVinci: where the build is

This page describes the build as of 31 December 2026. The design doc and its newest dated decisions say how DaVinci works; where this page differs, they count.

## The order

1. The whole ECS.
2. The agents with voice, and the app's interface, side by side.
3. Final fixes on a real iPad.

## The rules everything is built on

- **Entities, components, systems.** Everything on a board is an entity with components, and everything that happens is a system. An observer is one kind of system.
- **Every machine has its own tree.** It changes only its own tree. The main node's code may change any tree, and sync keeps a machine's tree the same as the main node's copy.
- **Between machines, agents' code makes every wire.** `SendTo` sends an event, and `StreamSource` and `StreamSink` carry a stream. DaVinci makes, changes and removes none of them. `RenderOn` says who draws an entity, and nothing else.
- **iPads on one board share what is on it.** A shared thing is copied with the wires on it. `RenderFailure` is each machine's own and is never shared.
- **An iPad stores nothing of a board.** The board lives on the main node.
- **DaVinci's own systems are in its library.** Agents' code can switch, replace or slow down all of them but eight: `dv.save`, `dv.payloads`, `dv.derive`, `dv.text.changed`, `dv.code_process`, `dv.code_process.observers`, `dv.load` and `dv.running`.
- **v1 has never been used,** so formats and protocols may change without migrations.

## On main

| Part | State |
|---|---|
| Store and steps | Four phases a step; systems that don't clash run on several threads |
| Agents' code | C++ through Clang-REPL in the agent process, run in the code process. Every ECS call, components whose fields change, shaders in Slang |
| Asynchronous systems | Each on a copy of the board, in a process of its own; `pull`, `push`, `wait` |
| Python | Programs that DaVinci started have the same calls |
| Saving | Every step and snapshots; loading and decoding beside the steps |
| Network | Pairing by QR code, sync, events and streams over QUIC; a paired iPad reaches the main node from outside the house; a second Linux machine's connection goes on after a cut reported as unreachable |
| Several iPads | Sharing on one board; smooth movement at each display's own rate |
| Boards | The main node keeps a list; a paired iPad opens, makes and names boards. Each open board is a process of its own |
| Agents' code on an iPad | Compiled to WebAssembly, in that iPad's list of systems |
| Programs | Started, stopped and watched as entities; their window on the board, with touch, trackpad and Pencil; which iPad controls one; controllers, keyboards and mice on the node |
| Drawing | Ink, text, pictures and 3D models on the iPad and on the node; the lasso; faster lookup by touch and faster writes to iPad GPU memory; what the main node draws, shown on an iPad through a stream that agents' code wired. What is on its way shows its plain look. Photos use less memory, and models are drawn together |
| Videos | The app plays videos on the board. HDR video shows in normal light. Video memory goes as soon as the app is left. A video waiting for a decoder starts by itself |
| Large boards | Full boards arrive in pieces, what is in view first |

## Being built

- Loading heavy data only near the view, for very large boards (#141).
- The other node, part 1 (#146).

## Not built

- Sound.
- The agents themselves, voice, and the app's own interface.
