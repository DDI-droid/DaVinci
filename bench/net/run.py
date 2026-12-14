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

from pcap_metrics import measure_pcaps

RTTS_MS = (0, 10, 50, 150)
LATENCY_SECONDS = 3
THROUGHPUT_SECONDS = 3
QUIC_PORT = 4433
APPBENCH_PORT = 4444
UDP_PORT = 54321
UNSHAPED_QUEUE_PACKETS = 250000
IMPLEMENTATIONS = ("msquic", "picoquic", "ngtcp2", "quiche")
ADAPTER_POLICIES = {"msquic": ("stock",), "picoquic": ("stock",), "ngtcp2": ("fair", "events-first"), "quiche": ("fair", "events-first")}
INTERLEAVE_PROFILES = (
    {"name": "il_clean_150", "rtt_target_ms": 150, "jitter_ms": 0, "loss_percent": 0, "rate_kbit": None, "max_bulk_seconds": 120},
    {"name": "il_loss_150", "rtt_target_ms": 150, "jitter_ms": 5, "loss_percent": 1, "rate_kbit": None, "max_bulk_seconds": 30},
    {"name": "il_shaped_150", "rtt_target_ms": 150, "jitter_ms": 1, "loss_percent": 0.1, "rate_kbit": 50_000, "max_bulk_seconds": 120},
)


def child_cpu_ns() -> int:
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    return int((usage.ru_utime + usage.ru_stime) * 1_000_000_000)


def qdisc_packet_counts() -> tuple[int, int]:
    completed = subprocess.run(
        ["sudo", "tc", "-s", "qdisc", "show", "dev", "lo"],
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=False,
    )
    if completed.returncode != 0:
        raise RuntimeError(f"could not read loopback qdisc counters: {completed.stderr.strip()}")
    sent = re.search(r"Sent\s+\d+\s+bytes\s+(\d+)\s+pkt", completed.stdout)
    dropped = re.search(r"\bdropped\s+(\d+)", completed.stdout)
    if not sent:
        raise RuntimeError("tc did not report a root qdisc sent-packet counter")
    return int(sent.group(1)), int(dropped.group(1)) if dropped else 0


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
    delay = "1us" if delay_ms == 0 and jitter_ms else ("0us" if delay_ms == 0 else f"{delay_ms:g}ms")
    limit = scenario.get("limit") or (1000 if rate_kbit is not None else UNSHAPED_QUEUE_PACKETS)
    command = ["sudo", "tc", "qdisc", "replace", "dev", "lo", "root", "netem", "limit", str(limit), "delay", delay]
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


