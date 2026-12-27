"""Runs the same cells in several builds by turns on one machine, and writes their medians with ranges as tables."""
import json
import os
import statistics
import subprocess
import sys
import threading
import time

SESSIONS, ROUNDS = int(os.environ["SESSIONS"]), int(os.environ["ROUNDS"])
PATIENCE = 600
KINDS = {"Placement, 88 bytes": 0, "4 bytes": 1, "256 bytes": 2, "4 bytes, sparse": 3}
CHANGES = ["none", "one", "1 in 64", "all"]
SIZES = {1000: 9, 10000: 5, 100000: 3}
PLAIN = ["idle_step_us", "each_us", "collect_us", "step_us", "each_tracked_us", "each_chunk_us", "sparse_each_us", "write_us", "set_us", "make_and_delete_us", "attach_and_detach_us"]


class Program:
    def __init__(self, name, path):
        self.name = name
        self.log = open(f"log-{name}.txt", "a")
        self.p = subprocess.Popen([path], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=self.log, text=True, bufsize=1)
        self.answer()

    def answer(self):
        timer = threading.Timer(PATIENCE, self.p.kill)
        timer.start()
        try:
            for line in self.p.stdout:
                if line.startswith("@"):
                    return json.loads(line[1:])
                self.log.write(line)
        finally:
            timer.cancel()
        self.log.flush()
        sys.exit(f"{self.name} ended:\n" + open(self.log.name).read()[-4000:])

    def ask(self, command):
        self.p.stdin.write(command + "\n")
        return self.answer()

    def end(self):
        self.p.stdin.close()
        self.p.stdout.read()
        if self.p.wait(60):
            sys.exit(f"{self.name} ended with {self.p.returncode}")


def first_and_every(change, rows):
    return {"none": (0, 0), "one": (rows // 2, 0), "1 in 64": (1, 64), "all": (1, 1)}[change]


def cells():
    out = {"nothing": "cell 0 0 0 0 0 9"}
    for kind in list(KINDS)[:3]:
        for rows, times in SIZES.items():
            for change in CHANGES:
                first, every = first_and_every(change, rows)
                out[(kind, rows, change)] = f"cell {KINDS[kind]} {rows} 0 {first} {every} {times}"
    for name, kind, how in [("each_tracked", 0, 1), ("write", 0, 2), ("set", 0, 3), ("sparse each", 3, 0)]:
        out[name] = f"cell {kind} 10000 {how} 1 64 5"
    return out


def in_turns(programs, r):
    """Whose turn it is first goes round, so that no build always follows the same one."""
    k = r % len(programs)
    return programs[k:] + programs[:k]


def number(v):
    if abs(v) >= 100:
        return f"{v:,.0f}"
    return f"{v:.1f}" if abs(v) >= 10 else f"{v:.2f}"


def spread(values, scale=1.0):
    v = [x * scale for x in values]
    return f"{number(statistics.median(v))} ({number(min(v))}–{number(max(v))})"


def table(title, head, rows):
    print(f"\n### {title}\n\n| {' | '.join(head)} |\n|{'---|' * len(head)}")
    for row in rows:
        print(f"| {' | '.join(row)} |")


def memory_of(programs):
    """The first loops of a new program, one component after another."""
    memory = {p.name: {"compiled": p.ask("memory")} for p in programs}
    for kind, code in list(KINDS.items())[:3]:
        for p in programs:
            for _ in range(3):
                p.ask(f"cell {code} 100000 0 1 1 1")
            memory[p.name][kind] = p.ask("memory")
    return memory


def main():
    builds = [a.split("=", 1) for a in sys.argv[1:]]
    names = [name for name, _ in builds]
    todo = cells()
    results, memory = {}, None
    start = time.time()

    def each_in_turn(programs, r, cell, command):
        for p in in_turns(programs, r):
            results.setdefault((cell, p.name), []).append(p.ask(command))

    # New programs for each session, as where a program's memory happens to lie makes it faster or slower throughout.
    for session in range(SESSIONS):
        programs = [Program(name, path) for name, path in builds]
        rounds = range(session * ROUNDS, (session + 1) * ROUNDS)
        for r in rounds:
            each_in_turn(programs, r, "plain before", "plain")
        for p in programs:
            p.ask("compile")
        memory = memory or memory_of(programs)
        for r in rounds:
            for p in programs:
                p.ask("save_anew")
            for cell, command in todo.items():
                each_in_turn(programs, r, cell, command)
        for r in rounds:
            each_in_turn(programs, r, "plain after", "plain")
        # The first few fill the compiler's caches. Ten small ones, as each names a function of the one before.
        for p in programs:
            for lines in [10] * 10 + [200]:
                p.ask(f"compile_time {lines}")
        for r in range(10):
            each_in_turn(programs, r, "10 lines", "compile_time 10")
        for r in range(5):
            each_in_turn(programs, r, "200 lines", "compile_time 200")
        for p in programs:
            p.end()
        print(f"{time.time() - start:7.0f} s  session {session + 1} of {SESSIONS}", file=sys.stderr, flush=True)
    with open("results.json", "w") as f:
        json.dump({"results": [[list(k), v] for k, v in results.items()], "memory": memory}, f, default=str)

    def of(cell, program, what):
        return [x[what] for x in results[(cell, program)]]

    print(f"Medians of {SESSIONS * ROUNDS} rounds in {SESSIONS} sessions of new programs, with the lowest and highest.")
    for what, title, scale in [("loop_us", "The loop and the end of its turn, in the code process, µs", 1), ("collect_us", "Collecting its changes, in the main process, µs", 1),
                               ("step_us", "The whole step on the main node, ms", 1e-3), ("until_there_us", "The main thread's work until the iPad has it all, ms", 1e-3),
                               ("sent", "Bytes sent, KB", 1e-3), ("saved", "Bytes saved, KB", 1e-3)]:
        rows = []
        for cell in todo:
            label = [cell, "", ""] if isinstance(cell, str) else [cell[0], f"{cell[1]:,}", cell[2]]
            rows.append(label + [spread(of(cell, n, what), scale) for n in names])
        table(title, ["component", "entities", "changed"] + names, rows)
    for when in ["plain before", "plain after"]:
        table(f"Steps without agents' code, µs, {when.split()[1]} any ran", ["what"] + names, [[w[:-3].replace("_", " ")] + [spread(of(when, n, w)) for n in names] for w in PLAIN])
    table("Compiling agents' code, from its source to its systems named, ms", ["snippet"] + names, [[c] + [spread(of(c, n, "compile_us"), 1e-3) for n in names] for c in ["10 lines", "200 lines"]])
    rows = []
    for what in ["code_process", "main_process", "world_heap"]:
        for when in memory[names[0]]:
            rows.append([what.replace("_", " "), when] + [number(memory[n][when][what] / 2**20) for n in names])
    table("Memory, MB, after loops over 100,000 of each", ["where", "after"] + names, rows)


main()
