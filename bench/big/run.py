#!/usr/bin/env python3
"""Drives bench_big: makes a board, opens it on a main node, has an iPad join it over a network of a given speed, work on it, drop and come back; one JSON line per result."""

from __future__ import annotations

import argparse
import json
import pathlib
import queue
import shlex
import shutil
import subprocess
import sys
import threading
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "quic"))
import run as net  # noqa: E402

# An app put aside keeps its link, so however long it was away it gets only what changed; one that iOS ended joins anew.
SHORT_AWAY, LONG_AWAY = 3, 25
SNAPSHOT_AFTER_STEPS = 600
WORK = 8  # seconds of each kind of work
net.PROFILES["shaped50_rtt20"] = dict(net.PROFILES["shaped50_rtt10"], rtt=20)
SPEEDS = {"1gbit": "lan1g_rtt0.5_s", "50mbit": "shaped50_rtt10", "50mbit20": "shaped50_rtt20", "far": "fast200_rtt150_s"}


class Program:
    """A bench_big that runs: what it prints, and a line to tell it."""

    def __init__(self, command: list[str], note) -> None:
        self.process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.lines: queue.Queue[dict | None] = queue.Queue()
        self.note = note
        threading.Thread(target=self.read, daemon=True).start()

    def read(self) -> None:
        for line in self.process.stdout:
            result = json.loads(line)
            self.note(result)
            self.lines.put(result)
        self.lines.put(None)

    def tell(self, line: str) -> None:
        if self.process.poll() is None:
            self.process.stdin.write(line + "\n")
            self.process.stdin.flush()

    def until(self, key: str, value: str | None = None, patience: float = 600) -> dict | None:
        """The next result with this key, or with this value for it; none when it doesn't come."""
        end = time.monotonic() + patience
        while (left := end - time.monotonic()) > 0:
            try:
                result = self.lines.get(timeout=left)
            except queue.Empty:
                break
            if result is None:
                self.lines.put(None)
                break
            if key in result and value in (None, result[key]):
                return result
        self.note({"case": "never", "key": key, "value": value, "exit": self.process.poll()})
        return None

    def quit(self) -> None:
        self.tell("quit")
        try:
            self.process.wait(timeout=600)
        except subprocess.TimeoutExpired:
            self.process.kill()
        if self.process.returncode:
            self.note({"case": "exit", "code": self.process.returncode})


