#  Licensed to the Apache Software Foundation (ASF) under one
#  or more contributor license agreements.  See the NOTICE file
#  distributed with this work for additional information
#  regarding copyright ownership.  The ASF licenses this file
#  to you under the Apache License, Version 2.0 (the
#  "License"); you may not use this file except in compliance
#  with the License.  You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
#  Unless required by applicable law or agreed to in writing, software
#  distributed under the License is distributed on an "AS IS" BASIS,
#  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#  See the License for the specific language governing permissions and
#  limitations under the License.
"""One ET_NET thread: small requests stay prompt while bulk downloads share the thread.

ATS runs one net thread, so every connection shares one event loop. Two clients download a cached 64 MiB object again and
again, reading as fast as they can: one over HTTP/1.1, one over HTTP/2. Probes request a cached 1 KiB object every 10 ms,
one at a time, on an HTTP/1.1 connection, on an HTTP/2 connection, and as streams on the HTTP/2 bulk connection. A
probe that waits for the one before it counts from when it was due, so a stall counts against every probe it delays.
Each probe's p99 under load must stay within a bound of its p99 without the load; check_fairness() derives the bound.
"""

import math
import os
import re
import sys
import time
from pathlib import Path

import psutil
import pytest
from tools.uranium.services import ATS, ATSFactory, CommandResult, ProcessService, ServiceFactory

CLIENT = Path(__file__).with_name("fairness_client.py")
ORIGIN = Path(__file__).with_name("fairness_origin.py")
BULK_SIZE = 64 * 1024 * 1024
PROBE_SIZE = 1024
FRAGMENT = "proxy.config.cache.target_fragment_size"
HTTP_WATER_MARK = "proxy.config.http.default_buffer_water_mark"
H2_WATER_MARK = "proxy.config.http2.default_buffer_water_mark"
BOUND_RECORDS = (FRAGMENT, HTTP_WATER_MARK, H2_WATER_MARK)
STAT_SYNC = "proxy.config.raw_stat_sync_interval_ms"
STAT_SYNC_MS = 500  # Keeps LONGEST_PASS current when read under load.
LONGEST_PASS = "proxy.process.eventloop.io.work.max.10s"
LONGEST_PASS_WINDOW_S = 10  # LONGEST_PASS covers this many whole seconds before the one in which stats last synced.
FRAME = 16384  # RFC 9113, Section 6.5.2: initial SETTINGS_MAX_FRAME_SIZE; fairness_client.py does not change it.
WINDOW = 1024 * 1024  # The HTTP/2 bulk client's stream window
# The HTTP/1.1 and HTTP/2 bulk transfers; both are charged an HTTP/2 write buffer, which over-counts the HTTP/1.1 one.
BULK_TRANSFERS = 2
PASSES = 4
INTERVAL_MS = 10
FLOOR_MS = 2 * INTERVAL_MS  # A probe answered within two of its own intervals is prompt.
POWER_MARGIN = 2  # A whole-object pass must take at least this many times the largest bound.
IDLE_SAMPLE_S = 1.0
BASELINE_S = 3
LOADED_S = 5
TEARDOWN_S = 2.0  # cache_hit_fresh counts at transaction teardown, just after the response; this bounds only a miss.
# Runnable under load: the net thread, a cache disk thread and four client processes. With fewer CPUs, scheduling delay
# lands in the probe latencies.
MIN_CPUS = 6
PROBES = ("h1", "h2", "h2_shared")
# One case per configuration: transport and the records it sets. Both HTTP/2 water marks on plaintext, the default on TLS.
CASES = (
    pytest.param("plain", {}, id="plain"),
    pytest.param("plain", {H2_WATER_MARK: 131072}, id="plain-h2-water-mark-128k"),
    pytest.param("tls", {}, id="tls"),
)
MANY_STREAMS = (8, 16)
MANY_WINDOW = 16 * 1024 * 1024  # The many-stream client's stream and connection windows


def cgroup_cpus() -> float | None:
    """CPUs the cgroup v2 cpu.max quotas of this process's cgroup and its ancestors allow, or None for no quota."""
    root = Path("/sys/fs/cgroup")
    try:
        entry = next(line for line in Path("/proc/self/cgroup").read_text().splitlines() if line.startswith("0::"))
    except (OSError, StopIteration):
        return None
    group = root / entry[3:].lstrip("/")
    limits = []
    for directory in (group, *group.parents):
        if not directory.is_relative_to(root):
            break
        try:
            quota, period = (directory / "cpu.max").read_text().split()
            if quota != "max":
                limits.append(int(quota) / int(period))
        except (OSError, ValueError):
            continue
    return min(limits, default=None)


