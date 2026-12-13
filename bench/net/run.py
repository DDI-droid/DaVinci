#!/usr/bin/env python3
"""Run the R11 loopback QUIC/UDP matrix on a GitHub-hosted Linux runner."""

from __future__ import annotations

import argparse
import atexit
import csv
import json
import pathlib
import re
import resource
import signal
import subprocess
import sys
import time
from typing import Any

RTTS_MS = (0, 10, 50, 150)
LATENCY_SECONDS = 3
THROUGHPUT_SECONDS = 3
QUIC_PORT = 4433
UDP_PORT = 54321


def child_cpu_ns() -> int:
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    return int((usage.ru_utime + usage.ru_stime) * 1_000_000_000)


def udp_out_datagrams() -> int:
    lines = pathlib.Path("/proc/net/snmp").read_text().splitlines()
    for index in range(len(lines) - 1):
        if lines[index].startswith("Udp:") and lines[index + 1].startswith("Udp:"):
            headers = lines[index].split()[1:]
            values = lines[index + 1].split()[1:]
            return int(values[headers.index("OutDatagrams")])
    raise RuntimeError("could not read IPv4 UDP counters from /proc/net/snmp")


def clear_netem(strict: bool = True) -> None:
    shown = subprocess.run(
        ["sudo", "tc", "qdisc", "show", "dev", "lo"],
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=False,
    )
    if shown.returncode != 0:
        if strict:
            raise RuntimeError(f"could not inspect loopback qdisc: {shown.stderr.strip()}")
        return
    roots = [line for line in shown.stdout.splitlines() if " root " in f" {line} "]
    if not roots:
        if strict:
            raise RuntimeError("tc did not report a root qdisc on loopback")
        return
    root_kind = roots[0].split()[1]
    if root_kind == "noqueue":
        return
    if root_kind != "netem":
        if strict:
            raise RuntimeError(f"refusing to replace unexpected loopback root qdisc: {roots[0]}")
        return
    deleted = subprocess.run(
        ["sudo", "tc", "qdisc", "del", "dev", "lo", "root"],
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=False,
    )
    if deleted.returncode != 0 and strict:
        raise RuntimeError(f"could not remove netem qdisc: {deleted.stderr.strip()}")
    if deleted.returncode == 0:
        remaining = subprocess.run(
            ["sudo", "tc", "qdisc", "show", "dev", "lo"],
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            check=False,
        )
        if remaining.returncode != 0 or any(
            line.startswith("qdisc netem ") for line in remaining.stdout.splitlines()
        ):
            if strict:
                raise RuntimeError("netem qdisc remained after deletion")


def configure_netem(scenario: dict[str, Any], log_path: pathlib.Path) -> None:
    clear_netem()
    delay_ms = scenario["rtt_target_ms"] / 2
    jitter_ms = scenario["jitter_ms"]
    loss_percent = scenario["loss_percent"]
    rate_kbit = scenario["rate_kbit"]
    if delay_ms == 0 and jitter_ms == 0 and loss_percent == 0 and rate_kbit is None:
        log_path.write_text("No root netem qdisc for the clean 0-ms case.\n", encoding="utf-8")
        return

    delay = "1us" if delay_ms == 0 and jitter_ms else f"{delay_ms:g}ms"
    command = ["sudo", "tc", "qdisc", "replace", "dev", "lo", "root", "netem", "delay", delay]
    if jitter_ms:
        command.extend([f"{jitter_ms:g}ms", "distribution", "normal"])
    if loss_percent:
        command.extend(["loss", "random", f"{loss_percent:g}%"])
    if rate_kbit is not None:
        command.extend(["rate", f"{rate_kbit}kbit"])
    completed = subprocess.run(command, text=True, capture_output=True, check=False)
    log_path.write_text(
        "$ " + " ".join(command) + "\n" + completed.stdout + completed.stderr,
        encoding="utf-8",
    )
    if completed.returncode != 0:
        raise RuntimeError(f"tc netem setup failed: {completed.stderr.strip()}")


def server_commands(args: argparse.Namespace, output_dir: pathlib.Path) -> dict[str, tuple[list[str], int]]:
    lsquic_port = 12345
    return {
        "msquic": ([args.msquic, f"-port:{QUIC_PORT}", "-exec:lowlat", "-cc:cubic"], QUIC_PORT),
        "picoquic": (
            [
                args.picoquic,
                "-p",
                str(QUIC_PORT),
                "-a",
                "perf",
                "-G",
                "cubic",
                "-c",
                str(args.certificate),
                "-k",
                str(args.private_key),
                "-F",
                str(output_dir / "picoquic-server.csv"),
            ],
            QUIC_PORT,
        ),
        "lsquic": (
            [
                args.lsquic,
                "-s",
                f"127.0.0.1:{lsquic_port}",
                "-c",
                f"localhost,{args.certificate},{args.private_key}",
                "-g",
                "-j",
                "-A",
                "1",
                "-L",
                "error",
            ],
            lsquic_port,
        ),
    }


