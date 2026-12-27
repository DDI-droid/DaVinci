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
sudo apt install libssl-dev
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DDV_BUILD_QUIC=ON
cmake --build build
./build/tests/dv_tests
```

Third-party sources (xxHash, doctest) are fetched at configure time at pinned versions.

## Run the main node

Every CI run keeps the node's programs for Linux on x64 and arm64. There is nothing to install first. On an x64 machine:

```
gh run download RUN_ID --repo DDI-droid/DaVinci --name davinci-node-linux-x64
tar xzf davinci-node-linux-x64.tar.gz
./davinci-node-linux-x64/davinci-node --board ~/board --all-interfaces
```

They need:

- glibc 2.28 or newer, so not Alpine.
- Linux 5.3 or newer, the first with `pidfd_open`, which the node watches its code process with (`node/agent/host.cpp`).
- The C++ library every distribution installs with its package manager, from GCC 8 or newer. Only the shader compiler, Slang, uses it.

Ubuntu 20.04, Debian 11, Fedora, Arch, openSUSE Leap 15.3, RHEL 9 and its relatives, WSL 2, and anything newer have all three.
RHEL 8 and its relatives, and Debian 10, do not: their own kernels, 4.18 and 4.19, have no `pidfd_open`.

The node prints a link and its QR code: scan it with the iPad's camera to pair, once for all your boards. It takes UDP port 7700, and 5353 for Bonjour.
Its key is the same for every board you open: `node.key` and `node.crt` in `~/.local/share/davinci`, or in `$XDG_DATA_HOME/davinci` when that is set.
`--key` and `--cert` name another pair.

`davinci-node` runs as two processes: the node process, and the board process it starts, which holds the board. If the board process crashes, the node
process starts it again from its save, and the iPad connects again by itself. Ctrl-C saves the board and stops both.

The link carries the address this machine reaches the internet from. For an iPad that comes another way, `--address` names another IPv4 address of this machine.
On Tailscale, which the iPad then needs too:

```
./davinci-node-linux-x64/davinci-node --board ~/board --all-interfaces --address "$(tailscale ip -4)"
```

In another terminal, send agent code to the board:

```
./davinci-node-linux-x64/davinci-clang --board ~/board hello.cpp
```

In WSL the iPad reaches the node over Tailscale running inside WSL, or with mirrored networking: `networkingMode=mirrored` under `[wsl2]`
in `%UserProfile%\.wslconfig`, then `wsl --shutdown`, and once, in an administrator PowerShell:

```
New-NetFirewallHyperVRule -Name DaVinci -DisplayName DaVinci -Direction Inbound -VMCreatorId '{40E0AC32-46A5-438A-A0B2-2B479E8F2E90}' -Protocol UDP -LocalPorts 7700,5353
```

On RHEL 9 and its relatives, and on openSUSE, the firewall keeps the iPad out until you open both ports, once:

```
sudo firewall-cmd --permanent --add-port=7700/udp --add-port=5353/udp
sudo firewall-cmd --reload
```