def server_commands(
    args: argparse.Namespace, output_dir: pathlib.Path, policy: str = "stock"
) -> dict[str, tuple[list[str], int]]:
    policy_args = ["--policy", policy] if policy in ("fair", "events-first") else []
    commands = {
        "msquic": ([str(args.msquic), f"-port:{QUIC_PORT}", "-exec:lowlat", "-cc:cubic"], QUIC_PORT),
        "picoquic": (
            [
                str(args.picoquic),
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
        "ngtcp2": (
            [
                str(args.ngtcp2),
                "--bind",
                "127.0.0.1",
                "--port",
                str(QUIC_PORT),
                "--certificate",
                str(args.certificate),
                "--private-key",
                str(args.private_key),
                *policy_args,
            ],
            QUIC_PORT,
        ),
        "quiche": (
            [
                str(args.quiche),
                "--listen",
                f"127.0.0.1:{QUIC_PORT}",
                "--certificate",
                str(args.certificate),
                "--private-key",
                str(args.private_key),
                *policy_args,
            ],
            QUIC_PORT,
        ),
    }
    return {name: command for name, command in commands.items() if command[0][0] != "None"}


def capture_tc_stats(path: pathlib.Path) -> None:
    completed = subprocess.run(
        ["sudo", "tc", "-s", "qdisc", "show", "dev", "lo"],
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        check=False,
    )
    path.write_text(completed.stdout, encoding="utf-8")


def start_packet_captures(
    output_dir: pathlib.Path, label: str, port: int
) -> list[tuple[subprocess.Popen[str], Any, pathlib.Path]]:
    captures: list[tuple[subprocess.Popen[str], Any, pathlib.Path]] = []
    directions = (
        ("uplink-out", "out", f"udp dst port {port}"),
        ("uplink-in", "in", f"udp dst port {port}"),
        ("downlink-out", "out", f"udp src port {port}"),
        ("downlink-in", "in", f"udp src port {port}"),
    )
    try:
        for name, direction, filter_expression in directions:
            pcap_path = output_dir / f"{label}-{name}.pcap"
            log_file = pcap_path.with_suffix(".tcpdump.log").open("w", encoding="utf-8")
            command = [
                "sudo", "tcpdump", "-Q", direction, "-i", "lo", "-s", "1600", "-U",
                "-c", "4000", "-w", str(pcap_path), filter_expression,
            ]
            process = subprocess.Popen(
                command,
                stdout=subprocess.DEVNULL,
                stderr=log_file,
                text=True,
                start_new_session=True,
            )
            time.sleep(0.15)
            if process.poll() is not None:
                log_file.close()
                raise RuntimeError(f"tcpdump {name} capture exited with status {process.returncode}")
            captures.append((process, log_file, pcap_path))
    except Exception:
        stop_packet_captures(captures)
        raise
    return captures


def stop_packet_captures(
    captures: list[tuple[subprocess.Popen[str], Any, pathlib.Path]]
) -> None:
    errors: list[str] = []
    for process, log_file, pcap_path in captures:
        try:
            if process.poll() is None:
                process.send_signal(signal.SIGINT)
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=5)
            if process.returncode not in (0, -signal.SIGINT):
                errors.append(f"tcpdump failed for {pcap_path} with status {process.returncode}")
        finally:
            log_file.close()
    if errors:
        raise RuntimeError("; ".join(errors))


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


def attach_process_metrics(
    record: dict[str, Any], child_cpu_before: int, counters_before: tuple[int, int], include_cpu: bool = True
) -> None:
    process_cpu = child_cpu_ns() - child_cpu_before if include_cpu else None
    sent_after, dropped_after = qdisc_packet_counts()
    sent = max(0, sent_after - counters_before[0])
    dropped = max(0, dropped_after - counters_before[1])
    processed = sent + dropped
    record["total_process_cpu_ns"] = process_cpu
    record["qdisc_out_packets"] = sent
    record["qdisc_dropped_packets"] = dropped
    record["qdisc_processed_packets"] = processed
    record["process_cpu_ns_per_qdisc_packet"] = process_cpu / processed if include_cpu and processed else None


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
                if completed.returncode == 0 and "App Main returning status 0" in completed.stdout:
                    record["directions"] = [{"direction": "download", "kilobits_per_second": 0.0}]
                    return record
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
    packets_before = qdisc_packet_counts()
    child_cpu_before = child_cpu_ns()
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
        if completed.returncode != 0 and "udp_metrics" not in record:
            record["error"] = f"UDP benchmark exited with status {completed.returncode}"
    finally:
        stop_server(server, server_file)
    attach_process_metrics(record, child_cpu_before, packets_before)
    return record


def run_appbench_trial(
    executable: pathlib.Path,
    mode: str,
    scenario: dict[str, Any],
    extra_args: list[str],
    output_dir: pathlib.Path,
    repetition: int,
    certificate: pathlib.Path,
    private_key: pathlib.Path,
    timeout_seconds: int = 180,
) -> dict[str, Any]:
    label = f"appbench-{mode}-{scenario['name']}-r{repetition}"
    server_log = output_dir / f"{label}-server.log"
    client_log = output_dir / f"{label}.log"
    netem_log = output_dir / f"{label}-netem.txt"
    tc_log = output_dir / f"{label}-tc.txt"
    record: dict[str, Any] = {
        "implementation": "msquic-appbench",
        "workload": mode,
        "scenario": scenario,
        "repetition": repetition,
        "client_log": str(client_log),
        "server_log": str(server_log),
    }
    server = None
    server_file = None
    child_cpu_before: int | None = None
    packets_before: int | None = None
    try:
        configure_netem(scenario, netem_log)
        server, server_file = start_server(
            [
                str(executable), "server", "--port", str(APPBENCH_PORT),
                "--certificate", str(certificate), "--private-key", str(private_key),
            ],
            server_log,
        )
        packets_before = qdisc_packet_counts()
        child_cpu_before = child_cpu_ns()
        command = [
            str(executable), mode, "--host", "127.0.0.1", "--port", str(APPBENCH_PORT),
            *extra_args,
        ]
        started = time.monotonic()
        completed = subprocess.run(
            command, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            check=False, timeout=timeout_seconds,
        )
        record["exit_code"] = completed.returncode
        record["elapsed_seconds"] = time.monotonic() - started
        client_log.write_text("$ " + " ".join(command) + "\n" + completed.stdout, encoding="utf-8")
        metrics = None
        for line in reversed(completed.stdout.splitlines()):
            try:
                candidate = json.loads(line)
            except json.JSONDecodeError:
                continue
            if isinstance(candidate, dict) and "ok" in candidate:
                metrics = candidate
                break
        if metrics is None:
            record["error"] = "appbench emitted no result JSON"
        else:
            record["metrics"] = metrics
            if completed.returncode != 0 or not metrics.get("ok"):
                record["error"] = metrics.get("error", f"appbench exited with status {completed.returncode}")
    except subprocess.TimeoutExpired as error:
        output = error.stdout or ""
        if isinstance(output, bytes):
            output = output.decode("utf-8", errors="replace")
        client_log.write_text("timeout after " + str(timeout_seconds) + " seconds\n" + output, encoding="utf-8")
        record["error"] = f"appbench exceeded {timeout_seconds}-second timeout"
    except Exception as error:
        record["error"] = f"appbench setup/execution failed: {error}"
    finally:
        if server is not None and server_file is not None:
            stop_server(server, server_file)
        if child_cpu_before is not None and packets_before is not None:
            attach_process_metrics(record, child_cpu_before, packets_before)
        capture_tc_stats(tc_log)
        record["netem_log"] = str(netem_log)
        record["tc_log"] = str(tc_log)
    return record


def run_appbench_matrix(
    executable: pathlib.Path,
    certificate: pathlib.Path,
    private_key: pathlib.Path,
    output_dir: pathlib.Path,
    smoke: bool = False,
) -> list[str]:
    output_dir.mkdir(parents=True, exist_ok=True)
    bulk_profile = {
        "name": "bulk_interleave_150ms",
        "rtt_target_ms": 150,
        "jitter_ms": 1,
        "loss_percent": 0.1,
        "rate_kbit": 50_000,
    }
    input_profile = {
        "name": "input_merge_150ms",
        "rtt_target_ms": 150,
        "jitter_ms": 5,
        "loss_percent": 1,
        "rate_kbit": 128,
    }
    results_path = output_dir / "appbench-results.jsonl"
    records: list[dict[str, Any]] = []
    failures: list[str] = []
    with results_path.open("w", encoding="utf-8") as results_file:
        for repetition in range(1, 2 if smoke else 4):
            baseline = run_appbench_trial(
                executable, "event-baseline", bulk_profile, ["--duration-seconds", "10"],
                output_dir, repetition, certificate, private_key,
            )
            records.append(baseline)
            results_file.write(json.dumps(baseline, sort_keys=True) + "\n")
            results_file.flush()
            if baseline.get("error"):
                failures.append(baseline["error"])
            else:
                baseline_metrics = baseline["metrics"]
                bulk = run_appbench_trial(
                    executable, "bulk-events", bulk_profile,
                    ["--baseline-p50-ns", str(baseline_metrics["one_way_p50_ns"]),
                     "--baseline-p99-ns", str(baseline_metrics["one_way_p99_ns"])],
                    output_dir, repetition, certificate, private_key, timeout_seconds=600,
                )
                records.append(bulk)
                results_file.write(json.dumps(bulk, sort_keys=True) + "\n")
                results_file.flush()
                if bulk.get("error"):
                    failures.append(bulk["error"])

            for mode in ("input-distinct", "input-merge"):
                input_record = run_appbench_trial(
                    executable, mode, input_profile, ["--trace-seconds", "10"],
                    output_dir, repetition, certificate, private_key, timeout_seconds=300,
                )
                records.append(input_record)
                results_file.write(json.dumps(input_record, sort_keys=True) + "\n")
                results_file.flush()
                if input_record.get("error"):
                    failures.append(input_record["error"])

    summary_fields = (
        "one_way_p50_ns", "one_way_p99_ns", "event_p50_delta_vs_baseline_ns",
        "event_p99_delta_vs_baseline_ns",
        "bulk_payload_bytes", "bulk_duration_ns", "bulk_goodput_mib_s", "events_acked",
        "encoded_bytes", "application_stream_bytes", "generated_records", "serialized_records",
        "superseded_records", "newest_sample_batch_age_p50_ns", "newest_sample_batch_age_p99_ns",
        "newest_represented_sample_age_ns",
    )
    summary_rows = []
    for mode in ("event-baseline", "bulk-events", "input-distinct", "input-merge"):
        group = [r.get("metrics", {}) for r in records if r["workload"] == mode and not r.get("error")]
        if not group:
            continue
        row: dict[str, Any] = {"workload": mode, "repeats": len(group)}
        for field in summary_fields:
            values = [float(m[field]) for m in group if m.get(field) is not None]
            row[field] = median(values)
        summary_rows.append(row)
    summary_path = output_dir / "appbench-summary.csv"
    with summary_path.open("w", newline="", encoding="utf-8") as stream:
        writer = csv.DictWriter(stream, fieldnames=("workload", "repeats", *summary_fields))
        writer.writeheader()
        writer.writerows(summary_rows)
    return failures


def run_interleave_trial(
    args: argparse.Namespace,
    implementation: str,
    policy: str,
    profile: dict[str, Any],
    repetition: int,
    il_dir: pathlib.Path,
    smoke: bool,
) -> dict[str, Any]:
    label = f"{implementation}-{policy}-{profile['name']}-r{repetition}"
    record: dict[str, Any] = {
        "implementation": implementation,
        "workload": "interleave",
        "policy": policy,
        "scenario": profile,
        "repetition": repetition,
    }
    server = None
    server_file = None
    child_cpu_before: int | None = None
    packets_before: tuple[int, int] | None = None
    try:
        configure_netem(profile, il_dir / f"{label}-netem.txt")
        command, port = server_commands(args, il_dir, policy)[implementation]
        command = list(command)
        if "-F" in command:
            command[command.index("-F") + 1] = str(il_dir / f"{label}-server.csv")
        server, server_file = start_server(command, il_dir / f"{label}-server.log")
        packets_before = qdisc_packet_counts()
        child_cpu_before = child_cpu_ns()
        bulk_bytes = 16 << 20 if smoke else 256 << 20
        max_bulk = min(profile["max_bulk_seconds"], 20) if smoke else profile["max_bulk_seconds"]
        client_command = [
            str(args.perf_interleave), "--host", "localhost", "--port", str(port),
            "--bulk-bytes", str(bulk_bytes), "--max-bulk-seconds", str(max_bulk),
            "--baseline-seconds", "4",
        ]
        completed = subprocess.run(
            client_command, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            check=False, timeout=max_bulk + 90,
        )
        (il_dir / f"{label}.log").write_text("$ " + " ".join(client_command) + "\n" + completed.stdout, encoding="utf-8")
        metrics = None
        for line in reversed(completed.stdout.splitlines()):
            try:
                candidate = json.loads(line)
            except json.JSONDecodeError:
                continue
            if isinstance(candidate, dict) and "ok" in candidate:
                metrics = candidate
                break
        if metrics is None:
            record["error"] = f"{label}: perf_interleave emitted no result JSON (exit {completed.returncode})"
        else:
            record["metrics"] = metrics
            if completed.returncode != 0 or not metrics.get("ok"):
                record["error"] = f"{label}: {metrics.get('error', 'interleave run not ok')}"
    except subprocess.TimeoutExpired:
        record["error"] = f"{label}: perf_interleave timed out"
    except Exception as error:
        record["error"] = f"{label}: interleave setup/execution failed: {error}"
    finally:
        if server is not None and server_file is not None:
            stop_server(server, server_file)
        if child_cpu_before is not None and packets_before is not None:
            attach_process_metrics(record, child_cpu_before, packets_before)
        capture_tc_stats(il_dir / f"{label}-tc.txt")
    return record


def run_interleave_matrix(
    args: argparse.Namespace, implementation: str, output_dir: pathlib.Path, smoke: bool
) -> list[str]:
    il_dir = output_dir / "interleave"
    il_dir.mkdir(parents=True, exist_ok=True)
    failures: list[str] = []
    records: list[dict[str, Any]] = []
    with (il_dir / "interleave-results.jsonl").open("w", encoding="utf-8") as results_file:
        for policy in ADAPTER_POLICIES[implementation]:
            for profile in INTERLEAVE_PROFILES:
                for repetition in range(1, 2 if smoke else 4):
                    record = run_interleave_trial(args, implementation, policy, profile, repetition, il_dir, smoke)
                    records.append(record)
                    results_file.write(json.dumps(record, sort_keys=True) + "\n")
                    results_file.flush()
                    if record.get("error"):
                        failures.append(record["error"])

    fields = (
        "baseline_p50_us", "baseline_p99_us", "loaded_p50_us", "loaded_p99_us",
        "added_p50_us", "added_p99_us", "bulk_goodput_mbit_s", "bulk_received_bytes",
    )
    rows = []
    grouped: dict[tuple[str, str], list[dict[str, Any]]] = {}
    for record in records:
        if record.get("error") or "metrics" not in record:
            continue
        grouped.setdefault((record["policy"], record["scenario"]["name"]), []).append(record)
    for (policy, profile_name), items in sorted(grouped.items()):
        row: dict[str, Any] = {
            "implementation": implementation, "policy": policy, "profile": profile_name, "repeats": len(items),
        }
        for name in fields:
            if name.startswith(("baseline_", "loaded_")):
                phase, metric = name.split("_", 1)[0], name.split("_", 1)[1]
                values = [float(i["metrics"][phase][metric]) for i in items if phase in i["metrics"]]
            else:
                values = [float(i["metrics"][name]) for i in items if name in i["metrics"]]
            row[name] = median(values)
        row["bulk_completed_runs"] = sum(1 for i in items if i["metrics"].get("bulk_completed"))
        row["events_failed"] = sum(
            int(i["metrics"][p].get("failed", 0)) for i in items for p in ("baseline", "loaded") if p in i["metrics"]
        )
        row["cpu_ns_per_qdisc_packet"] = median(
            [float(i["process_cpu_ns_per_qdisc_packet"]) for i in items if i.get("process_cpu_ns_per_qdisc_packet") is not None]
        )
        rows.append(row)
    columns = ("implementation", "policy", "profile", "repeats", *fields, "bulk_completed_runs", "events_failed", "cpu_ns_per_qdisc_packet")
    with (il_dir / "interleave-summary.csv").open("w", newline="", encoding="utf-8") as stream:
        writer = csv.DictWriter(stream, fieldnames=columns)
        writer.writeheader()
        writer.writerows(rows)
    for row in rows:
        print("interleave " + ",".join(f"{key}={row[key]}" for key in columns), flush=True)
    return failures


def scenarios(smoke: bool = False) -> list[dict[str, Any]]:
    profiles = (
        {"name": "clean", "jitter_ms": 0, "loss_percent": 0, "rate_kbit": None},
        {"name": "jitter_loss", "jitter_ms": 1, "loss_percent": 0.1, "rate_kbit": None},
        {"name": "far_loss", "jitter_ms": 5, "loss_percent": 1, "rate_kbit": None},
    )
    everything = [
        {"rtt_target_ms": rtt_ms, **profile}
        for rtt_ms in RTTS_MS
        for profile in profiles
    ]
    if smoke:
        return [s for s in everything if (s["rtt_target_ms"], s["name"]) in ((0, "clean"), (50, "far_loss"))]
    return everything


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
        "quic_uplink_oneway_p50_us",
        "quic_uplink_oneway_p99_us",
        "quic_downlink_oneway_p50_us",
        "quic_downlink_oneway_p99_us",
        "quic_uplink_packets_matched",
        "quic_uplink_packets_unmatched",
        "quic_downlink_packets_matched",
        "quic_downlink_packets_unmatched",
        "quic_requests_per_second",
        "quic_download_kbps",
        "udp_send_window_kbps",
        "udp_drained_receive_per_send_window_kbps",
        "udp_wall_receive_kbps",
        "qdisc_out_packets",
        "qdisc_dropped_packets",
        "qdisc_processed_packets",
        "process_cpu_ns_per_qdisc_packet",
    ]
    summary_rows: list[dict[str, Any]] = []
    for (implementation, workload, profile, target_rtt), items in sorted(grouped.items()):
        p50_values: list[float] = []
        p99_values: list[float] = []
        uplink_p50_values: list[float] = []
        uplink_p99_values: list[float] = []
        downlink_p50_values: list[float] = []
        downlink_p99_values: list[float] = []
        quic_uplink_p50_values: list[float] = []
        quic_uplink_p99_values: list[float] = []
        quic_downlink_p50_values: list[float] = []
        quic_downlink_p99_values: list[float] = []
        quic_uplink_matched_values: list[float] = []
        quic_uplink_unmatched_values: list[float] = []
        quic_downlink_matched_values: list[float] = []
        quic_downlink_unmatched_values: list[float] = []
        quic_rps_values: list[float] = []
        quic_download_values: list[float] = []
        udp_send_values: list[float] = []
        udp_drained_values: list[float] = []
        udp_wall_values: list[float] = []
        packet_values = [
            float(item["qdisc_out_packets"])
            for item in items
            if item.get("qdisc_out_packets") is not None
        ]
        dropped_values = [
            float(item["qdisc_dropped_packets"])
            for item in items
            if item.get("qdisc_dropped_packets") is not None
        ]
        processed_values = [
            float(item["qdisc_processed_packets"])
            for item in items
            if item.get("qdisc_processed_packets") is not None
        ]
        cpu_values = [
            float(item["process_cpu_ns_per_qdisc_packet"])
            for item in items
            if item.get("process_cpu_ns_per_qdisc_packet") is not None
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
                uplink_metrics = item.get("quic_uplink_packet_metrics", {})
                downlink_metrics = item.get("quic_downlink_packet_metrics", {})
                if uplink_metrics.get("transit_p50_us") is not None:
                    quic_uplink_p50_values.append(float(uplink_metrics["transit_p50_us"]))
                if uplink_metrics.get("transit_p99_us") is not None:
                    quic_uplink_p99_values.append(float(uplink_metrics["transit_p99_us"]))
                if downlink_metrics.get("transit_p50_us") is not None:
                    quic_downlink_p50_values.append(float(downlink_metrics["transit_p50_us"]))
                if downlink_metrics.get("transit_p99_us") is not None:
                    quic_downlink_p99_values.append(float(downlink_metrics["transit_p99_us"]))
                if uplink_metrics.get("matched_count") is not None:
                    quic_uplink_matched_values.append(float(uplink_metrics["matched_count"]))
                if uplink_metrics.get("unmatched_egress_count") is not None:
                    quic_uplink_unmatched_values.append(float(uplink_metrics["unmatched_egress_count"]))
                if downlink_metrics.get("matched_count") is not None:
                    quic_downlink_matched_values.append(float(downlink_metrics["matched_count"]))
                if downlink_metrics.get("unmatched_egress_count") is not None:
                    quic_downlink_unmatched_values.append(float(downlink_metrics["unmatched_egress_count"]))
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
            "quic_uplink_oneway_p50_us": median(quic_uplink_p50_values),
            "quic_uplink_oneway_p99_us": median(quic_uplink_p99_values),
            "quic_downlink_oneway_p50_us": median(quic_downlink_p50_values),
            "quic_downlink_oneway_p99_us": median(quic_downlink_p99_values),
            "quic_uplink_packets_matched": median(quic_uplink_matched_values),
            "quic_uplink_packets_unmatched": median(quic_uplink_unmatched_values),
            "quic_downlink_packets_matched": median(quic_downlink_matched_values),
            "quic_downlink_packets_unmatched": median(quic_downlink_unmatched_values),
            "quic_requests_per_second": median(quic_rps_values),
            "quic_download_kbps": median(quic_download_values),
            "udp_send_window_kbps": median(udp_send_values),
            "udp_drained_receive_per_send_window_kbps": median(udp_drained_values),
            "udp_wall_receive_kbps": median(udp_wall_values),
            "qdisc_out_packets": median(packet_values),
            "qdisc_dropped_packets": median(dropped_values),
            "qdisc_processed_packets": median(processed_values),
            "process_cpu_ns_per_qdisc_packet": median(cpu_values),
        }
        summary_rows.append(row)

    summary_path = output_dir / "summary.csv"
    with summary_path.open("w", newline="", encoding="utf-8") as stream:
        writer = csv.DictWriter(stream, fieldnames=columns)
        writer.writeheader()
        writer.writerows(summary_rows)

    print("median results (request/response p50/p99 are RTT; UDP and QUIC packet one-way percentiles are direct measurements):", flush=True)
    for row in summary_rows:
        print(
            f"{row['implementation']},{row['workload']},{row['profile']},"
            f"rtt={row['target_rtt_ms']}ms,n={row['repeats']},"
            f"p50_us={row['p50_us']},p99_us={row['p99_us']},"
            f"udp_up_p99_us={row['udp_uplink_oneway_p99_us']},"
            f"udp_down_p99_us={row['udp_downlink_oneway_p99_us']},"
            f"quic_up_p50_us={row['quic_uplink_oneway_p50_us']},"
            f"quic_up_p99_us={row['quic_uplink_oneway_p99_us']},"
            f"quic_down_p50_us={row['quic_downlink_oneway_p50_us']},"
            f"quic_down_p99_us={row['quic_downlink_oneway_p99_us']},"
            f"quic_rps={row['quic_requests_per_second']},"
            f"quic_download_kbps={row['quic_download_kbps']},"
            f"udp_send_window_kbps={row['udp_send_window_kbps']},"
            f"udp_drained_receive_kbps={row['udp_drained_receive_per_send_window_kbps']},"
            f"udp_wall_receive_kbps={row['udp_wall_receive_kbps']},"
            f"qdisc_out_packets={row['qdisc_out_packets']},"
            f"qdisc_dropped_packets={row['qdisc_dropped_packets']},"
            f"qdisc_processed_packets={row['qdisc_processed_packets']},"
            f"process_cpu_ns_per_qdisc_packet={row['process_cpu_ns_per_qdisc_packet']}",
            flush=True,
        )


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--only", choices=(*IMPLEMENTATIONS, "udp", "appbench"), required=True)
    parser.add_argument("--smoke", action="store_true")
    for name in (*IMPLEMENTATIONS, "appbench", "udp", "perf-interleave"):
        parser.add_argument(f"--{name}", type=pathlib.Path)
    parser.add_argument("--certificate", type=pathlib.Path)
    parser.add_argument("--private-key", type=pathlib.Path)
    parser.add_argument("--output", type=pathlib.Path, required=True)
    args = parser.parse_args()
    atexit.register(clear_netem, False)
    args.output.mkdir(parents=True, exist_ok=True)
    failures: list[str] = []
    results_path = args.output / "results.jsonl"
    server_templates = {args.only: server_commands(args, args.output)[args.only]} if args.only in IMPLEMENTATIONS else {}
    client = [str(args.msquic), "-target:localhost", "-ip:4", "-threads:1", "-cc:cubic"]
    repetitions = 1 if args.smoke else 3
    scenario_list = [] if args.only == "appbench" else scenarios(args.smoke)

    with results_path.open("w", encoding="utf-8") as results_file:
        for scenario_index, scenario in enumerate(scenario_list):
            scenario_dir = args.output / f"scenario-{scenario_index:02d}"
            scenario_dir.mkdir(exist_ok=True)
            print(
                f"scenario={scenario['name']} RTT={scenario['rtt_target_ms']}ms "
                f"jitter={scenario['jitter_ms']}ms loss={scenario['loss_percent']}% rate={scenario['rate_kbit']}kbit",
                flush=True,
            )
            for repetition in range(1, repetitions + 1):
                for mode in (("latency", "throughput") if args.only == "udp" else ()):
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
                            ["-rstream:64", f"-run:{LATENCY_SECONDS}s", "-up:512", "-down:4kb", "-plat:1"],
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
                        server = None
                        server_file = None
                        captures: list[tuple[subprocess.Popen[str], Any, pathlib.Path]] = []
                        try:
                            configure_netem(scenario, netem_log)
                            server, server_file = start_server(server_command, server_log)
                            if workload == "latency":
                                captures = start_packet_captures(scenario_dir, label, server_port)
                            packets_before = qdisc_packet_counts()
                            child_cpu_before = child_cpu_ns()
                        except Exception as error:
                            if server is not None and server_file is not None:
                                stop_server(server, server_file)
                            if captures:
                                stop_packet_captures(captures)
                            message = f"{label} server setup failed: {error}"
                            failures.append(message)
                            results_file.write(json.dumps({"scenario": scenario, "implementation": implementation, "workload": workload, "error": message}) + "\n")
                            results_file.flush()
                            continue
                        try:
                            record = run_client(client_command, label, log_path, parse_kind)
                        except Exception as error:
                            stop_server(server, server_file)
                            if captures:
                                stop_packet_captures(captures)
                            message = f"{label} failed: {error}"
                            failures.append(message)
                            results_file.write(json.dumps({"scenario": scenario, "implementation": implementation, "workload": workload, "error": message}) + "\n")
                            results_file.flush()
                            continue
                        stop_server(server, server_file)
                        attach_process_metrics(
                            record, child_cpu_before, packets_before, include_cpu=(workload == "throughput")
                        )
                        capture_tc_stats(stats_log)
                        if captures:
                            try:
                                stop_packet_captures(captures)
                                uplink_metrics = measure_pcaps(captures[0][2], captures[1][2])
                                downlink_metrics = measure_pcaps(captures[2][2], captures[3][2])
                                record["quic_uplink_packet_metrics"] = uplink_metrics
                                record["quic_downlink_packet_metrics"] = downlink_metrics
                                if uplink_metrics["matched_count"] == 0 or downlink_metrics["matched_count"] == 0:
                                    record["error"] = "pcap did not match QUIC UDP packets in both directions"
                                else:
                                    for _, _, pcap_path in captures:
                                        pcap_path.unlink(missing_ok=True)
                            except Exception as error:
                                record["error"] = f"could not measure QUIC one-way packet latency: {error}"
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
    if args.only == "appbench":
        failures.extend(run_appbench_matrix(args.appbench, args.certificate, args.private_key, args.output, args.smoke))
    if args.only in IMPLEMENTATIONS:
        failures.extend(run_interleave_matrix(args, args.only, args.output, args.smoke))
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
