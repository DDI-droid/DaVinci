#!/usr/bin/env python3
# One-shot test: drives the real org.freedesktop.portal.ScreenCast handshake
# (CreateSession -> SelectSources -> Start) and prints the PipeWire node id it returns.
# Not part of the build -- a verification script for docs/node-framework-design.md §8.
import sys

import dbus
import dbus.mainloop.glib
from gi.repository import GLib

dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
bus = dbus.SessionBus()
portal = bus.get_object("org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop")
screencast = dbus.Interface(portal, "org.freedesktop.portal.ScreenCast")

loop = GLib.MainLoop()
result = {}


def on_response(response_code, results, step):
    result[step] = (response_code, dict(results))
    print(f"[{step}] response_code={response_code} results={dict(results)}")
    if response_code != 0:
        print(f"FAIL: {step} returned non-zero response code")
        loop.quit()
        return
    if step == "CreateSession":
        start_select_sources(results["session_handle"])
    elif step == "SelectSources":
        start_start(result["CreateSession"][1]["session_handle"])
    elif step == "Start":
        loop.quit()


def watch_request(path, step):
    bus.add_signal_receiver(
        lambda code, res: on_response(code, res, step),
        signal_name="Response",
        dbus_interface="org.freedesktop.portal.Request",
        path=path,
    )


def start_create_session():
    path = screencast.CreateSession(
        {"session_handle_token": "davinci_test_session", "handle_token": "davinci_test_create"}
    )
    watch_request(path, "CreateSession")


def start_select_sources(session_handle):
    path = screencast.SelectSources(
        session_handle,
        {"types": dbus.UInt32(1), "multiple": False, "handle_token": "davinci_test_select"},
    )
    watch_request(path, "SelectSources")


def start_start(session_handle):
    path = screencast.Start(session_handle, "", {"handle_token": "davinci_test_start"})
    watch_request(path, "Start")


def timeout():
    print("FAIL: timed out waiting for portal response")
    loop.quit()
    return False


GLib.timeout_add_seconds(15, timeout)
start_create_session()
loop.run()

start_result = result.get("Start")
if start_result and start_result[0] == 0:
    streams = start_result[1].get("streams")
    if streams:
        node_id = streams[0][0]
        print(f"PASS: real PipeWire node id from ScreenCast portal: {node_id}")
        sys.exit(0)
print("FAIL: no stream/node id in Start response")
sys.exit(1)