def usable_cpus() -> int:
    """CPUs this process may run on: its affinity mask, capped by any cgroup v2 quota."""
    cpus = len(os.sched_getaffinity(0)) if hasattr(os, "sched_getaffinity") else os.cpu_count() or 1
    quota = cgroup_cpus()
    return cpus if quota is None else min(cpus, math.floor(quota))


def idle_cpus() -> float:
    """CPUs idle host-wide over IDLE_SAMPLE_S."""
    return (psutil.cpu_count() or 1) * (1 - psutil.cpu_percent(interval=IDLE_SAMPLE_S) / 100)


class Fairness:
    """A started ATS on one net thread, its origin, the client ports and the records the bound uses."""

    def __init__(self, ats_factory: ATSFactory, services: ServiceFactory, use_tls: bool, records: dict[str, object]) -> None:
        origin_port = services.allocate_port()
        h2c_port = services.allocate_port()
        origin = services.process(
            "origin",
            [sys.executable, ORIGIN, str(origin_port), "--bulk-size", str(BULK_SIZE), "--probe-size", str(PROBE_SIZE)],
            ready_port=origin_port,
        )
        ats = ats_factory.create("ts", enable_tls=True)
        ats.add_default_ssl_files()
        if use_tls:
            # A system openssl.cnf can turn kTLS on for every SSL_CTX; this case runs userspace TLS.
            ats.set_environment("OPENSSL_CONF", os.devnull)
        ats.records.update(
            {
                "proxy.config.http.server_ports": f"{ats.http_port} {h2c_port}:proto=http2 {ats.https_port}:ssl",
                "proxy.config.exec_thread.autoconfig.enabled": 0,
                "proxy.config.exec_thread.limit": 1,
                **records,
            }
        )
        ats.remap_config.add_line(f"map / http://127.0.0.1:{origin_port}/")
        origin.start()
        ats.start()
        self.ats = ats
        self.services = services
        self.use_tls = use_tls
        self.ports = {"h1": ats.https_port, "h2": ats.https_port} if use_tls else {"h1": ats.http_port, "h2": h2c_port}
        self.config = {name: config_value(ats, name) for name in (*BOUND_RECORDS, *records)}

    def client(self, name: str, proto: str, *options: str) -> ProcessService:
        command = [sys.executable, CLIENT, str(self.ports[proto]), "--proto", proto, *options]
        if self.use_tls:
            command.append("--tls")
        return self.services.process(name, command)


def config_value(ats: ATS, name: str) -> int:
    result = ats.traffic_ctl("config", "get", name)
    assert result.returncode == 0, result.output
    return int(result.stdout.split()[-1])


def report_of(result: CommandResult) -> dict[str, int]:
    assert result.returncode == 0, result.output
    return {key: int(value) for key, value in re.findall(r"^(\w+)=(\d+)$", result.stdout, re.MULTILINE)}


def cache_hits(ats: ATS) -> int:
    result = ats.traffic_ctl("metric", "get", "proxy.process.http.cache_hit_fresh")
    assert result.returncode == 0, result.output
    return int(result.stdout.split()[-1])


def wait_for_cache_hits(ats: ATS, count: int) -> int:
    """Poll until cache_hit_fresh reaches @a count or TEARDOWN_S passes; return the last reading."""
    deadline = time.monotonic() + TEARDOWN_S
    while (hits := cache_hits(ats)) < count and time.monotonic() < deadline:
        time.sleep(0.05)
    return hits


def rate(report: dict[str, int]) -> float:
    """Bulk bytes per second."""
    assert report.get("bulk_us", 0) > 0, report
    return report["bulk_bytes"] / (report["bulk_us"] / 1e6)


