# Agents' code

What C++ that an agent writes can do on a board, and what to know when writing it. `node/agent/api.hpp` has the calls of a snippet's top level,
`core/include/davinci/world.hpp` those of the `World`. The README says how to send code to a board and how to start programs.

## How code gets onto a board

Agents' C++ is compiled in the agent process (`davinci-agent-process`, one per board), which never runs any of it. The code process loads what is compiled and
runs it, and holds neither Clang nor LLVM. Every snippet is compiled in a forked child, so an error, a missing brace or a crash of Clang costs only that
compile. Later snippets know a snippet's names once it has started. One that throws or crashes as it starts leaves nothing behind. The compiler knows which
earlier snippets each one uses, and takes in only those, so its time and memory don't grow with the board.

Compiled code is saved beside its source and counts for one build of DaVinci and one kind of processor. A code process that starts loads it and compiles
nothing. For another build the sources are compiled again while the board steps, and a source that no longer compiles gives its author a notice. If the agent
process dies, agents' systems run on. A snippet that ran once and has finished, or whose systems and observers were all replaced, and that no other code uses,
is left out: its text stays, and later code that uses it brings it back.

The code of a system or an observer is a plain function, or a lambda that captures nothing: a code process that starts again finds functions by name, but not
what a lambda had captured. One that captures doesn't compile, and the message says what to do instead: keep the value in a component, or find the entity in the
function.

## Systems

Systems of agent code: a snippet's top level adds one with `dv::code_process::system(name, fn, how_often)`; it is kept only if the snippet compiled and started.
Its behavior is its name in its snippet's text, the same in every process that loads the session. On the main node each is a system of the board's world, last
in Systems, that runs in a turn of the code process: alone in it if it takes the `World`, while short ones that take queries share one. One that throws is told
once, and so is one that takes longer than a whole step.

Code that takes the `World` has the same calls, names and results as in DaVinci's own C++: `system`, `system_before`, `system_after`, `replace_system`,
`set_how_often`, `enable_system`, `remove_system`, `enable_author`, `on`, `on_add`, `on_set`, `on_remove` and `remove_observer` too, by the rules below. When
its turn is over the board does what it asked of the systems and observers and what else it left, in the order it was written, and tells the author what it
refused: with the snippet's answer if that waits for the turn, else as a notice.

How often a system runs, the same call for DaVinci's own and for agent code: every step unless it says otherwise, `once()`, `every(seconds)` or
`once_after(seconds)`, and `set_how_often(name, how_often)` later. Seconds are counted in board steps at the machine's own step rate, from when the system was
added, set or last ran. Counting goes on over a restart; time while the main node is off doesn't count. One that couldn't run when it was due runs once when it
can. One that runs once is removed after it ran and its name is free. Agent code can't tell a system of DaVinci's own that no agent replaced to run once.
`dv::code_process::once(fn)` is such a system without a name. A snippet's answer waits for all the code it runs once now, named or not, and brings what that
printed, that it threw, or why it won't run. What other code prints is told to its agent: when it ran once later, and else when it is something new. That is at
most once a second for each system and observer. What comes sooner is in the next notice, which holds up to 4 KB of that and says how many more there were. What
goes wrong is told the same way, apart from what it prints. The last 64 notices of each agent are kept.

Several systems at the same time, DaVinci's own and agents': a system is a function of the whole `World`, which runs alone, or of the queries it works on, such
as `[](Query<Pos, const Vel> moving, Commands& c)`, where `const` means that it only reads. Those that don't touch the same components run at the same time, and
two that do keep the order they were added in, so a step ends the same on every run with any number of threads. What such a system creates and deletes it writes
into its `Commands`, which are done before the next system that was added after it. `query.par_each(f)` splits one big loop. The main node gives its systems the
cores that the two pools beside the steps leave, and wakes another thread only for 50 us of work; an iPad keeps to one thread. A system starts as soon as those
it needs are done. Agents' systems that take queries have turns at the same time, on threads of the code process, but not beside DaVinci's own: on one thread,
and on another for each 50 us of work beside the longest chain of systems that wait for each other. A system of 50 us or more has a turn of its own, and shorter
ones share one up to that; with less than 50 us beside the longest system, all share one.

A name belongs to one system. `system` with a taken name is refused, and its author is told who has it. `replace_system(name, fn)` gives a system new code,
which runs from the next time it is due: it keeps its place, how often it runs and whether it is on, and its author is the new code's. Agent code can replace
one of DaVinci's own too, which is that agent's from then on. DaVinci's own code never runs in its place: not while no code process is attached, not after a
crash, not while its author is off, and not after it ran once, also not when the board opens again.

A crash, or a turn past its deadline, switches off that code and not the system: new code for it runs at once.

`enable_author(agent, on)` switches everything with one author, systems and observers. Agent 0 is DaVinci itself and can't be switched off. `World::systems()`
lists the systems of all four phases with how often they run, whether they are on, their author, and whether their code crashed; agent code reads that list, and
the library, as they were when the step began.

