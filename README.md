# DaVinci

The node side of DaVinci: the cluster that holds each board's world, runs agent C++ through Clang-REPL, renders
heavy content and streams it to the iPad. The iPad app is in [DaVinci-iOS](https://github.com/DDI-droid/DaVinci-iOS),
which compiles this repo's `core/` into the app.

The design lives in the doc "DaVinci & DaVinci iOS — Design v1"; the build plan and milestone status are in
[`docs/v1-plan.md`](docs/v1-plan.md).

## Layout

| Path | What |
|---|---|
| `core/` | Shared C++20 compiled into the node and the iPad: the world store, ids, types, queries, systems, observers, bulk column operations |
| `tests/` | Unit and scenario tests (doctest) |
| `bench/` | Store workloads, the step-handoff measurement, the GPU measurement suite |
| `docs/` | Build plan |

## Build (Linux)

```
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
./build/tests/dv_tests
```

Third-party sources (xxHash, doctest) are fetched at configure time at pinned versions.
