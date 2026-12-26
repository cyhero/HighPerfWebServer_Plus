#!/usr/bin/env python3
import json
import os
import re
import signal
import subprocess
import sys
import tempfile
import time

BIN = sys.argv[1]
LABEL = sys.argv[2]
PORT = int(sys.argv[3]) if len(sys.argv) > 3 else 18888
DURATION = sys.argv[4] if len(sys.argv) > 4 else "5s"
THREADS = 8
WRK_THREADS = 4

REPO_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BENCH_DIR = os.path.join(REPO_DIR, "bench")
RESULTS_DIR = os.path.join(BENCH_DIR, "results")
os.makedirs(RESULTS_DIR, exist_ok=True)

def read_proc_stats(pid):
    rss_kb = 0
    try:
        with open(f"/proc/{pid}/status") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    rss_kb = int(line.split()[1])
                    break
    except Exception:
        pass
    cpu_ticks = 0
    try:
        with open(f"/proc/{pid}/stat") as f:
            parts = f.read().split()
            cpu_ticks = int(parts[13]) + int(parts[14])
    except Exception:
        pass
    return rss_kb, cpu_ticks

def run_wrk(url, conns, script_path):
    cmd = [
        "wrk",
        f"-t{min(WRK_THREADS, conns)}",
        f"-c{conns}",
        f"-d{DURATION}",
        "-s", script_path,
        url,
    ]
    out = subprocess.check_output(cmd, stderr=subprocess.STDOUT, text=True)
    m = re.search(r"LAT_JSON:(\{.*\})", out)
    if not m:
        raise RuntimeError(f"Missing LAT_JSON in wrk output:\n{out}")
    data = json.loads(m.group(1))
    dur_s = data["duration_us"] / 1e6
    data["qps"] = round(data["requests"] / dur_s, 1) if dur_s > 0 else 0.0
    data["mb_per_s"] = round((data["bytes"] / (1024 * 1024)) / dur_s, 2) if dur_s > 0 else 0.0
    data["total_errors"] = (
        data["err_connect"] + data["err_read"] + data["err_write"] + data["err_status"] + data["err_timeout"]
    )
    return data

def main():
    tmp_storage = tempfile.mkdtemp(prefix="hpws_bench_")
    err_log = os.path.join(tmp_storage, "error.log")
    proc = subprocess.Popen(
        [
            BIN,
            "--host", "127.0.0.1",
            "--port", str(PORT),
            "--threads", str(THREADS),
            "--resources", os.path.join(REPO_DIR, "resources"),
            "--storage", tmp_storage,
            "--error-log", err_log,
            "--idle-timeout-ms", "15000",
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    time.sleep(0.5)
    if proc.poll() is not None:
        raise RuntimeError(f"Server exited immediately with code {proc.returncode}")

    clk_tck = os.sysconf(os.sysconf_names["SC_CLK_TCK"])
    lat_lua = os.path.join(BENCH_DIR, "latency.lua")
    close_lua = os.path.join(BENCH_DIR, "close_latency.lua")

    # Warmup
    run_wrk(f"http://127.0.0.1:{PORT}/healthz", 64, lat_lua)

    scenarios = [
        ("healthz_ka_c64",   f"http://127.0.0.1:{PORT}/healthz",   64,   lat_lua),
        ("healthz_ka_c256",  f"http://127.0.0.1:{PORT}/healthz",   256,  lat_lua),
        ("healthz_ka_c1000", f"http://127.0.0.1:{PORT}/healthz",   1000, lat_lua),
        ("healthz_ka_c2000", f"http://127.0.0.1:{PORT}/healthz",   2000, lat_lua),
        ("static_ka_c64",    f"http://127.0.0.1:{PORT}/",          64,   lat_lua),
        ("static_ka_c256",   f"http://127.0.0.1:{PORT}/",          256,  lat_lua),
        ("static_ka_c1000",  f"http://127.0.0.1:{PORT}/",          1000, lat_lua),
        ("static_ka_c2000",  f"http://127.0.0.1:{PORT}/",          2000, lat_lua),
        ("api_info_ka_c256", f"http://127.0.0.1:{PORT}/api/info",  256,  lat_lua),
        ("healthz_sc_c64",   f"http://127.0.0.1:{PORT}/healthz",   64,   close_lua),
        ("healthz_sc_c256",  f"http://127.0.0.1:{PORT}/healthz",   256,  close_lua),
    ]

    results = {"label": LABEL, "timestamp": time.strftime("%Y-%m-%d %H:%M:%S %z"), "scenarios": {}}
    try:
        print(f"=== Benchmark: {LABEL} (server threads={THREADS}, wrk threads={WRK_THREADS}, dur={DURATION}) ===")
        print(f"{'Scenario':<18} {'QPS':>10} {'P50(ms)':>8} {'P95(ms)':>8} {'P99(ms)':>8} {'Err':>5} {'CPU%':>6} {'RSS(MB)':>8}")
        for name, url, conns, script in scenarios:
            rss0, cpu0 = read_proc_stats(proc.pid)
            t0 = time.monotonic()
            r = run_wrk(url, conns, script)
            dt = time.monotonic() - t0
            rss1, cpu1 = read_proc_stats(proc.pid)
            cpu_pct = round(((cpu1 - cpu0) / clk_tck) / dt * 100.0, 1) if dt > 0 else 0.0
            rss_mb = round(max(rss0, rss1) / 1024.0, 1)
            r["cpu_pct"] = cpu_pct
            r["rss_mb"] = rss_mb
            results["scenarios"][name] = r
            print(
                f"{name:<18} {r['qps']:>10.1f} {r['p50_us']/1000:>8.2f} {r['p95_us']/1000:>8.2f} "
                f"{r['p99_us']/1000:>8.2f} {r['total_errors']:>5d} {cpu_pct:>6.1f} {rss_mb:>8.1f}"
            )
    finally:
        proc.send_signal(signal.SIGTERM)
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()

    out_path = os.path.join(RESULTS_DIR, f"{LABEL}.json")
    with open(out_path, "w") as f:
        json.dump(results, f, indent=2)
    print(f"Saved: {out_path}")

if __name__ == "__main__":
    main()