The board's session keeps the snippets, which give the code back, and the systems the board runs of them: name, behavior, author, how often and from which step
its seconds count, on or off, and whether it replaced one of DaVinci's own; and in the same way its observers, wherever code added them. A board that opens
again runs exactly those, so nothing that ran once runs again, and what was removed stays removed. It also keeps which of DaVinci's own are gone and the authors
that are off.

## Asynchronous systems

Training, a simulation or anything else that takes longer than a step runs beside the steps, in a process of its own, on its own copy of the board:

```cpp
dv::code_process::system("train", [](dv::World& w) {
    while (dv::pull(w)) {                                     // the copy is up to date; false once the system should stop
        const float loss = train_one_round();
        w.query<LossCurve>().each([&](dv::Id, LossCurve& curve) { curve.last = loss; });
        dv::push(w);                                          // what changed since the last push goes to the board, all of it or none
    }
}, dv::code_process::asynchronous);
```

`dv::wait(w)` sleeps until something changes on the board, and `dv::wait(w, entity)` until it does on that entity. `dv::tell_author(w, text)` tells the agent something with the
next push. A push brings only what the system changed: nothing it left alone is touched on the board.

## DaVinci's own systems

DaVinci's library is all of its own systems and observers by name, each with its phase and its place in the step, whether it runs or not: `World::library()`.
One leaves the step when agent code removes or replaces it, and never comes back by itself. `w.system("dv.ink.shape")`, a name without code, starts it again at
its place, as DaVinci adds it. What agent code stopped stays stopped when the board opens again, and what it set on one of DaVinci's own, such as how often it
runs, stays set.

Agent code can't change eight of DaVinci's own in any way, on any machine, and its author is told why: `dv.save`, `dv.payloads`, `dv.derive` and
`dv.text.changed` have to see every step, `dv.load` reads the board's files, and `dv.code_process`, `dv.code_process.observers` and `dv.running` run agent code.
DaVinci's own C++ can change them.

DaVinci's asynchronous systems are in the library too. One that is stopped ends, and started again it begins from the top. `dv.running`, which writes what they
handed in, comes after every other system in Systems, also after one placed after it. Agent code can stop such a system, start it and switch it on and off, but
not yet give it new code or say how often it runs, and a turn can't add one yet; its author is told so.

## Observers and events

Observers of agent code: a snippet's top level registers one by name with `dv::code_process::on<E>`, `on_add<T>`, `on_set<T>` or `on_remove<T>`, and a turn with
the `World`'s calls of the same names, for every entity or, with an entity first, for that one, whose end it doesn't outlive; `system` takes an entity in the
same way. An observer is kept only if the snippet compiled and started; its type is described from the compiler once the snippet compiled and registered on the
board as agent code's types are. `on_set` hears a value only when it is new or really different, `on_remove` hears the last one, and `also_existing` has an
observer hear what is already there when it is added, not when its code loads again. On the node each is an observer of the board's own world, and what one
round of them heard goes to the code process as one turn at the round's end (the system `dv.code_process.observers`), one turn for each agent whose observers
hear it, written as that agent, so what the observers change or send is heard in the next round of the same step. Each observer runs named as running, so a
crash or a missed deadline switches it off and its agent is told, with event_step() the step the event was sent at; one that throws is told once. What happens
while there is no code process waits, also while the board opens again, and is told in order once there is one; after a crash that is also what came after the
event that crashed, but nothing for the observer that is off. So by the time an observer runs, the component or the entity can be gone. A name belongs to the
agent that has it: another agent's observer of that name is refused and its author is told, as is one with a name of DaVinci's own, also while that one is
stopped, and the same agent gives its own observer new code. `w.remove_observer(name)` takes one away, for good. Notices such as WriteDropped are ordinary
events to it.

## What a turn reads and writes

Agent code's world is deferred: it reads and writes the values of components entities already have in
place; creates, deletes, adds, removes, reparenting, copies, types new to the board, payloads it stores, routed writes and events go back with the turn's answer
as commands, payloads first, and the board process applies them as the board's own writes, so Access applies and other devices' entities are routed to their
owners. New entities have their ids at once, reserved from the board's counter. A struct agent code defines is a component laid out by the compiler (the core's
compiled-layout lookup, keyed by its C++ name), registered the first time agent code uses it, with its source; the board's own types keep their layouts. The
board process trusts nothing it is sent: ids the code process never reserved, wrong sizes and unsound layouts are refused.

What a turn makes (entities, new components, copies, a new order among siblings) is there to read from the next turn on. A value written to a component that is
there already can be read at once, unless the turn removed the component first. So an `on_set` that a turn hands in hears what the same turn makes after it, but
not what it writes to a component that was there before: it hears the next write.

`w.try_write<T>(id)` gives nothing to write when the entity or the component is gone, where `w.write<T>(id)` ends the process; `w.single<T>()` is the one entity
with a `T`, none if there are none or several; `w.step_seconds()` is the measured time since the machine's last step, and 0 in an iPad's first step after its
app was in the background; `dv::describe(w, id)` is an entity's components and values as text.

