"""Connects in a thread and changes a value without a push; the thread has ended by the end of the program, or goes on."""
import sys
import threading
import time

import davinci

id, goes_on = int(sys.argv[1]), sys.argv[2] == "goes on"
changed = threading.Event()


def work():
    w = davinci.connect()
    w.set(id, w.type("chart::Ball")(1))
    changed.set()
    if goes_on:
        time.sleep(60)


threading.Thread(target=work, daemon=goes_on).start()
assert changed.wait(30)