def capture_tc_stats(path: pathlib.Path) -> None:
    completed = subprocess.run(
        ["sudo", "tc", "-s", "qdisc", "show", "dev", "lo"],
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        check=False,
    )
    path.write_text(completed.stdout, encoding="utf-8")


def start_server(command: list[str], log_path: pathlib.Path) -> tuple[subprocess.Popen[str], Any]:
    log_file = log_path.open("w", encoding="utf-8")
    process = subprocess.Popen(
        command,
        stdout=log_file,
        stderr=subprocess.STDOUT,
        text=True,
        start_new_session=True,
    )
    time.sleep(0.5)
    if process.poll() is not None:
        log_file.close()
        raise RuntimeError(f"server exited with status {process.returncode}; see {log_path}")
    sockets = subprocess.run(["ss", "-H", "-lunp"], text=True, capture_output=True, check=False)
    log_path.with_name(log_path.stem + "-sockets.log").write_text(
        sockets.stdout + sockets.stderr, encoding="utf-8"
    )
    return process, log_file


def stop_server(process: subprocess.Popen[str], log_file: Any) -> None:
    try:
        if process.poll() is None:
            try:
                process.terminate()
            except ProcessLookupError:
                pass
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait(timeout=5)
    finally:
        log_file.close()


def attach_process_metrics(record: dict[str, Any], child_cpu_before: int, udp_before: int) -> None:
    process_cpu = child_cpu_ns() - child_cpu_before
    udp_out = udp_out_datagrams() - udp_before
    record["total_process_cpu_ns"] = process_cpu
    record["host_udp_out_datagrams"] = udp_out
    record["process_cpu_ns_per_udp_datagram"] = process_cpu / udp_out if udp_out else None


def run_client(
    command: list[str],
    label: str,
    log_path: pathlib.Path,
    parser: str,
) -> dict[str, Any]:
    started = time.monotonic()
    completed = subprocess.run(command, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False, timeout=90)
    elapsed_seconds = time.monotonic() - started
    log_path.write_text("$ " + " ".join(command) + "\n" + completed.stdout, encoding="utf-8")
    record: dict[str, Any] = {
        "command": command,
        "exit_code": completed.returncode,
        "elapsed_seconds": elapsed_seconds,
        "raw_log": str(log_path),
    }
    if completed.returncode != 0:
        record["error"] = f"{label} exited with status {completed.returncode}"
        return record
    if parser == "latency":
        match = re.search(
            r"Result:\s*([\d,]+)\s*RPS,\s*Latency,\s*us.*?50th:\s*([\d.]+).*?99th:\s*([\d.]+)",
            completed.stdout,
            re.IGNORECASE | re.DOTALL,
        )
        if not match:
            record["error"] = f"could not parse p50/p99 request-response latency for {label}"
            return record
        record["requests_per_second"] = float(match.group(1).replace(",", ""))
        record["p50_request_response_us"] = float(match.group(2))
        record["p99_request_response_us"] = float(match.group(3))
        record["half_p99_rtt_estimate_oneway_us"] = float(match.group(3)) / 2.0
    elif parser == "throughput":
        matches = re.findall(
            r"(Upload|Download):\s*([\d,]+)\s*bytes\s*@\s*([\d.]+)\s*kbps\s*\(([\d.]+)\s*ms\)",
            completed.stdout,
            re.IGNORECASE,
        )
        if matches:
            record["directions"] = [
                {
                    "direction": direction.lower(),
                    "bytes": int(byte_count.replace(",", "")),
                    "kilobits_per_second": float(kbps),
                    "duration_ms": float(duration_ms),
                }
                for direction, byte_count, kbps, duration_ms in matches
            ]
        else:
            picoquic_download = re.search(r"Result:\s*Download\s+([\d.]+)\s+kbps", completed.stdout, re.IGNORECASE)
            if not picoquic_download:
                record["error"] = f"could not parse upload/download throughput for {label}"
                return record
            record["directions"] = [
                {"direction": "download", "kilobits_per_second": float(picoquic_download.group(1))}
            ]
    return record


