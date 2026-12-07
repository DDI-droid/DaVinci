# DaVinci

The node/orchestrator software that runs on a workstation behind
[DaVinci iOS](https://github.com/DDI-droid/DaVinci-iOS): scene-graph
rendering, GPU-direct streaming to the iPad, and — later — the DaVinci
Cluster. Linux-primary.

Full design and the evidence behind each architectural choice:
[`docs/node-framework-design.md`](docs/node-framework-design.md). Start
there before changing anything under `internal/` or `native/` — this
repo is built from that document, not the other way around.

## Layout

```
cmd/davinci/        orchestrator entrypoint (Go)
internal/stream/    the StreamSession boundary every capture backend plugs into
internal/transport/ WebRTC send (Pion)
native/render/      the node's own off-screen renderer (produces a GPU surface)
native/encode/      NVENC, direct SDK
native/capture/     per-app hook (Vulkan layer) + PipeWire compositor-capture backends
scripts/setup.sh    dev-time dependency tracking only — not the production install path
docs/                design doc + verification notes
```

`internal/` is Go: orchestration, transport, the backend registry.
`native/` is C++: the three things where every millisecond is the
product (render, encode, the hook/compositor capture backends) — see
doc §2 for why each one is scoped where it is, not by default.

## Setup

During development, dependencies are installed one at a time, by hand,
on whatever machine is being worked on — never scripted/automated
against a real environment. `scripts/setup.sh` is not run day to day;
it only exists to keep a single accurate record of every package that's
turned out to be needed, so a real release (eventually a Docker image,
not a script anyone runs) doesn't miss one. See its own header comment.

```
cd native && mkdir -p build && cd build && cmake .. && cmake --build . -j$(nproc)
go build ./...
```

## Status

Each capture backend (render-to-encode, hook, PipeWire) is built and
individually proven — see doc §6/§7/§8. Not yet done: wiring them
together into one live `StreamSession` pipeline that reaches a real
iPad.

## To do

- Wire render-to-encode, hook capture, and PipeWire capture into actual
  `internal/stream.Backend` implementations (currently each is proven
  standalone, not registered with `StartSession`).
- Hook capture only observes/logs today — export the intercepted frame
  into the same NVENC path render-to-encode already uses.
- A `Dockerfile` for container deployment — tracked, not started. Same
  dependency list as `scripts/setup.sh`, so keep them in sync rather
  than duplicating the package list by hand.
- PipeWire screencast's portal step is unverified end-to-end (client
  connection is proven; the headless-sway + xdg-desktop-portal-wlr
  path is wired via `scripts/setup.sh` but not yet tested for real —
  doc §8).