class Run:
    def __init__(self, args: argparse.Namespace) -> None:
        self.args = args
        self.where = {"kind": args.kind, "things": args.things, "net": args.net, "machine": args.machine}
        if args.records or args.ask_again:
            self.where |= {"records": args.records, "ask_again": args.ask_again}
        self.work = pathlib.Path(args.work).resolve()
        self.work.mkdir(parents=True, exist_ok=True)
        self.made = self.work / f"{args.kind}-{args.things}"
        # What this run works on, so the one that was made stays as it is.
        self.dir = str(self.work / "open")
        self.settings = [f"records={args.records}"] if args.records else []
        self.shaders = f"shaders={args.shaders}"
        self.programs = 0
        self.loopback = args.net == "loopback"
        for name in ("main", "ipad", "second"):
            if not (self.work / f"{name}.pem").exists():
                subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes", "-days", "2", "-subj", f"/CN={name}", "-keyout",
                                str(self.work / f"{name}.key"), "-out", str(self.work / f"{name}.pem")], check=True, capture_output=True)

    def note(self, result: dict) -> None:
        line = json.dumps(self.where | {"at": round(time.monotonic(), 2)} | result)
        print(line, flush=True)
        with open(self.args.output, "a", encoding="utf-8") as out:
            out.write(line + "\n")

    def identity(self, name: str) -> list[str]:
        return [str(self.work / f"{name}.pem"), str(self.work / f"{name}.key")]

    def program(self, where: str, *args: str) -> Program:
        self.programs += 1
        under = shlex.split(self.args.under.replace("{program}", f"{args[0]}-{self.programs}"))
        return Program(([] if self.loopback else net.ns(where)) + under + [self.args.binary, *args], self.note)

    def make(self) -> None:
        if (self.made / "plan.txt").exists():
            return
        made = Program([self.args.binary, "make", str(self.made), self.args.kind, str(self.args.things), *self.identity("main"), *self.identity("ipad")], self.note)
        if made.process.wait() != 0:
            raise RuntimeError("the board was not made")

    def fresh(self) -> None:
        shutil.rmtree(self.dir, ignore_errors=True)
        shutil.copytree(self.made, self.dir)

    def main_node(self, *more: str) -> tuple[Program, str]:
        listen = "127.0.0.1:0" if self.loopback else f"{net.IP_SERVER}:{net.PORT}"
        node = self.program(net.NS_SERVER, "main", self.dir, listen, *self.identity("main"), self.shaders, *self.settings, *more)
        endpoint = node.until("endpoint")
        if not endpoint:
            raise RuntimeError("the main node did not open the board")
        return node, endpoint["endpoint"]

    def ipad(self, endpoint: str, name: str) -> Program:
        asks = [f"ask_again={self.args.ask_again}"] if self.args.ask_again else []
        blind = ["draws=no"] if self.args.blind else []
        return self.program(net.NS_CLIENT, "ipad", self.dir, endpoint, *self.identity(name), *self.settings, *asks, *blind)

    def both(self, label: str, seconds: float = 0) -> None:
        """What both sides measured since the last time, after so long."""
        time.sleep(seconds)
        for program in (self.node, self.pad):
            program.tell(f"stats {label}")
            program.until("during", label)

    def while_doing(self, label: str, start: list[tuple[Program, str]], stop: list[tuple[Program, str]]) -> None:
        for program, line in start:
            program.tell(line)
        time.sleep(1)
        self.both("settling")
        self.both(label, WORK)
        for program, line in stop:
            program.tell(line)
        time.sleep(2)
        self.both("settling")

    def away(self, label: str, seconds: float, times: int, percent: float = 0) -> None:
        self.pad.tell("drop")
        time.sleep(1)
        if percent:
            self.node.tell(f"change {percent}")
            self.node.until("case", "changed")
        self.node.tell("mark")
        time.sleep(seconds)
        self.both("away")
        self.pad.tell(f"back {times}")
        self.pad.until("case", "back")
        time.sleep(1.5)  # the hash check that follows
        self.both(label)

    def join(self) -> bool:
        self.node, endpoint = self.main_node()
        self.endpoint = endpoint
        self.node.until("case", "loaded")
        time.sleep(3)
        self.node.tell("stats alone")
        self.node.until("during", "alone")
        self.pad = self.ipad(endpoint, "ipad")
        here = self.wait_for_all()
        time.sleep(2)  # the hash check that follows
        self.both("joining")
        return here is not None

    def wait_for_all(self) -> dict | None:
        """Until the iPad has everything; with --watch, what both sides have waiting is noted on the way."""
        over = threading.Event()

        def ask() -> None:
            while not over.wait(self.args.watch):
                self.node.tell("stats on_the_way")
                self.pad.tell("stats on_the_way")

        if self.args.watch:
            threading.Thread(target=ask, daemon=True).start()
        here = self.pad.until("case", "all", self.args.patience)
        over.set()
        return here

    def desk(self) -> None:
        """Work on the board while both are there."""
        self.both("rest", WORK)
        self.while_doing("drawing", [(self.pad, "draw 1")], [(self.pad, "draw 0")])
        self.while_doing("moving", [(self.node, "move 1000")], [(self.node, "move 0")])
        self.both("settling", 2)
        for command, case in (("hit 1000", "hit"), ("erase 20", "erase"), ("cut", "cut")):
            self.pad.tell(command)
            self.pad.until("case", case)
        self.both("settling")

    def looks(self, program: Program) -> None:
        for look in ("normal", "whole", "pan"):
            program.tell(f"look {look}")
            time.sleep(2)
            program.tell("stats settling")
            program.until("during", "settling")
            time.sleep(WORK)
            program.tell(f"stats look_{look}")
            program.until("during", f"look_{look}")
        program.tell("look normal")

    def near(self, program: Program) -> None:
        """What the scene holds, and what in view is empty, while the view moves as people move it."""

        def after(label: str, seconds: float) -> None:
            time.sleep(seconds)
            for each in [program, *([self.node] if hasattr(self, "node") else [])]:
                each.tell(f"stats {label}")
                each.until("during", label)

        program.tell("look normal")
        after("settling", 4)
        after("close_up", WORK)
        program.tell("look pinch")
        after("pinch", 1)
        after("filling", 20 if self.args.things < 50000 else 45)
        after("whole", WORK)
        program.tell("look close")
        after("close", 1)
        after("settling", 5)
        after("close_again", WORK)
        program.tell("look glide")
        for part in range(6):
            after(f"glide_{part + 1}", 10)
        for turn in range(3):
            program.tell("look normal")
            after("settling", 4)
            program.tell("look flick")
            after(f"flick_{turn + 1}", 4)
        program.tell("look normal")
        after("settling", 4)
        program.tell("look corner")
        after("corner", 2)
        program.tell("look normal")
        after("settling", 4)

    def second_ipad(self) -> None:
        second = self.ipad(self.endpoint, "second")
        if second.until("case", "joined"):
            time.sleep(10)
        self.node.tell("stats second_ipad")
        self.node.until("during", "second_ipad")
        second.quit()

    def snapshot(self) -> None:
        node, _ = self.main_node(f"snapshot_every={SNAPSHOT_AFTER_STEPS}")
        node.tell("draw 1")
        node.until("case", "snapshot")
        node.tell("draw 0")
        node.quit()

    def alone(self) -> None:
        pad = self.program(net.NS_CLIENT, "alone", self.dir, self.shaders)
        if not pad.until("during", "loading", self.args.patience):
            return
        if "near" in self.args.parts:
            self.near(pad)
            pad.quit()
            return
        self.looks(pad)
        pad.tell("draw 1")
        time.sleep(WORK)
        pad.tell("stats drawing")
        pad.tell("draw 0")
        for command in ("hit 1000", "erase 20", "cut"):
            pad.tell(command)
        pad.until("case", "cut")
        pad.quit()

    def __call__(self) -> None:
        if not self.loopback:
            net.setup(net.PROFILES[SPEEDS[self.args.net]], False, self.work)
        self.make()
        self.fresh()
        if "alone" in self.args.parts:
            self.alone()
        if "join" in self.args.parts:
            if self.join():
                if "work" in self.args.parts:
                    self.desk()
                if "looks" in self.args.parts:
                    self.looks(self.pad)
                if "near" in self.args.parts:
                    self.near(self.pad)
                if "away" in self.args.parts:
                    self.away("back_soon", SHORT_AWAY, 1)
                    self.away("back_later", LONG_AWAY, 2, 1)
                if "second" in self.args.parts:
                    self.second_ipad()
            self.pad.quit()
            self.node.quit()
        if "snapshot" in self.args.parts:
            self.snapshot()


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True)
    parser.add_argument("--work", required=True, help="a folder for boards and keys; a board there already is used again")
    parser.add_argument("--kind", default="handwriting", choices=["handwriting", "mixed", "centred", "photos"])
    parser.add_argument("--things", type=int, default=10000)
    parser.add_argument("--net", default="1gbit", choices=[*SPEEDS, "loopback"])
    parser.add_argument("--parts", default="join,work,away", type=lambda s: s.split(","), help="of join, work, looks, near, away, second, snapshot and alone")
    parser.add_argument("--under", default="", help="a command that both programs run under, such as a profiler; {program} in it is replaced by a name of each")
    parser.add_argument("--blind", action="store_true", help="the iPad has its whole tree and draws nothing")
    parser.add_argument("--shaders", required=True, help="a folder with the scene's shaders, as the GPU tests hand them on")
    parser.add_argument("--records", type=int, default=0, help="records a link queues at a time, instead of the product's")
    parser.add_argument("--watch", type=int, default=0, help="seconds between notes of what both sides have waiting while the iPad joins")
    parser.add_argument("--ask-again", type=int, default=0, help="steps until the iPad asks again for a payload that hasn't come, instead of the product's")
    parser.add_argument("--patience", type=float, default=300, help="seconds an iPad gets to have everything")
    parser.add_argument("--machine", default="")
    parser.add_argument("--output", default="big.jsonl")
    run = Run(parser.parse_args())
    try:
        run()
    finally:
        if not run.loopback:
            net.teardown()


if __name__ == "__main__":
    main()