def run_udp(
    executable: pathlib.Path,
    mode: str,
    scenario: dict[str, Any],
    output_dir: pathlib.Path,
    repetition: int,
) -> dict[str, Any]:
    server_log = output_dir / f"udp-server-{mode}-{repetition}.log"
    server, server_file = start_server([str(executable), "server", "--port", str(UDP_PORT)], server_log)
    child_cpu_before = child_cpu_ns()
    udp_before = udp_out_datagrams()
    try:
        rate = 50 if mode == "latency" else 1
        size = 48 if mode == "latency" else 1200
        duration_ms = 10_000 if mode == "latency" else 3000
        drain_ms = max(1000, scenario["rtt_target_ms"] * 3 + 250)
        command = [
            str(executable),
            "client",
            "--port",
            str(UDP_PORT),
            "--mode",
            mode,
            "--duration-ms",
            str(duration_ms),
            "--rate-hz",
            str(rate),
            "--size",
            str(size),
            "--drain-ms",
            str(drain_ms),
        ]
        completed = subprocess.run(command, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False, timeout=30)
        client_log = output_dir / f"udp-client-{mode}-{repetition}.log"
        client_log.write_text("$ " + " ".join(command) + "\n" + completed.stdout, encoding="utf-8")
        record: dict[str, Any] = {
            "implementation": "plain-udp",
            "workload": mode,
            "exit_code": completed.returncode,
            "raw_log": str(client_log),
        }
        try:
            result = json.loads(completed.stdout.strip().splitlines()[-1])
            record["udp_metrics"] = result
        except (IndexError, json.JSONDecodeError):
            record["error"] = "could not parse UDP benchmark JSON"
        if completed.returncode != 0:
            record["error"] = f"UDP benchmark exited with status {completed.returncode}"
    finally:
        stop_server(server, server_file)
    attach_process_metrics(record, child_cpu_before, udp_before)
    return record


def scenarios() -> list[dict[str, Any]]:
    profiles = (
        {"name": "clean", "jitter_ms": 0, "loss_percent": 0, "rate_kbit": None},
        {"name": "jitter_loss", "jitter_ms": 1, "loss_percent": 0.1, "rate_kbit": None},
        {"name": "constrained", "jitter_ms": 5, "loss_percent": 1, "rate_kbit": 64},
    )
    return [
        {"rtt_target_ms": rtt_ms, **profile}
        for rtt_ms in RTTS_MS
        for profile in profiles
    ]


def median(values: list[float]) -> float | None:
    if not values:
        return None
    ordered = sorted(values)
    middle = len(ordered) // 2
    if len(ordered) % 2:
        return ordered[middle]
    return (ordered[middle - 1] + ordered[middle]) / 2


