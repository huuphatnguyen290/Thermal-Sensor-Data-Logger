#!/usr/bin/env python3
"""Accelerated outage harness: runs broker, ingest and one virtual device,
interrupts them on a schedule and reconciles what reached SQLite.

    python3 benchmarks/endurance/outage_harness.py \
        --scenario benchmarks/endurance/endurance_24h.json \
        --bin-dir build/release --output benchmarks/results/endurance_24h.json

Event kinds (times are device seconds since the device started):
  network  the device drops its MQTT connection (simulator fault schedule)
  broker   the harness kills mosquitto and restarts it after the duration
  backend  the harness kills thermolog-ingest and restarts it

The device runs in accelerated mode, so device time passes `speed` times
faster than wall-clock time. Broker and backend events are carried out in
wall-clock time (device seconds / speed after the device starts). Each event
records both the planned and the observed device time.

Recovery comes from the device's health log, sampled every
`healthIntervalSeconds` (wall clock). Clearance time is the wall time from the
end of an outage until the device's unacknowledged backlog first falls back to
the steady-state level observed before the first outage.

Reconciliation compares the device's own counters with the frame identities
(boot, sequence) stored in SQLite. No result is ever inferred: if a process or
query fails, the output says so.
"""

import argparse
import json
import os
import shutil
import signal
import socket
import sqlite3
import subprocess
import sys
import tempfile
import time
from datetime import datetime, timezone


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def wait_for_port(port, timeout_s=10.0):
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                return True
        except OSError:
            time.sleep(0.05)
    return False


class Proc:
    """A child process whose stdout and stderr are appended to one log file."""

    def __init__(self, name, argv, log_path):
        self.name, self.argv, self.log_path = name, argv, log_path
        self.p = None
        self.starts = 0

    def start(self):
        log = open(self.log_path, "ab")
        self.p = subprocess.Popen(self.argv, stdout=log, stderr=subprocess.STDOUT)
        log.close()
        self.starts += 1

    def kill(self, sig):
        if self.p and self.p.poll() is None:
            self.p.send_signal(sig)
            try:
                self.p.wait(timeout=15)
            except subprocess.TimeoutExpired:
                self.p.kill()
                self.p.wait()

    def running(self):
        return self.p is not None and self.p.poll() is None


def read_json_lines(path):
    out = []
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                line = line.strip()
                if line.startswith("{"):
                    try:
                        out.append(json.loads(line))
                    except ValueError:
                        pass
    except FileNotFoundError:
        pass
    return out


def parse_ts(ts):
    return datetime.strptime(ts, "%Y-%m-%dT%H:%M:%S.%fZ").replace(tzinfo=timezone.utc).timestamp()


def percentile(values, p):
    if not values:
        return None
    s = sorted(values)
    k = (len(s) - 1) * p / 100.0
    lo = int(k)
    hi = min(lo + 1, len(s) - 1)
    return s[lo] + (s[hi] - s[lo]) * (k - lo)


