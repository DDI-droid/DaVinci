# DaVinci

The node side of DaVinci: the cluster that holds each board's world, runs agent C++ through Clang-REPL, renders
heavy content and streams it to the iPad. The iPad app is in [DaVinci-iOS](https://github.com/DDI-droid/DaVinci-iOS),
which compiles this repo's `core/` into the app.

The design lives in the doc "DaVinci & DaVinci iOS — Design v1"; what is built is in [`docs/status.md`](docs/status.md), and what
agents' code can do in [`docs/agents-code.md`](docs/agents-code.md).

## Layout

| Path | What |
|---|---|
| `core/` | Shared C++20 compiled into the node and the iPad: the world store, ids, types, queries, systems, observers, bulk column operations |
| `tests/` | Unit and scenario tests (doctest) |
| `bench/` | Store workloads, the step-handoff measurement, the GPU measurement suite |
| `docs/` | What is built, the guide for agents' code, and reports |

## Build (Linux)

```
sudo apt install libssl-dev llvm-18-dev libclang-18-dev libclang-cpp18-dev libclang-common-18-dev liblld-18-dev zlib1g-dev libzstd-dev libc++-18-dev-wasm32 libclang-rt-18-dev-wasm32 wasi-libc
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DDV_BUILD_QUIC=ON
cmake --build build
./build/tests/dv_tests
```

Without LLVM, Clang and lld 18 the node builds and runs without agents' code. Third-party sources (xxHash, doctest) are fetched at configure time at pinned versions.

## Run the main node

Every CI run keeps the node's programs for Linux on x64 and arm64. There is nothing to install first. On an x64 machine:

```
gh run download RUN_ID --repo DDI-droid/DaVinci --name davinci-node-linux-x64
tar xzf davinci-node-linux-x64.tar.gz
./davinci-node-linux-x64/davinci-node --board ~/board --all-interfaces
```

They need:

- glibc 2.28 or newer, so not Alpine.
- Linux 5.3 or newer, the first with `pidfd_open`, which the node watches the processes it starts with (`node/agent/child_process.cpp`).
- The C++ library every distribution installs with its package manager, from GCC 8 or newer. Only the shader compiler, Slang, uses it.

Ubuntu 20.04, Debian 11, Fedora, Arch, openSUSE Leap 15.3, RHEL 9 and its relatives, WSL 2, and anything newer have all three.
RHEL 8 and its relatives, and Debian 10, do not: their own kernels, 4.18 and 4.19, have no `pidfd_open`.

The node prints a link and its QR code: scan it with the iPad's camera to pair, once for all your boards. It takes UDP port 7700, the ports after it,
one for each board that is open, and 5353 for Bonjour.
Its key is the same for every board you open: `node.key` and `node.crt` in `~/.local/share/davinci`, or in `$XDG_DATA_HOME/davinci` when that is set.
`--key` and `--cert` name another pair.

The main node keeps a list of its boards, and paired devices can ask it for the list, make a board, name one or open one. The list is the file `boards`
beside the key, and a board made this way is saved in a folder there, `board-` and its id. An open board runs until the node stops; after the next start
it runs once it is opened again.
`--board` puts a folder of your choice on the list and opens it at once; leave it out to start with the list alone.

Only paired iPads get in. The link carries a code that pairs one iPad, within 15 minutes; it is kept in memory only, so starting the node again ends it.
The node shows a code when it starts in a terminal and nothing is paired yet. For another iPad, or when the output goes to a log, ask the running node for one:

```
./davinci-node-linux-x64/davinci-node pair
```

The list of paired devices is the file `paired` beside the key. This shows it, and with a device's key, or the start of it, takes that device off:

```
./davinci-node-linux-x64/davinci-node unpair
```

A device that is taken off loses its connections within about a second and needs a new code to come back.

`davinci-node` runs as a node process, which keeps the lists, and a board process for each board that is open. If a board process crashes, the node
process starts it again from its save, and the iPad connects again by itself; the other boards go on. Ctrl-C saves every board and stops them all, and so
does closing the terminal, unless you start `davinci-node` with `nohup`.

For agents' code a board process starts two more: the agent process compiles it, and the code process runs it. If either crashes, the board goes on and a new one starts.

The link carries the address this machine reaches the internet from. For an iPad that comes another way, `--address` names another IPv4 address of this machine.
On Tailscale, which the iPad then needs too:

```
./davinci-node-linux-x64/davinci-node --board ~/board --all-interfaces --address "$(tailscale ip -4)"
```

A paired iPad reaches the main node from outside your home too, through your router. With `--all-interfaces` the main node asks the router, by PCP, NAT-PMP
or UPnP, to send it its own UDP port and one for each open board, and to let the same ports in over IPv6. The log says at which address, and the iPad learns
it while it is connected at home. `--no-port-mapping` asks the router for nothing. Some routers give a port only without an end: if the
main node loses power, such a port stays open until the router restarts, or until the main node runs again and stops.

A router that gives no ports can have them forwarded to the main node by hand: 7700, and one after it for each open board, each under the same number outside.
Then start the main node with `--address` and the router's own address outside. Everything goes over UDP, so a network that blocks it keeps the iPad out.

In another terminal, send agent code to the board:

```
./davinci-node-linux-x64/davinci-clang --board ~/board hello.cpp
```

An entity's `WorldPlacement` says where it is on the board, as the last step left it. Code that has just moved something asks for the place it has now, on an iPad too.
What the same turn makes, deletes or puts under another parent counts once the turn has ended.
How big a text or a drawing has become is known in a later step: lay out by it in an observer on `Bounds`.

```cpp
#include "davinci/lib/board.hpp"

w.write<dv::Placement>(arm)->pos.x += 10;
if (const auto at = dv::board::world_placement_now(w, hand)) w.write<dv::Placement>(label)->pos = at->pos;
```

A video comes from an MP4 or MOV file with H.264 or HEVC; a file that can't play says why in the entity's `RenderFailure`. What it does next is changed by
these calls and not in its `Video`, as they go on from where it is:

```cpp
const dv::Id film = dv::video::create(w, file.data(), file.size(), {}, board);
dv::video::loop(w, film, true);
dv::video::play(w, film, true);
dv::video::seek(w, film, 12.5);                               // seconds
dv::video::rate(w, film, 0.5f);                               // half as fast
```

In WSL the iPad reaches the node over Tailscale running inside WSL, or with mirrored networking: `networkingMode=mirrored` under `[wsl2]`
in `%UserProfile%\.wslconfig`, then `wsl --shutdown`, and once, in an administrator PowerShell:

```
New-NetFirewallHyperVRule -Name DaVinci -DisplayName DaVinci -Direction Inbound -VMCreatorId '{40E0AC32-46A5-438A-A0B2-2B479E8F2E90}' -Protocol UDP -LocalPorts 7700-7799,5353
```

On RHEL 9 and its relatives, and on openSUSE, the firewall keeps the iPad out until you open the ports, once:

```
sudo firewall-cmd --permanent --add-port=7700-7799/udp --add-port=5353/udp
sudo firewall-cmd --reload
```

## Add another machine

A second Linux machine can join the main node, so that programs on your boards run there too. Get the node's programs there as above, ask the main node
for a link with `davinci-node pair`, and within 15 minutes start the other machine with it:

```
./davinci-node-linux-x64/davinci-node --join 'davinci://join?...'
```

It then runs every board that runs on the main node, also one opened later, and opens none itself. The file `joined` beside its key says which main node it
belongs to, so after that `davinci-node` alone is enough. Take the file away to make the machine a main node again.

While the main node is away the other machine goes on: its programs run, and what changed there arrives once the main node is back. `davinci-node unpair` on the main node takes the machine
out of the cluster: it stops, and its files stay.

A machine in the cluster is an entity on every board with a `Node`, and with a `Processor` that says which kind it has. A program in its tree runs there:

```cpp
dv::process::LaunchSpec spec;
spec.argv = {"/usr/bin/make", "-j8"};
const dv::Id program = w.create(node);                        // node: the other machine's entity
w.set(program, dv::process::DaVinciProcess{dv::process::store(w, spec), dv::process::Wanted::Running});
```

That machine needs what [programs on the board](#programs-on-the-board) need. Agents' code itself still runs on the main node only, and pictures made
on the other machine, such as a program's window, don't reach an iPad yet.

## Programs on the board

Agents' code can also start programs on this machine, such as a build or a training run. For that the node needs:

- Linux 5.14 or newer, with cgroup v2 and systemd.
- A cgroup of its own, which this start gives it. Ctrl-C stops it as before:

  ```
  systemd-run --user --scope -p Delegate=yes ./davinci-node-linux-x64/davinci-node --board ~/board --all-interfaces
  ```

  Started over SSH, it stops when you log out, as that closes its terminal. To keep it running, start it in `tmux`, or with `nohup` in front of the command,
  and run this once, as systemd otherwise ends what it started for you soon after your last logout:

  ```
  sudo loginctl enable-linger "$USER"
  ```
- User namespaces for programs without root. Ubuntu 24.04 and newer refuse them until you allow them, once:

  ```
  echo kernel.apparmor_restrict_unprivileged_userns=0 | sudo tee /etc/sysctl.d/60-davinci.conf
  sudo sysctl --system
  ```
- For gamepads that agents' code plugs into a program, the kernel's `uhid` and `joydev`, and a rule that lets you use what is made with them, once.
  On Ubuntu's cloud kernels `uhid` is in a package of its own: `sudo apt install "linux-modules-extra-$(uname -r)"` first.

  ```
  printf '%s\n' uhid joydev | sudo tee /etc/modules-load.d/davinci.conf
  sudo modprobe -a uhid joydev
  printf '%s\n' "KERNEL==\"uhid\", OWNER=\"$USER\"" "SUBSYSTEM==\"input\", KERNELS==\"uhid\", OWNER=\"$USER\"" | sudo tee /etc/udev/rules.d/70-davinci.rules
  sudo udevadm control --reload-rules
  sudo udevadm trigger --settle /dev/uhid
  ```
- For programs with a window, the machine's graphics libraries `libEGL.so.1`, `libGLESv2.so.2` and `libgbm.so.1`, its keyboard layouts in `/usr/share/X11/xkb`,
  and `/usr/bin/Xwayland` for X11 programs. On Ubuntu and Debian:

  ```
  sudo apt install libegl1 libgles2 libgbm1 xkb-data xwayland
  ```

  Your user must also be allowed to open the GPU, `/dev/dri/renderD*`; otherwise the processor draws the windows, which is slow.
  On Ubuntu and Debian, run this once and sign in again:

  ```
  sudo usermod -aG render "$USER"
  ```

Without these the node runs as before, and a program's entity says why it can't start.
A program with a window needs a display, so agents' code gives its launch spec a size: `spec.display = {1280, 720};`.
It then runs in a compositor of its own, which ends with it. Agents' code wires its picture to an iPad by hand:

```cpp
const dv::Id stream = w.create(program);                      // a child of the program
w.set(stream, dv::StreamSource{});
w.set(window, dv::StreamSink{stream});                        // window: an entity on that iPad's board
w.set(window, dv::RenderOn{dv::RenderMethod::Process});
w.set(window, dv::PictureStream{.encoder = true});            // as video, when the main node has an encoder
```

Without that nothing is sent, and the program runs on. When no picture can come, the entity says why in its `RenderFailure`; that a program
just hasn't drawn anything yet, it doesn't say.

The picture's wire brings no input with it. Agents' code makes that wire by hand as well, on the entity that shows the window:

```cpp
w.set(window, dv::RenderDescription{{}, {1280, 720}});        // its size on the board, so that an iPad finds it under a finger
w.set(window, dv::input::HandlesGestures{dv::input::HandlesGestures::All});
w.set(window, dv::SendTo<dv::input::Input>{dv::kMainMachine});
w.set(window, dv::process::TouchMode{dv::process::TouchAs::Mouse}); // only to have fingers be the mouse in a program that knows touch
```

Fingers are touches for a program that listens for touch. For any other they are its mouse: one finger moves it and holds its left button, two scroll.
As a trackpad, the window has the program's cursor on it, which lies over everything on that iPad's board. An iPad shows one cursor, that of the window touched last:

```cpp
w.set(window, dv::process::TouchMode{.as = dv::process::TouchAs::Trackpad, .speed = 1.5f}); // the cursor goes 1.5 times as far as the finger
```

One finger anywhere on the window moves the cursor, a tap clicks where the cursor is, a tap and then a finger that stays down drags, two fingers scroll, and two that
tap are the right button. The iPad moves the cursor itself, in the step of the touch. It is an entity there with a `dv::input::CursorPlace` and an `Image`, which
`dv.cursor` draws; agents' code can stop that system, replace it and start it again like any other. The cursor's picture, where the program has put it and whether
the program has locked it stand in the window's `dv::process::WindowCursor`.

When several iPads show a program, it hears one of them at a time: the one whose finger or Pencil came down last while the one before held nothing down. A finger that
comes down meanwhile does nothing until it comes down again. Agents' code can name the iPad, for good or until another one touches, or have all of them heard at once:

```cpp
w.set(program, dv::process::ControlledBy{.iPad = machine, .how = dv::process::Control::Exclusive}); // or TakeOver, or Merge
```

The same component on the entities that show the window says on every iPad who has it. What the one before still held down is lifted first. That makes no wire and
takes none away, and the program keeps its size: code that wants another one for another iPad writes it.

The Pencil is a tablet's pen, with its pressure, tilt and roll, or the mouse where a program knows no pen. The keys of a keyboard whose `InputBinding` names the
program's entity reach the program too, and so does an `Input` of kind `Text` that agents' code raises there or on the window. One holds 16 bytes: longer text goes
as several, cut between characters. Taps made while a program is paused arrive when it goes on; agents' code that doesn't want them takes the wire off as it
pauses the program.

A launch spec that only gives another `display` resizes the program while it runs; any other change starts it anew. It draws as often as the display
of the iPad that controls it, or before one does as the fastest that has its window, and never more often than a `video_rate` that agents' code wrote.

On a machine with an NVIDIA GPU and no display, a Vulkan program can't present at all without a display server. So there it keeps `spec.display`, because it needs
its compositor to present, and agents' code adds DaVinci's Vulkan hook beside it, which takes each picture from the program itself. Both go into the launch spec
before the program starts, the hook by the full path of the file `VkLayer_davinci_hook.json` beside `davinci-node`:

```cpp
#include "davinci/lib/vulkan_hook.hpp"

spec.display = {1280, 720};                                   // its compositor, without which it can't present
dv::process::hook::add(spec, "/home/you/davinci-node-linux-x64/VkLayer_davinci_hook.json");
w.set(window, dv::RenderOn{dv::RenderMethod::VulkanHook});    // in place of Process; the other wires are the same
```

Stopping the node stops its programs: each gets SIGTERM, and what is left of it is killed after the grace its launch spec sets, 10 seconds if it sets none.
The board is saved before that wait, and the terminal says how long it can take.
If the board process crashes, its programs end at once. Nothing starts a program again by itself; agents' code does.

A Python program that was started this way can work on the board itself, with the calls that agents' code has. `import davinci` is there already, for any Python from 3.9 on:

```python
import davinci

w = davinci.connect()                  # its own copy of the board
Curve = w.type("chart::LossCurve")     # a component, by its name in C++
for step, loss in enumerate(train()):
    curve = w.get(Curve, chart)        # chart: the id of an entity
    curve.values[step] = loss
    w.set(chart, curve)
    w.push()                           # the board has it now
```

`w.pull()` brings the copy up to date, and `w.wait(chart)` sleeps until something changes there. `w.query(Ball).each_chunk(f)` hands out whole columns, as NumPy
arrays when NumPy is installed. Only the thread that connected can use the copy. When the agent that started the program is switched off for more than two
seconds, the board lets go of its copy: `w.pull()` gives False, `w.push()` raises, and `davinci.connect()` gives a new copy once the agent is on again. The
connection is only for programs that DaVinci started. What one of them starts in turn can connect too, if it keeps the open descriptor that `DAVINCI_BOARD`
names; Python's `subprocess` closes it unless `pass_fds` has it.

## Controllers, keyboards and mice on the node

Agents' code can use a controller, keyboard or mouse that is plugged into this machine: tell your agent that it is there, and what it should do.
Linux lets only root read input devices, so the node needs a rule that lets you read them, once:

```
echo "SUBSYSTEM==\"input\", KERNEL==\"event*\", OWNER=\"$USER\"" | sudo tee /etc/udev/rules.d/71-davinci-devices.rules
sudo udevadm control --reload-rules
sudo udevadm trigger --settle --subsystem-match=input
```

Every program that you run can then read them too, what you type included. Without the rule, the device's entity says that it can't be read.
Touchpads, touchscreens and pen tablets aren't read yet.
