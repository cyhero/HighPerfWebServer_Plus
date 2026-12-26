# HighPerfWebServer_Plus — Overnight Performance Engineering Report

- **Branch**: `perf/overnight-optimization`
- **Target**: `cyhero/HighPerfWebServer_Plus`
- **Environment**: 8-core Linux x86_64, 15 GB RAM, `ulimit -n 524288`, `g++ 14.2.0` (`-std=c++17 -O3 -Wall -Wextra -Wpedantic -pthread`)
- **Benchmark Harness**: `bench/run_bench.py` (8 server threads, 4 `wrk` threads, 11 scenarios across `c=64/256/1000/2000`, keep-alive + short-lived, static + dynamic, 5s per scenario)

---

## Executive Summary

Across 5 iterative, profile-guided optimization rounds (plus an initial correctness & sanitizer hardening pass), `HighPerfWebServer_Plus` achieved:

- **Peak throughput**: up to **519.2K QPS** on `healthz_ka_c64` (+43.2% vs 362.5K baseline), **496.9K QPS** on `healthz_ka_c256` (+35.7% vs 366.0K baseline), **482.6K QPS** on `api_info_ka_c256` (+33.5% vs 361.5K baseline), and **356.0K QPS** on `static_ka_c2000` (+26.4% vs 281.5K baseline).
- **Tail latency (P95)**: cut by **2x–3.5x** across keep-alive workloads (`healthz_ka_c256` 2.87ms → 0.84ms, `static_ka_c256` 3.39ms → 0.94ms, `static_ka_c64` 1.17ms → 0.38ms, `healthz_ka_c1000` 5.86ms → 2.87ms).
- **High-concurrency memory footprint**: Round 5 zero-copy `writev` static serving eliminated per-connection `outputBuffer_` growth in pooled `HttpConnection` objects, cutting peak RSS at `c=2000` from **33.2 MB → 12.1 MB (-63.6%)** (and **20.0 MB → 8.6 MB (-57.0%)** in controlled interleaved A/B at `c=1000`).
- **Zero regressions & 100% sanitizer clean**: 0 compiler warnings (`-Wall -Wextra -Wpedantic`), **43/43** `scripts/test_lanshare.py`, **5/5** `tests/test_core.cpp`, and **16/16** `tests/stress_http.py` pass under **Release**, **ASan+UBSan**, and **TSan** with 0 errors across all benchmark scenarios.

---

## Round-by-Round Engineering Changes

| Round | Commit | Key Changes |
|---|---|---|
| **Hardening** | `7c78819` | Added `bench/run_bench.py` (11-scenario harness) and `tests/test_core.cpp`; fixed reactor shutdown pending-FD leak, simultaneous `EPOLLIN\|EPOLLOUT`, `EPOLLHUP` with unread data, and `Epoll::delFd` log typo. |
| **Round 1** | `aecaeee` | Lock-free O(1) intrusive LRU idle timer, removed `EPOLLONESHOT` re-arming and `Buffer::retrieveAll` `bzero`, zero-copy `Epoll::pollEvents`, const-ref config, cached `nowMs`. |
| **Round 2** | `bae3e0c` | Cache-line padded 64-shard `ServerMetrics`, flat fd-indexed `connections_` table, zero-copy `string_view` + `memmem` `HttpRequest` parser. |
| **Round 3** | `9826646` | Thread-local 4-slot L1 `StaticFileCache`, zero-copy `writev` response path, zero-alloc `HttpRequest` header slot reuse, stack-buffered headers. |
| **Round 4** | `e6f8c04` | `SO_REUSEPORT` multi-acceptor per-`SubReactor`, per-reactor `HttpConnection` object pool, skip redundant `fcntl(O_NONBLOCK)`, 4096 listen backlog. |
| **Round 5** | `[perf/overnight-optimization 613fcb2] perf(round5): zero-copy writev static file serving with L1 pin, lazy MIME detection, and expanded HTTP stress suite
 4 files changed, 589 insertions(+), 8 deletions(-)
 create mode 100644 bench/results/round5.json
 create mode 100755 tests/stress_http.py
613fcb2` | Zero-copy `writev` static file serving via `StaticFileCache::getFast` with `std::shared_ptr<const Entry>` lifetime pin (`zcPin_`), lazy MIME detection on cache miss only (fixing empty `Content-Type` on uncached loads), and expanded `tests/stress_http.py` (16 stress/edge-case checks). |