def reconcile(db_path, device_id, boot_id, acquired):
    con = sqlite3.connect(f"file:{db_path}?mode=ro", uri=True)
    try:
        row = con.execute(
            "SELECT boot_key FROM boots b JOIN devices d USING (device_id) "
            "WHERE d.device_id = ? AND b.boot_id = ?",
            (device_id, boot_id),
        ).fetchone()
        if row is None:
            return {"error": "boot not found in database"}
        key = row[0]
        frames, lo, hi = con.execute(
            "SELECT count(*), min(frame_sequence), max(frame_sequence) FROM frames WHERE boot_key=?",
            (key,),
        ).fetchone()
        gaps = con.execute(
            "SELECT reason, count(*), coalesce(sum(count),0) FROM frame_gaps WHERE boot_key=? "
            "GROUP BY reason",
            (key,),
        ).fetchall()
        gap_frames = sum(g[2] for g in gaps)
        # Sequences in [0, acquired) covered by neither a frame nor a gap record.
        covered = set(
            r[0]
            for r in con.execute("SELECT frame_sequence FROM frames WHERE boot_key=?", (key,))
        )
        for first, count in con.execute(
            "SELECT first_sequence, count FROM frame_gaps WHERE boot_key=?", (key,)
        ):
            covered.update(range(first, first + count))
        missing = [s for s in range(acquired) if s not in covered]
        beyond = [s for s in covered if s >= acquired]
        measurements = con.execute(
            "SELECT count(*) FROM measurements WHERE boot_key=?", (key,)
        ).fetchone()[0]
        conflicts = con.execute(
            "SELECT count(*) FROM frame_conflicts WHERE boot_key=?", (key,)
        ).fetchone()[0]
        return {
            "framesAcquiredByDevice": acquired,
            "framesStored": frames,
            "minSequence": lo,
            "maxSequence": hi,
            "gapRecords": [{"reason": g[0], "records": g[1], "frames": g[2]} for g in gaps],
            "gapFrames": gap_frames,
            "missingSequences": len(missing),
            "firstMissing": missing[:20],
            "unexpectedSequences": len(beyond),
            "measurementsStored": measurements,
            "measurementsExpected": frames * 16,
            "crcConflicts": conflicts,
            "lossless": not missing and not beyond and conflicts == 0
            and frames + gap_frames == acquired and measurements == frames * 16,
        }
    finally:
        con.close()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--scenario", required=True)
    ap.add_argument("--bin-dir", default="build/release")
    ap.add_argument("--mosquitto", default=shutil.which("mosquitto") or "/usr/sbin/mosquitto")
    ap.add_argument("--output", required=True)
    ap.add_argument("--workdir", help="keep logs and the database here (default: temp dir)")
    ap.add_argument("--git-sha", default="unknown")
    ap.add_argument("--scale", type=float, default=1.0,
                    help="multiply every device time by this (short validation runs)")
    args = ap.parse_args()

    with open(args.scenario) as f:
        scenario = json.load(f)
    speed = float(scenario["speed"])
    dev = scenario.get("device", {})
    batch = int(dev.get("batch", 50))
    rate = int(dev.get("rate", 50))
    health_s = float(dev.get("healthIntervalSeconds", 1))
    device_seconds = float(scenario["deviceSeconds"]) * args.scale
    events = sorted(
        (dict(e, startSeconds=e["startSeconds"] * args.scale,
              durationSeconds=e["durationSeconds"] * args.scale)
         for e in scenario["events"]),
        key=lambda e: e["startSeconds"],
    )

    work = args.workdir or tempfile.mkdtemp(prefix="thermolog-endurance-")
    os.makedirs(work, exist_ok=True)
    os.chmod(work, 0o777)  # mosquitto drops to its own user and persists here
    port = free_port()
    with open(os.path.join(work, "mosquitto.conf"), "w") as f:
        f.write(f"listener {port} 127.0.0.1\nallow_anonymous true\npersistence true\n"
                f"persistence_location {work}/\nautosave_interval 1\n"
                "max_queued_messages 100000\n")
    with open(os.path.join(work, "faults.json"), "w") as f:
        json.dump({"sensorFaults": [], "networkOutages": [
            {"startSeconds": e["startSeconds"], "durationSeconds": e["durationSeconds"]}
            for e in events if e["kind"] == "network"]}, f)

    broker_uri = f"tcp://127.0.0.1:{port}"
    db = os.path.join(work, "endurance.db")
    device_id = "endurance-01"
    broker = Proc("broker", [args.mosquitto, "-c", os.path.join(work, "mosquitto.conf")],
                  os.path.join(work, "mosquitto.log"))
    ingest = Proc("ingest", [os.path.join(args.bin_dir, "backend/thermolog-ingest"),
                             "--db", db, "--broker", broker_uri, "--log-level", "warn"],
                  os.path.join(work, "ingest.log"))
    device = Proc("device", [
        os.path.join(args.bin_dir, "simulator/thermolog-virtual-device"),
        "--device-id", device_id, "--broker", broker_uri,
        "--spool", os.path.join(work, "spool"), "--faults", os.path.join(work, "faults.json"),
        "--mode", "accelerated", "--speed", str(speed), "--duration", str(device_seconds),
        "--batch", str(batch), "--rate", str(rate), "--health-interval", str(health_s),
        "--drain-timeout", str(dev.get("drainTimeoutSeconds", 600)),
        "--summary", os.path.join(work, "device_summary.json")],
        os.path.join(work, "device.log"))

    broker.start()
    if not wait_for_port(port):
        sys.exit("broker did not start")
    ingest.start()
    time.sleep(1.0)
    device.start()
    t0 = time.monotonic()
    wall_start = datetime.now(timezone.utc)

    # Broker/backend actions in wall-clock order: (wall offset, action, event index).
    actions = []
    for i, e in enumerate(events):
        if e["kind"] in ("broker", "backend"):
            actions.append((e["startSeconds"] / speed, "stop", i))
            actions.append(((e["startSeconds"] + e["durationSeconds"]) / speed, "start", i))
    actions.sort()
    executed = {i: {} for i in range(len(events))}
    sigs = {"KILL": signal.SIGKILL, "TERM": signal.SIGTERM}
    crashes = []

    for offset, what, i in actions:
        while time.monotonic() - t0 < offset:
            if not device.running():
                break
            time.sleep(0.01)
        if not device.running():
            break
        e = events[i]
        proc = broker if e["kind"] == "broker" else ingest
        if what == "stop":
            if not proc.running():
                crashes.append({"process": proc.name, "noticedAtWallSeconds": time.monotonic() - t0})
            proc.kill(sigs[e.get("signal", "KILL")])
            executed[i]["stoppedAtWallSeconds"] = round(time.monotonic() - t0, 3)
        else:
            proc.start()
            executed[i]["restartedAtWallSeconds"] = round(time.monotonic() - t0, 3)
            if proc is broker and not wait_for_port(port):
                crashes.append({"process": "broker", "error": "did not restart"})

    rc = device.p.wait()
    wall_seconds = time.monotonic() - t0
    time.sleep(2.0)  # let the last transaction commit
    for p in (ingest, broker):
        if not p.running() and p.p is not None and p.p.returncode not in (0, -9, -15):
            crashes.append({"process": p.name, "returncode": p.p.returncode})
    ingest.kill(signal.SIGTERM)
    broker.kill(signal.SIGTERM)

    summary = {}
    try:
        with open(os.path.join(work, "device_summary.json")) as f:
            summary = json.load(f)
    except (OSError, ValueError) as exc:
        summary = {"error": f"device summary unreadable: {exc}"}

    # Health samples: wall offset since the device started, device time, backlog.
    samples = []
    for rec in read_json_lines(device.log_path):
        if rec.get("event") != "device_health":
            continue
        ts = parse_ts(rec["ts"])
        samples.append({"wall": ts - wall_start.timestamp(), "deviceSeconds": rec["slots"] / 10.0,
                        "pending": rec["pending"], "connected": rec["connected"],
                        "ackTimeouts": rec["ack_timeouts"], "republished": rec["republished"]})

    first_event = events[0]["startSeconds"] if events else device_seconds
    baseline = [s["pending"] for s in samples
                if 0.1 * first_event < s["deviceSeconds"] < first_event]
    threshold = max(int(percentile(baseline, 99) or 0), 2 * batch)
    gen_rate = 10.0 * speed  # frames per wall second

    results = []
    for i, e in enumerate(events):
        start, end = e["startSeconds"], e["startSeconds"] + e["durationSeconds"]
        nxt = events[i + 1]["startSeconds"] if i + 1 < len(events) else float("inf")
        window = [s for s in samples if start <= s["deviceSeconds"] < nxt]
        during = [s for s in window if s["deviceSeconds"] <= end + 1]
        after = [s for s in window if s["deviceSeconds"] > end]
        peak = max((s["pending"] for s in window if s["deviceSeconds"] <= end + 60 * speed),
                   default=None)
        cleared = next((s for s in after if s["pending"] <= threshold), None)
        reconnected = next((s for s in after if s["connected"]), None)
        end_wall = None
        if e["kind"] == "network":
            # Wall time at which device time reached the end of the outage.
            prior = [s for s in samples if s["deviceSeconds"] <= end]
            end_wall = prior[-1]["wall"] if prior else None
        elif "restartedAtWallSeconds" in executed[i]:
            end_wall = executed[i]["restartedAtWallSeconds"]
        clear_s = None
        reconnect_s = None
        replay_rate = None
        if reconnected is not None and end_wall is not None:
            reconnect_s = max(reconnected["wall"] - end_wall, 0.0)
        if cleared is not None and end_wall is not None:
            clear_s = max(cleared["wall"] - end_wall, 0.0)
            if clear_s > 0 and peak:
                replay_rate = round((peak + gen_rate * clear_s) / clear_s)
        entry = {
            "label": e.get("label", e["kind"]),
            "kind": e["kind"],
            "plannedStartDeviceSeconds": start,
            "durationDeviceSeconds": e["durationSeconds"],
            "durationWallSeconds": round(e["durationSeconds"] / speed, 3),
            "peakBacklogFrames": peak,
            "reconnectedWithinWallSeconds": round(reconnect_s, 2) if reconnect_s is not None else None,
            "clearedWithinWallSeconds": round(clear_s, 2) if clear_s is not None else None,
            "clearanceResolutionWallSeconds": health_s,
            "estimatedReplayFramesPerSecond": replay_rate,
            "disconnectedSamples": sum(1 for s in during if not s["connected"]),
        }
        entry.update(executed[i])
        if e["kind"] != "network" and "stoppedAtWallSeconds" in executed[i]:
            entry["observedStartDeviceSeconds"] = round(executed[i]["stoppedAtWallSeconds"] * speed)
        results.append(entry)

    recon = {"error": "device summary missing"}
    if "bootId" in summary:
        try:
            recon = reconcile(db, device_id, summary["bootId"], summary["acquisition"]["slots"])
        except sqlite3.Error as exc:
            recon = {"error": f"sqlite: {exc}"}

    ingest_errors = [r for r in read_json_lines(ingest.log_path) if r.get("level") == "error"]
    out = {
        "benchmark": scenario["name"],
        "kind": "accelerated_simulation",
        "note": scenario.get("description", ""),
        "generatedAtUtc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "gitCommit": args.git_sha,
        "scale": args.scale,
        "parameters": {
            "speed": speed, "deviceSeconds": device_seconds, "framesPerBatch": batch,
            "batchesPerSecondLimit": rate, "healthIntervalWallSeconds": health_s,
            "generationFramesPerWallSecond": gen_rate,
            "steadyStateBacklogThresholdFrames": threshold,
        },
        "deviceExitCode": rc,
        "wallSeconds": round(wall_seconds, 1),
        "processStarts": {"broker": broker.starts, "ingest": ingest.starts},
        "unexpectedProcessExits": crashes,
        "ingestErrorLogLines": len(ingest_errors),
        "outages": results,
        "device": {
            "acquisition": summary.get("acquisition"),
            "storage": summary.get("storage"),
            "uplink": summary.get("uplink"),
        },
        "reconciliation": recon,
        "workdir": work,
    }
    os.makedirs(os.path.dirname(os.path.abspath(args.output)), exist_ok=True)
    with open(args.output, "w") as f:
        json.dump(out, f, indent=2)
        f.write("\n")
    print(json.dumps({"lossless": recon.get("lossless"), "deviceExitCode": rc,
                      "wallSeconds": out["wallSeconds"], "output": args.output}))
    return 0 if recon.get("lossless") and rc == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