def summarize(results_path: pathlib.Path, output_dir: pathlib.Path) -> None:
    records = [json.loads(line) for line in results_path.read_text(encoding="utf-8").splitlines() if line]
    grouped: dict[tuple[str, str, str, int], list[dict[str, Any]]] = {}
    for record in records:
        if record.get("error"):
            continue
        scenario = record.get("scenario", {})
        key = (
            record.get("implementation", "plain-udp"),
            record.get("workload", "unknown"),
            scenario.get("name", "unknown"),
            int(scenario.get("rtt_target_ms", 0)),
        )
        grouped.setdefault(key, []).append(record)

    columns = [
        "implementation",
        "workload",
        "profile",
        "target_rtt_ms",
        "repeats",
        "p50_us",
        "p99_us",
        "udp_uplink_oneway_p50_us",
        "udp_uplink_oneway_p99_us",
        "udp_downlink_oneway_p50_us",
        "udp_downlink_oneway_p99_us",
        "quic_requests_per_second",
        "quic_download_kbps",
        "udp_send_window_kbps",
        "udp_drained_receive_per_send_window_kbps",
        "udp_wall_receive_kbps",
        "process_cpu_ns_per_udp_datagram",
    ]
    summary_rows: list[dict[str, Any]] = []
    for (implementation, workload, profile, target_rtt), items in sorted(grouped.items()):
        p50_values: list[float] = []
        p99_values: list[float] = []
        uplink_p50_values: list[float] = []
        uplink_p99_values: list[float] = []
        downlink_p50_values: list[float] = []
        downlink_p99_values: list[float] = []
        quic_rps_values: list[float] = []
        quic_download_values: list[float] = []
        udp_send_values: list[float] = []
        udp_drained_values: list[float] = []
        udp_wall_values: list[float] = []
        cpu_values = [
            float(item["process_cpu_ns_per_udp_datagram"])
            for item in items
            if item.get("process_cpu_ns_per_udp_datagram") is not None
        ]
        for item in items:
            if implementation == "plain-udp":
                metrics = item.get("udp_metrics", {})
                if workload == "latency":
                    p50_values.extend(
                        float(metrics[name])
                        for name in ("rtt_us_p50",)
                        if metrics.get(name) is not None
                    )
                    p99_values.extend(
                        float(metrics[name])
                        for name in ("rtt_us_p99",)
                        if metrics.get(name) is not None
                    )
                    for name, values in (
                        ("uplink_oneway_us_p50", uplink_p50_values),
                        ("uplink_oneway_us_p99", uplink_p99_values),
                        ("downlink_oneway_us_p50", downlink_p50_values),
                        ("downlink_oneway_us_p99", downlink_p99_values),
                    ):
                        if metrics.get(name) is not None:
                            values.append(float(metrics[name]))
                elif workload == "throughput":
                    for metric_name, values in (
                        ("send_window_mbps", udp_send_values),
                        ("drained_receive_mbps", udp_drained_values),
                        ("wall_receive_mbps", udp_wall_values),
                    ):
                        if metrics.get(metric_name) is not None:
                            values.append(float(metrics[metric_name]) * 1000.0)
            elif workload == "latency":
                if item.get("p50_request_response_us") is not None:
                    p50_values.append(float(item["p50_request_response_us"]))
                if item.get("p99_request_response_us") is not None:
                    p99_values.append(float(item["p99_request_response_us"]))
                if item.get("requests_per_second") is not None:
                    quic_rps_values.append(float(item["requests_per_second"]))
            else:
                quic_download_values.extend(
                    float(direction["kilobits_per_second"])
                    for direction in item.get("directions", [])
                    if direction.get("direction") == "download"
                )

        row = {
            "implementation": implementation,
            "workload": workload,
            "profile": profile,
            "target_rtt_ms": target_rtt,
            "repeats": len(items),
            "p50_us": median(p50_values),
            "p99_us": median(p99_values),
            "udp_uplink_oneway_p50_us": median(uplink_p50_values),
            "udp_uplink_oneway_p99_us": median(uplink_p99_values),
            "udp_downlink_oneway_p50_us": median(downlink_p50_values),
            "udp_downlink_oneway_p99_us": median(downlink_p99_values),
            "quic_requests_per_second": median(quic_rps_values),
            "quic_download_kbps": median(quic_download_values),
            "udp_send_window_kbps": median(udp_send_values),
            "udp_drained_receive_per_send_window_kbps": median(udp_drained_values),
            "udp_wall_receive_kbps": median(udp_wall_values),
            "process_cpu_ns_per_udp_datagram": median(cpu_values),
        }
        summary_rows.append(row)

    summary_path = output_dir / "summary.csv"
    with summary_path.open("w", newline="", encoding="utf-8") as stream:
        writer = csv.DictWriter(stream, fieldnames=columns)
        writer.writeheader()
        writer.writerows(summary_rows)

    print("median results (p50/p99 columns are RTT; UDP one-way columns are direct clock measurements):", flush=True)
    for row in summary_rows:
        print(
            f"{row['implementation']},{row['workload']},{row['profile']},"
            f"rtt={row['target_rtt_ms']}ms,n={row['repeats']},"
            f"p50_us={row['p50_us']},p99_us={row['p99_us']},"
            f"udp_up_p99_us={row['udp_uplink_oneway_p99_us']},"
            f"udp_down_p99_us={row['udp_downlink_oneway_p99_us']},"
            f"quic_rps={row['quic_requests_per_second']},"
            f"quic_download_kbps={row['quic_download_kbps']},"
            f"udp_send_window_kbps={row['udp_send_window_kbps']},"
            f"udp_drained_receive_kbps={row['udp_drained_receive_per_send_window_kbps']},"
            f"udp_wall_receive_kbps={row['udp_wall_receive_kbps']},"
            f"process_cpu_ns_per_udp_datagram={row['process_cpu_ns_per_udp_datagram']}",
            flush=True,
        )


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--msquic", type=pathlib.Path, required=True)
    parser.add_argument("--picoquic", type=pathlib.Path, required=True)
    parser.add_argument("--lsquic", type=pathlib.Path, required=True)
    parser.add_argument("--udp", type=pathlib.Path, required=True)
    parser.add_argument("--certificate", type=pathlib.Path, required=True)
    parser.add_argument("--private-key", type=pathlib.Path, required=True)
    parser.add_argument("--output", type=pathlib.Path, required=True)
    args = parser.parse_args()
    atexit.register(clear_netem, False)
    args.output.mkdir(parents=True, exist_ok=True)
    failures: list[str] = []
    results_path = args.output / "results.jsonl"
    server_templates = server_commands(args, args.output)
    client = [str(args.msquic), "-target:localhost", "-ip:4", "-threads:1", "-cc:cubic"]

    with results_path.open("w", encoding="utf-8") as results_file:
        for scenario_index, scenario in enumerate(scenarios()):
            scenario_dir = args.output / f"scenario-{scenario_index:02d}"
            scenario_dir.mkdir(exist_ok=True)
            print(
                f"scenario={scenario['name']} RTT={scenario['rtt_target_ms']}ms "
                f"jitter={scenario['jitter_ms']}ms loss={scenario['loss_percent']}% rate={scenario['rate_kbit']}kbit",
                flush=True,
            )
            for repetition in range(1, 4):
                for mode in ("latency", "throughput"):
                    label = f"udp-{mode}-{scenario['name']}-{scenario['rtt_target_ms']}ms-r{repetition}"
                    netem_log = scenario_dir / f"{label}-netem.txt"
                    stats_log = scenario_dir / f"{label}-tc.txt"
                    try:
                        configure_netem(scenario, netem_log)
                        udp_record = run_udp(args.udp, mode, scenario, scenario_dir, repetition)
                        capture_tc_stats(stats_log)
                        udp_record.update(
                            {
                                "scenario": scenario,
                                "repetition": repetition,
                                "netem_config_log": str(netem_log),
                                "tc_stats_log": str(stats_log),
                            }
                        )
                        results_file.write(json.dumps(udp_record, sort_keys=True) + "\n")
                        results_file.flush()
                        if udp_record.get("error"):
                            failures.append(udp_record["error"])
                    except Exception as error:  # Keep other runner measurements available.
                        message = f"{label} failed: {error}"
                        failures.append(message)
                        results_file.write(json.dumps({"scenario": scenario, "workload": mode, "error": message}) + "\n")
                        results_file.flush()

                for implementation, (command, server_port) in server_templates.items():
                    for workload, quic_args, parse_kind in (
                        (
                            "latency",
                            ["-rstream:1", f"-run:{LATENCY_SECONDS}s", "-up:512", "-down:4kb", "-plat:1"],
                            "latency",
                        ),
                        (
                            "throughput",
                            ["-exec:maxtput", f"-down:{THROUGHPUT_SECONDS}s", "-ptput:1"],
                            "throughput",
                        ),
                    ):
                        label = f"{implementation}-{workload}-{scenario['name']}-{scenario['rtt_target_ms']}ms-r{repetition}"
                        log_path = scenario_dir / f"{label}.log"
                        netem_log = scenario_dir / f"{label}-netem.txt"
                        stats_log = scenario_dir / f"{label}-tc.txt"
                        server_log = scenario_dir / f"{label}-server.log"
                        server_command = list(command)
                        if implementation == "picoquic":
                            file_log = server_command.index("-F") + 1
                            server_command[file_log] = str(scenario_dir / f"{label}-server.csv")
                        client_command = client + [f"-port:{server_port}"] + quic_args
                        try:
                            configure_netem(scenario, netem_log)
                            server, server_file = start_server(server_command, server_log)
                            child_cpu_before = child_cpu_ns()
                            udp_before = udp_out_datagrams()
                        except Exception as error:
                            message = f"{label} server setup failed: {error}"
                            failures.append(message)
                            results_file.write(json.dumps({"scenario": scenario, "implementation": implementation, "workload": workload, "error": message}) + "\n")
                            results_file.flush()
                            continue
                        try:
                            record = run_client(client_command, label, log_path, parse_kind)
                        except Exception as error:
                            message = f"{label} failed: {error}"
                            failures.append(message)
                            results_file.write(json.dumps({"scenario": scenario, "implementation": implementation, "workload": workload, "error": message}) + "\n")
                            results_file.flush()
                            stop_server(server, server_file)
                            continue
                        stop_server(server, server_file)
                        attach_process_metrics(record, child_cpu_before, udp_before)
                        capture_tc_stats(stats_log)
                        record.update(
                            {
                                "implementation": implementation,
                                "workload": workload,
                                "scenario": scenario,
                                "repetition": repetition,
                                "netem_config_log": str(netem_log),
                                "tc_stats_log": str(stats_log),
                            }
                        )
                        results_file.write(json.dumps(record, sort_keys=True) + "\n")
                        results_file.flush()
                        if record.get("error"):
                            failures.append(record["error"])

    summarize(results_path, args.output)
    clear_netem()
    if failures:
        print("\nBenchmark failures:", file=sys.stderr)
        for failure in failures:
            print(f"- {failure}", file=sys.stderr)
        return 1
    print(f"wrote {results_path}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