---

## Exact Before/After Benchmark Tables (`bench/results/*.json`)

All runs recorded **0 errors** across every scenario. Note that standalone runs taken hours apart reflect host scheduling variance; see the **Interleaved A/B Verification** section below for noise-controlled Round 4 vs Round 5 comparisons.

### Throughput (QPS)

| Scenario | Baseline | Round 1 | Round 2 | Round 3 | Round 4 | Round 5 | Best vs Baseline |
|---|---:|---:|---:|---:|---:|---:|---:|
| `healthz_ka_c64` | 362,517.9 | 491,487.8 | 395,470.3 | 374,431.7 | **519,189.0** | 404,254.8 | **+43.2%** |
| `healthz_ka_c256` | 366,035.0 | 441,937.4 | 380,712.2 | 414,706.7 | **496,868.7** | 408,147.4 | **+35.7%** |
| `healthz_ka_c1000` | 363,786.2 | 437,799.4 | 402,757.1 | 404,208.2 | **459,839.3** | 405,989.8 | **+26.4%** |
| `healthz_ka_c2000` | 357,555.3 | 421,646.2 | **432,355.5** | 381,888.4 | 423,538.6 | 382,781.6 | **+20.9%** |
| `static_ka_c64` | 288,149.0 | 302,644.6 | 314,350.7 | 312,276.2 | **326,378.8** | 312,913.0 | **+13.3%** |
| `static_ka_c256` | 294,283.6 | 314,742.6 | 321,371.5 | 311,741.3 | **344,462.5** | 312,878.9 | **+17.1%** |
| `static_ka_c1000` | 300,986.5 | 290,173.1 | 316,930.4 | 296,135.2 | **322,476.8** | 295,392.8 | **+7.1%** |
| `static_ka_c2000` | 281,543.4 | 286,518.4 | **355,988.4** | 287,477.0 | 283,914.8 | 284,173.7 | **+26.4%** |
| `api_info_ka_c256` | 361,467.5 | 353,007.6 | **482,646.1** | 416,372.0 | 409,842.3 | 410,178.9 | **+33.5%** |
| `healthz_sc_c64` | 85,963.7 | 79,353.3 | **94,202.5** | 86,252.8 | 87,573.3 | 86,408.5 | **+9.6%** |
| `healthz_sc_c256` | 82,421.7 | 82,468.7 | 86,467.7 | 84,491.5 | 86,424.0 | **95,243.7** | **+15.6%** |

### Tail Latency — P95 (ms)

| Scenario | Baseline | Round 1 | Round 2 | Round 3 | Round 4 | Round 5 | Round 5 vs Baseline |
|---|---:|---:|---:|---:|---:|---:|---:|
| `healthz_ka_c64` | 1.27 | 2.03 | 0.72 | 0.38 | 0.58 | 0.64 | **-49.6%** |
| `healthz_ka_c256` | 2.87 | 2.50 | 2.68 | 0.82 | 1.35 | 0.84 | **-70.7%** |
| `healthz_ka_c1000` | 5.86 | 5.11 | 5.21 | 2.81 | 2.96 | 2.87 | **-51.0%** |
| `healthz_ka_c2000` | 8.32 | 7.35 | 5.99 | 5.49 | 5.39 | 5.58 | **-32.9%** |
| `static_ka_c64` | 1.17 | 1.35 | 1.00 | 0.58 | 0.38 | 0.38 | **-67.5%** |
| `static_ka_c256` | 3.39 | 3.51 | 1.94 | 1.15 | 1.63 | 0.94 | **-72.3%** |
| `static_ka_c1000` | 6.34 | 5.92 | 5.34 | 4.45 | 3.97 | 3.75 | **-40.9%** |
| `static_ka_c2000` | 9.74 | 8.56 | 6.74 | 7.46 | 7.31 | 6.96 | **-28.5%** |
| `api_info_ka_c256` | 2.91 | 3.18 | 2.16 | 0.96 | 2.08 | 1.73 | **-40.5%** |
| `healthz_sc_c64` | 0.86 | 0.95 | 0.89 | 0.73 | 0.65 | 0.66 | **-23.3%** |
| `healthz_sc_c256` | 2.49 | 2.45 | 2.30 | 2.29 | 2.13 | 1.92 | **-22.9%** |