`dv::order::to_front(w, id)`, `to_back` and `place_above` need no index in agent code: they go to the board process as commands, which finds the key among that
one parent's children. `dv::order::children(w, parent, f)` gives them in their order.

What a finger or the pen holds is left alone with `.without<dv::input::Held>()` in the query, not with an `if` in the loop: held entities are then never
visited, so nothing about them is written or marked as changed.

## Components whose fields change

A snippet that defines a component of the board with other fields changes it for everyone. All snippets that use it are compiled again and started beside the
code that runs. Then, between two steps, every value gets the new fields and the new code runs in place of the old: fields of the same name keep their values,
new ones start with the value the definition gives them. If code that goes on running doesn't fit the new fields, or a value would be lost because a field's
type can't hold it, nothing changes, and the author is told why and whose code it is. A snippet can bring replace_system code for the systems that don't fit.
Variables of code that was compiled again start afresh, and observers hear nothing of the change itself. A component that contains the changed one changes with
it. Nothing else gives a component other fields: code that has its own idea of them writes nothing to it, and its author is told.

Known limit: a component can't go back to exactly the fields it had before (the core binds each layout once), and its author is told so.

## On an iPad

Agent code for an iPad: the same calls with the machine first, `system(dv::Machine{ipad}, name, fn, how_often)`, `replace_system` and `on<E>`, from the top
level or a turn, put it into that iPad's tree. The agent process compiles the snippet, with those it uses, to WebAssembly too. That goes into the list of the
tree's systems, which is saved and synced, so the iPad runs it also while it is disconnected and has it again when it comes back; the C++ stays on the main
node. Its name is a string literal and stands for one system or one observer in that tree. The code is a function by its name, or a lambda of the snippet, which
can't use what the function around it declares, such as a `constexpr`; what only the main node can do belongs in another snippet. Each system there has its own
copy of a snippet's globals, and `every(N)` starts over when the app is opened again or new code arrives, because an iPad stores nothing of a board. When a
component it uses gets other fields, it is compiled again with the main node's code, and the iPad knows the fields before the code. What crashes there or takes
longer than 0.1 s is off until corrected code is handed in for it, and its author is told; what an agent wrote is off there too while the agent is switched off.
An asynchronous system stays on the main node. The main node's observer `on_join_ipad` puts DaVinci's own into a new iPad's tree; agent code that takes its
place must also name `dv.receive_events` and `dv.send_events`, or wires to that iPad carry nothing.

## Several iPads on one board

Several iPads on one board: agent code makes an entity once, under the board of any one iPad, and `dv.share` copies it under the others'. Each iPad has its
copy, and what is written to one of them reaches all. A query meets the entity and all its copies; with `.without<dv::share::Copy>()` it visits each once. A tap
with a wire to the main node is heard once, on the entity agent code made, whichever iPad was tapped; that iPad is `dv::machines::machine_of(w, tap.viewer)`.
`dv::share::keep_own(w, id)` keeps an entity and all under it for the one iPad whose board it is under, and `keep_own(w, id, types)` only those components of
it. (`davinci/lib/share.hpp`)

## Shaders

Shaders of agent code: `dv::code_process::shader(w, slang)` gives a shader for a render description's pipelines. The text is a string literal, which the agent
process compiles with the snippet to SPIR-V and Metal source; an error in it comes back with its line, and the snippet is refused. The bytes are payloads that
stay, in memory and in saves, while an entity is drawn by a description that names them. An entity whose new description isn't all on a machine yet keeps its
look there. Where its description can't be drawn, it is drawn as its kind is, that machine sets `RenderFailure` on it with the reason, which is never saved, and
the agent that brought the shader is told.

A look that uses a depth texture draws inside its entity's bounds: what lies outside may be hidden by a neighbour. A wider part, such as a stand or a glow
around a model, is an entity of its own.

## Between machines

Nothing goes from one machine to another because of what code does on one of them, apart from each machine's own tree, which is the same there and on the main
node, and what iPads on one board share. Agents' code makes every other wire by hand, and changes and removes it:

- An event stays on the machine where it was raised. `dv::SendTo<E>{machine}` on an entity sends events of type `E` raised on it to that machine too.
- `dv::StreamSource` on one entity and `dv::StreamSink{source}` on another carry a stream, such as the picture of a program. `dv::RenderOn` only says who draws.

A shared entity is copied with the wires on it.

## Good to know

- Count time with `w.step_seconds()` and multiply by it; don't divide by it. It is 0 in an iPad's first step after its app was in the background.
- While a board opens on an iPad, a query there sees what has come so far, and an observer hears the rest as it comes.
- A 3D model's unit is one point of the board. A file made in metres is tiny until its `Placement` is scaled up.
- Bytes that change all the time belong in a component of their own, not in the one that also holds a picture or a file.
- A program's `memory_max` and `memory_high` count its compositor too.