def scheduled(duration_s: float) -> int:
    """Probes a client sends in @a duration_s: its schedule is fixed, so it sends them all, late or not."""
    return int(duration_s * 1000 // INTERVAL_MS)


def warm(fair: Fairness) -> None:
    """Fill the cache, then fetch each object again until both fetches hit it."""
    paths = ("/bulk", "/probe")
    for attempt in range(4):
        hits = cache_hits(fair.ats)
        for path in paths:
            name = f"warm{attempt}{path.replace('/', '-')}"
            report = report_of(fair.client(name, "h1", "--bulk", path, "--count", "1").run(timeout=120))
            assert report["bulk_fetches"] == 1, report
        if attempt > 0 and wait_for_cache_hits(fair.ats, hits + len(paths)) >= hits + len(paths):
            return
        time.sleep(0.5)  # The cache write commits after the response ends.
    raise AssertionError("the objects never hit the cache")


def probe_options(start_file: Path, duration: float) -> list[str]:
    return ["--probe", "/probe", "--start-file", str(start_file), "--interval-ms", str(INTERVAL_MS), "--duration", str(duration)]


def baseline(fair: Fairness) -> dict[str, dict[str, int]]:
    """Probe p99s without bulk load; h2_shared runs alone on its connection, as h2 does."""
    start = fair.ats.run_directory / "baseline-start"
    clients = {
        "h1": fair.client("base-h1", "h1", *probe_options(start, BASELINE_S)),
        "h2": fair.client("base-h2", "h2", *probe_options(start, BASELINE_S)),
        "h2_shared": fair.client("base-h2-shared", "h2", *probe_options(start, BASELINE_S)),
    }
    for client in clients.values():
        client.start()
    start.touch()
    return {name: report_of(client.wait(timeout=BASELINE_S + 60)) for name, client in clients.items()}


def longest_pass_us(ats: ATS) -> float:
    """The net thread's longest dispatch and ready-list pass in LONGEST_PASS's window, in us; LONGEST_PASS is in ns."""
    result = ats.traffic_ctl("metric", "get", LONGEST_PASS)
    assert result.returncode == 0, result.output
    return int(result.stdout.split()[-1]) / 1000


def loaded(fair: Fairness, bulk_options: list[str], read_longest_pass: bool) -> dict[str, dict[str, int]]:
    """Probe p99s while the HTTP/1.1 and HTTP/2 bulk clients download; h2_shared also carries the HTTP/2 bulk streams.

    :param fair: The started ATS.
    :param bulk_options: fairness_client.py options for h2_shared's bulk role.
    :param read_longest_pass: Keep the bulk load running until LONGEST_PASS covers only it, then read it.
    """
    start = fair.ats.run_directory / "loaded-start"
    stop = fair.ats.run_directory / "loaded-stop"
    bulk_h1 = fair.client("load-bulk-h1", "h1", "--bulk", "/bulk", "--stop-file", str(stop))
    shared = fair.client(
        "load-h2-shared", "h2", "--bulk", "/bulk", "--stop-file", str(stop), *bulk_options, *probe_options(start, LOADED_S)
    )
    probes = {
        "h1": fair.client("load-h1", "h1", *probe_options(start, LOADED_S)),
        "h2": fair.client("load-h2", "h2", *probe_options(start, LOADED_S)),
    }
    hits = cache_hits(fair.ats)
    bulk_h1.start()
    shared.start()
    for client in probes.values():
        client.start()
    bulk_h1.wait_for_output("STARTED", timeout=60)
    shared.wait_for_output("STARTED", timeout=60)
    bulk_since = time.monotonic()
    start.touch()
    reports = {name: report_of(client.wait(timeout=LOADED_S + 60)) for name, client in probes.items()}
    shared.wait_for_output("PROBES_DONE", timeout=60)
    if read_longest_pass:
        # Until the window's oldest whole second starts after the bulk did, and stats have synced since.
        ready = bulk_since + LONGEST_PASS_WINDOW_S + 1 + 2 * fair.config[STAT_SYNC] / 1000
        time.sleep(max(0.0, ready - time.monotonic()))
        reports["pass"] = {"longest_us": int(longest_pass_us(fair.ats))}
    stop.touch()
    reports["h2_shared"] = report_of(shared.wait(timeout=120))
    reports["bulk_h1"] = report_of(bulk_h1.wait(timeout=120))
    fetches = reports["bulk_h1"]["bulk_fetches"] + reports["h2_shared"]["bulk_fetches"]
    probed = sum(reports[name]["probes"] for name in PROBES)
    # Origin fetches would make the load an origin transfer, not a cache read.
    assert wait_for_cache_hits(fair.ats, hits + fetches + probed) >= hits + fetches + probed, "a loaded fetch missed the cache"
    return reports


def measure(
    fair: Fairness, bulk_options: list[str], pass_bytes: int, read_longest_pass: bool
) -> tuple[dict[str, dict[str, int]], dict[str, dict[str, int]], float]:
    """Warm the cache, then probe without and with the bulk load; print the bulk rates and pass sizes.

    :param fair: The started ATS.
    :param bulk_options: fairness_client.py options for h2_shared's bulk role.
    :param pass_bytes: The most a pass can write, by the code.
    :param read_longest_pass: Also measure and print the longest pass under the bulk load alone.
    :returns: The baseline and loaded reports, and the combined bulk rate in bytes per second.
    """
    warm(fair)
    base = baseline(fair)
    load = loaded(fair, bulk_options, read_longest_pass)
    bulk_rate = rate(load["bulk_h1"]) + rate(load["h2_shared"])
    line = (
        f"\nfairness: {usable_cpus()} CPUs; bulk h1 {rate(load['bulk_h1']) / 1e6:.0f} MB/s "
        f"({load['bulk_h1']['bulk_fetches']} fetches), h2 {rate(load['h2_shared']) / 1e6:.0f} MB/s "
        f"({load['h2_shared']['bulk_fetches']} fetches); pass <= {pass_bytes} bytes by the code, "
        f"{pass_bytes / bulk_rate * 1000:.1f} ms at the bulk rate"
    )
    if read_longest_pass:
        longest_us = load["pass"]["longest_us"]
        line += (
            f"; longest pass under the bulk load {longest_us / 1000:.1f} ms, ~{longest_us / 1e6 * bulk_rate:.0f} bytes at the "
            "bulk rate"
        )
    print(line)
    return base, load, bulk_rate


def probe_line(name: str, base: dict[str, dict[str, int]], load: dict[str, dict[str, int]], bound_us: float | None) -> str:
    """Print and return @a name's baseline and loaded latencies, with @a bound_us if given; check every probe ran."""
    before, after = base[name], load[name]
    line = (
        f"{name}: baseline p50/p99/max {before['probe_p50_us'] / 1000:.2f}/{before['probe_p99_us'] / 1000:.2f}/"
        f"{before['probe_max_us'] / 1000:.2f} ms ({before['probes']}); loaded {after['probe_p50_us'] / 1000:.2f}/"
        f"{after['probe_p99_us'] / 1000:.2f}/{after['probe_max_us'] / 1000:.2f} ms ({after['probes']})"
    )
    if bound_us is not None:
        line += f"; p99 bound {bound_us / 1000:.2f} ms"
    print(f"fairness: {line}")
    assert before["probes"] >= scheduled(BASELINE_S) and after["probes"] >= scheduled(LOADED_S), line
    return line


def require_cpus() -> None:
    """Skip with fewer than MIN_CPUS usable CPUs, or fewer than MIN_CPUS idle: other work on the host skews the latencies."""
    if (cpus := usable_cpus()) < MIN_CPUS:
        pytest.skip(f"{cpus} CPUs, fewer than the {MIN_CPUS} runnable under load")
    if (idle := idle_cpus()) < MIN_CPUS:
        pytest.skip(f"{idle:.1f} CPUs idle, fewer than the {MIN_CPUS} runnable under load")


def check_fairness(fair: Fairness) -> None:
    """Check each probe's loaded p99 against its fair bound.

    NetHandler::process_ready_list requeues a VC that wrote all it had, so a VC can run more than once in a pass. Within a
    pass, only an HTTP/2 session refills its own write buffer, from its streams' buffers. The cache appends at most one
    fragment once the tunnel buffer drops below its water mark, and that append is an event, outside the pass. A pass
    therefore writes at most, per bulk transfer, one fragment, the HTTP water mark, and the HTTP/2 write buffer at its
    water mark plus one frame: the pass size. At the bulk clients' combined rate R, a pass takes at most the pass size / R.
    A probe that arrives mid-pass waits for that pass, is read in the next and answered after it. PASSES covers those
    passes, with room for the clients sharing the host's CPUs. FLOOR_MS absorbs loopback and wake-up jitter when R is
    high. A probe stream on the bulk connection also queues behind bulk DATA already sent: at most the client's WINDOW,
    drained at that connection's rate. The records in the bound are read back from the running ATS.

    A pass that wrote a whole 64 MiB object would take ~7 times the rate-scaled slack, and fails the bound wherever it
    takes longer than FLOOR_MS: while R is below 64 MiB / FLOOR_MS, ~3.4 GB/s. Where writing BULK_SIZE at R takes under
    POWER_MARGIN times the largest bound, such a pass could hide within it, and a run that passes skips instead.

    :param fair: The started ATS.
    """
    config = fair.config
    pass_bytes = BULK_TRANSFERS * (config[FRAGMENT] + config[HTTP_WATER_MARK] + config[H2_WATER_MARK] + FRAME)
    base, load, bulk_rate = measure(fair, ["--window", str(WINDOW)], pass_bytes, read_longest_pass=False)
    slack_us = max(FLOOR_MS * 1000, PASSES * pass_bytes / bulk_rate * 1e6)
    extra_us = {"h2_shared": WINDOW / rate(load["h2_shared"]) * 1e6}
    bounds_us = {name: base[name]["probe_p99_us"] + slack_us + extra_us.get(name, 0) for name in PROBES}
    failures = []
    for name in PROBES:
        bound_us = bounds_us[name]
        line = probe_line(name, base, load, bound_us)
        if load[name]["probe_p99_us"] > bound_us:
            failures.append(line)
    assert fair.ats.is_running, fair.ats.process_output
    assert not failures, f"probe p99 over its bound under bulk load, {usable_cpus()} CPUs:\n" + "\n".join(failures)
    whole_us = BULK_SIZE / bulk_rate * 1e6
    largest_us = max(bounds_us.values())
    if whole_us < POWER_MARGIN * largest_us:
        pytest.skip(
            f"R = {bulk_rate / 1e6:.0f} MB/s writes the {BULK_SIZE}-byte object in {whole_us / 1000:.2f} ms, under "
            f"{POWER_MARGIN} times the largest bound, {largest_us / 1000:.2f} ms: a whole-object pass could hide within it"
        )


@pytest.mark.parametrize(("transport", "records"), CASES)
def test_net_thread_fairness(ats_factory: ATSFactory, services: ServiceFactory, transport: str, records: dict[str, object]) -> None:
    """Probe latency under bulk load on one net thread, over userspace TLS or plaintext.

    :param ats_factory: Proxy factory.
    :param services: Origin and client factory.
    :param transport: tls for TLS on every connection, plain for HTTP/1.1 and prior-knowledge h2c.
    :param records: Records the case sets.
    """
    require_cpus()
    check_fairness(Fairness(ats_factory, services, transport == "tls", records))


@pytest.mark.manual(reason="a measurement with no bound; add -rP or -s to see its numbers")
@pytest.mark.parametrize("streams", MANY_STREAMS)
@pytest.mark.parametrize("transport", ("tls", "plain"))
def test_net_thread_fairness_many_streams(ats_factory: ATSFactory, services: ServiceFactory, transport: str, streams: int) -> None:
    """Measure probe latency while one HTTP/2 connection downloads on many streams under a 16 MiB connection window.

    restart_streams() refills the session's write buffer from every stream on each WRITE_READY, and WINDOW_UPDATE is a
    read, so one pass can write up to the connection window, beyond the fair bound. This prints each probe's baseline and
    loaded latencies, the pass size the code allows and the longest pass measured under the bulk load alone. Probes that
    take longer than INTERVAL_MS fall behind their schedule, so their latencies grow through the run. It checks only that
    every fetch hit the cache and every probe ran.

    :param ats_factory: Proxy factory.
    :param services: Origin and client factory.
    :param transport: tls for TLS on every connection, plain for HTTP/1.1 and prior-knowledge h2c.
    :param streams: Concurrent bulk streams on the HTTP/2 connection.
    """
    require_cpus()
    fair = Fairness(ats_factory, services, transport == "tls", {STAT_SYNC: STAT_SYNC_MS})
    config = fair.config
    assert config[STAT_SYNC] == STAT_SYNC_MS, config
    tunnel_bytes = config[FRAGMENT] + config[HTTP_WATER_MARK]
    h2_bytes = min(streams * tunnel_bytes, MANY_WINDOW) + config[H2_WATER_MARK] + FRAME
    options = ["--bulk-streams", str(streams), "--window", str(MANY_WINDOW), "--connection-window", str(MANY_WINDOW)]
    base, load, _ = measure(fair, options, tunnel_bytes + h2_bytes, read_longest_pass=True)
    for name in PROBES:
        probe_line(name, base, load, None)
    assert fair.ats.is_running, fair.ats.process_output