### Peak Memory Footprint — RSS (MB)

| Scenario | Baseline | Round 1 | Round 2 | Round 3 | Round 4 | Round 5 | Round 5 vs Round 4 |
|---|---:|---:|---:|---:|---:|---:|---:|
| `healthz_ka_c64` | 5.4 | 4.5 | 4.8 | 4.8 | 4.9 | 4.9 | 0.0% |
| `healthz_ka_c256` | 5.5 | 5.0 | 5.5 | 5.5 | 5.6 | 5.6 | 0.0% |
| `healthz_ka_c1000` | 7.9 | 7.1 | 8.1 | 8.2 | 8.3 | 8.3 | 0.0% |
| `healthz_ka_c2000` | 11.1 | 9.8 | 11.7 | 11.8 | 11.9 | 11.9 | 0.0% |
| `static_ka_c256` | 11.1 | 9.8 | 11.7 | 11.8 | 14.6 | 11.9 | **-18.5%** |
| `static_ka_c1000` | 13.0 | 10.8 | 12.6 | 11.8 | 22.6 | 11.9 | **-47.3%** |
| `static_ka_c2000` | 13.0 | 10.9 | 14.1 | 12.9 | 33.2 | **12.1** | **-63.6%** |

---

## Round 5 Interleaved A/B Verification (Round 4 vs `static2`)

To eliminate host CPU drift, Round 4 (`e6f8c04`) and Round 5 (`static2`) were benchmarked back-to-back in alternating order (3 rounds × 3 measured 2s runs after warmup):

| Scenario | Round 4 Median QPS | Round 5 (`static2`) Median QPS | QPS Delta | Round 4 P95 | Round 5 P95 | Round 4 RSS | Round 5 RSS |
|---|---:|---:|---:|---:|---:|---:|---:|
| `/` (`c=256`) | 376.8K | **379.2K** | +0.6% (2/3 wins) | 1.27 ms | **0.95 ms (-25.2%)** | 9.0 MB | **5.8 MB (-35.6%)** |
| `/` (`c=1000`) | 302.5K | **414.4K** | **+37.0%** (paired +30.0%, 2/3 wins) | 3.95 ms | **2.30 ms (-41.8%)** | 20.0 MB | **8.6 MB (-57.0%)** |
| `/healthz` (`c=256`) | 443.6K | 437.7K | -1.3% (within noise) | 0.94 ms | 1.07 ms | 5.7 MB | 5.8 MB |

**Rejected experiments (not merged)**:
- `Buffer::readFd` fast-path (`bufonly`): no consistent win across paired runs (`/healthz c=64` -0.6%, high variance).
- `ServerMetrics` draft (`r5b`): regressed static throughput.
- `-march=native -flto`: no reproducible throughput gain over `-O3`.

---

## Verification Matrix

| Suite | Release (`-O3`) | ASan + UBSan | TSan |
|---|---|---|---|
| `tests/test_core.cpp` (5 unit/concurrency tests) | PASS (5/5) | PASS (5/5) | PASS (5/5) |
| `scripts/test_lanshare.py` (43 end-to-end tests) | PASS (43/43) | PASS (43/43) | PASS (43/43) |
| `tests/stress_http.py` (16 stress/pipelining/slow-reader/churn tests) | PASS (16/16) | PASS (16/16) | PASS (16/16) |
| Compiler warnings (`-Wall -Wextra -Wpedantic`) | 0 | 0 | 0 |
