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
"""Verify stek_share distributes TLS session-ticket keys across ATS nodes."""

from concurrent.futures import ThreadPoolExecutor
import ctypes
import errno
import os
from pathlib import Path
import platform
import re
import shlex
import signal
import socket
import subprocess
import sys
import time

import pytest

from tools.uranium.services import ATS, ATSFactory, Curl, OriginServer, ServiceFactory
from tools.uranium.services.service_utils import wait_for_file_lines

TEST_DIRECTORY = Path(__file__).parent

# tgkill syscall numbers by machine, for glibc before 2.30, which has no tgkill wrapper.
SYS_TGKILL = {"x86_64": 234, "aarch64": 131}

STEK_SHARE_CIPHER_SUITE = (
    "ECDHE-ECDSA-AES256-GCM-SHA384:ECDHE-RSA-AES256-GCM-SHA384:"
    "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256:"
    "DHE-RSA-AES256-GCM-SHA384:DHE-DSS-AES256-GCM-SHA384:"
    "DHE-RSA-AES128-GCM-SHA256:DHE-DSS-AES128-GCM-SHA256:"
    "ECDHE-ECDSA-AES256-SHA384:ECDHE-RSA-AES256-SHA384:"
    "ECDHE-ECDSA-AES256-SHA:ECDHE-RSA-AES256-SHA:"
    "ECDHE-ECDSA-AES128-SHA256:ECDHE-RSA-AES128-SHA256:"
    "ECDHE-ECDSA-AES128-SHA:ECDHE-RSA-AES128-SHA:"
    "DHE-RSA-AES256-SHA256:DHE-DSS-AES256-SHA256:"
    "DHE-RSA-AES128-SHA256:DHE-DSS-AES128-SHA256:"
    "DHE-RSA-AES256-SHA:DHE-DSS-AES256-SHA:"
    "DHE-RSA-AES128-SHA:DHE-DSS-AES128-SHA:"
    "!aNULL:!eNULL:!EXPORT:!DES:!RC4:!MD5:!PSK:!aECDH:"
    "!EDH-DSS-DES-CBC3-SHA:!EDH-RSA-DES-CBC3-SHA:!KRB5-DES-CBC3-SHA"
)
STEK_SHARE__FOLLOWER_STEK = re.compile(
    r"Received new STEK: ([0-9A-F]+).*?Update SSL Ticket Key succeeded\.",
    re.DOTALL,
)

STEK_SHARE__LEADER_STEK = re.compile(r"Using (?:initial|new) STEK: ([0-9A-F]+)")

STEK_SHARE__UPDATER_STOPPED = "Stopping STEK updater thread"

STEK_SHARE__SHUTDOWN_HOOK = "Shutting down: stopping the STEK updater and Raft."

STEK_SHARE__SKIPPED_STARTUP = "Shutdown began during plugin init, not starting Raft."

STEK_SHARE__RELOADING = "Reloading configurations..."

STEK_SHARE__UPDATER_STARTED = "Starting STEK updater thread"

STEK_SHARE__STARTUP_FAILURE = re.compile(
    r"Config load failed|Raft initialization failed|Failed to create the STEK updater thread|Must specify|"
    r"Cannot load|Wrong server|Unknown error while loading"
)


def configure_origin(services: ServiceFactory) -> OriginServer:
    """Create the HTTP origin behind every TLS node.

    :param services: Factory owning support services and their cleanup.
    """

    origin = services.origin("origin")
    origin.add_response(
        {"headers": "GET / HTTP/1.1\r\nHost: www.example.com\r\nConnection: close\r\n\r\n"},
        {"headers": "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n", "body": "curl test"},
    )
    return origin


def server_list(*, _cluster_ports: list[int]) -> str:
    """Render the five dynamically allocated cluster endpoints.

    :param _cluster_ports: Test-local cluster ports configured by the test.
    """

    lines = []
    for server_id, port in enumerate(_cluster_ports, start=1):
        lines.extend(
            (
                f"- server_id: {server_id}",
                "  address: 127.0.0.1",
                f"  port: {port}",
            )
        )
    return "\n".join(lines) + "\n"


def plugin_config(ats: ATS, server_id: int, *, _cluster_ports: list[int]) -> str:
    """Render one node's Raft and certificate configuration.

    :param _cluster_ports: Test-local cluster ports configured by the test.
    :param ats: Traffic Server instance configured or queried by this step.
    :param server_id: Server id used by this test step.
    """

    return (
        "\n".join(
            (
                f"server_id: {server_id}",
                "address: 127.0.0.1",
                f"port: {_cluster_ports[server_id - 1]}",
                "asio_thread_pool_size: 4",
                "heart_beat_interval: 100",
                "election_timeout_lower_bound: 200",
                "election_timeout_upper_bound: 400",
                "reserved_log_items: 5",
                "snapshot_distance: 5",
                "client_req_timeout: 3000",
                "key_update_interval: 3600",
                f"server_list_file: {ats.config_directory / 'server_list.yaml'}",
                f"root_cert_file: {ats.ssl_directory / 'self_signed.crt'}",
                f"server_cert_file: {ats.ssl_directory / 'self_signed.crt'}",
                f"server_key_file: {ats.ssl_directory / 'self_signed.key'}",
                "cert_verify_str: /C=US/ST=IL/O=Yahoo/OU=Edge/CN=stek-share",
            )
        )
        + "\n"
    )


def configure_ats(
    ats_factory: ATSFactory,
    index: int,
    *,
    _cluster_ports: list[int],
    _origin: OriginServer,
    plugin_conf_path: Path | None = None,
    pass_plugin_conf: bool = True,
) -> ATS:
    """Configure one TLS endpoint and stek_share cluster member.

    :param _cluster_ports: Test-local cluster ports configured by the test.
    :param _origin: Test-local origin configured by the test.
    :param ats_factory: Factory for isolated Traffic Server instances.
    :param index: Index used by this test step.
    :param plugin_conf_path: Plugin configuration path to pass instead of the generated stek_share_conf.yaml.
        Requires pass_plugin_conf.
    :param pass_plugin_conf: Whether the plugin.config line passes a configuration path at all.
    """

    assert pass_plugin_conf or plugin_conf_path is None, "plugin_conf_path needs pass_plugin_conf"
    server_id = index + 1
    ats = ats_factory.create(f"ats-{server_id}", enable_tls=True)
    if not ats.plugin_exists("stek_share.so"):
        pytest.skip("stek_share.so is not installed")
    ats.copy_to_ssl(
        TEST_DIRECTORY / "ssl" / "self_signed.crt",
        TEST_DIRECTORY / "ssl" / "self_signed.key",
    )
    ats.set_ssl_multicert_yaml(
        {
            "ssl_multicert": [
                {
                    "dest_ip": "*",
                    "ssl_cert_name": "self_signed.crt",
                    "ssl_key_name": "self_signed.key",
                }
            ]
        }
    )
    ats.write_config_file("server_list.yaml", server_list(_cluster_ports=_cluster_ports))
    ats.write_config_file("stek_share_conf.yaml", plugin_config(ats, server_id, _cluster_ports=_cluster_ports))
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "stek_share",
            "proxy.config.exec_thread.autoconfig.enabled": 0,
            "proxy.config.exec_thread.limit": 4,
            "proxy.config.ssl.server.cert.path": str(ats.ssl_directory),
            "proxy.config.ssl.server.private_key.path": str(ats.ssl_directory),
            "proxy.config.ssl.server.session_ticket.enable": 1,
            "proxy.config.ssl.server.cipher_suite": STEK_SHARE_CIPHER_SUITE,
        }
    )
    if pass_plugin_conf:
        ats.plugin_config.add_line(f"stek_share.so {plugin_conf_path or ats.config_directory / 'stek_share_conf.yaml'}")
    else:
        ats.plugin_config.add_line("stek_share.so")
    ats.remap_config.add_line(f"map / http://127.0.0.1:{_origin.port}")
    return ats


def active_stek(content: str) -> str | None:
    """Return the latest cluster key that a node has activated.

    :param content: Complete stek_share diagnostic output for one node.
    """

    events = [(match.start(), match.group(1)) for match in STEK_SHARE__LEADER_STEK.finditer(content)]
    events.extend((match.start(), match.group(1)) for match in STEK_SHARE__FOLLOWER_STEK.finditer(content))
    return max(events)[1] if events else None


def wait_for_cluster(timeout: float = 30, *, _ats_nodes: list[ATS]) -> None:
    """Wait until every node has activated the same shared key.

    :param timeout: Maximum number of seconds to wait for cluster convergence.

    :param _ats_nodes: Test-local ats nodes configured by the test.
    """

    deadline = time.monotonic() + timeout
    observed: dict[str, str | None] = {}
    while time.monotonic() < deadline:
        for ats in _ats_nodes:
            content = ats.traffic_out.read_text(errors="replace") if ats.traffic_out.exists() else ""
            observed[ats.name] = active_stek(content)
        active_keys = list(observed.values())
        if all(active_keys) and len(set(active_keys)) == 1:
            return
        time.sleep(0.1)
    raise AssertionError(f"STEK cluster did not converge within {timeout} seconds: {observed}")


def verify_basic_request(*, _ats_nodes: list[ATS], _curl: Curl) -> None:
    """Confirm the first TLS endpoint still proxies ordinary requests.

    :param _ats_nodes: Test-local ats nodes configured by the test.
    :param _curl: Test-local curl configured by the test.
    """

    ats = _ats_nodes[0]
    # TLS cannot use the clear-text Unix socket listener, so this request uses TCP in every mode.
    result = _curl.run(
        (f"--insecure --silent --show-error --header 'Host: www.example.com' 'https://127.0.0.1:{ats.https_port}/'"),
    )
    assert result.returncode == 0, result.output
    assert "curl test" in result.stdout


def openssl_handshake(ats: ATS, *, save: bool, _session_file: Path) -> str:
    """Create or resume a TLS 1.2 session and return OpenSSL diagnostics.

    :param _session_file: Test-local session file configured by the test.
    :param ats: Traffic Server instance configured or queried by this step.
    :param save: Save used by this test step.
    """

    session_option = "-sess_out" if save else "-sess_in"
    request = "GET / HTTP/1.1\\r\\nHost: www.example.com\\r\\nConnection: close\\r\\n\\r\\n"
    command = (
        f"printf '{request}' | openssl s_client -tls1_2 -connect 127.0.0.1:{ats.https_port} "
        f"{session_option} {shlex.quote(str(_session_file))}"
    )
    result = ats.run_shell(command)
    assert result.returncode == 0, result.output
    return result.output


def verify_shared_ticket(*, _ats_nodes: list[ATS], _session_file: Path) -> None:
    """Resume the first node's ticket locally and across all four peers.

    :param _ats_nodes: Test-local ats nodes configured by the test.
    :param _session_file: Test-local session file configured by the test.
    """

    outputs = [openssl_handshake(_ats_nodes[0], save=True, _session_file=_session_file)]
    outputs.append(openssl_handshake(_ats_nodes[0], save=False, _session_file=_session_file))
    outputs.extend(openssl_handshake(ats, save=False, _session_file=_session_file) for ats in _ats_nodes[1:])
    session_ids = re.findall(r"Session-ID: ([0-9A-F]+)", "\n".join(outputs))
    assert session_ids, "OpenSSL did not report a TLS session ID"
    assert len(set(session_ids)) == 1, f"session IDs were not shared: {session_ids}"


def verify_clean_shutdown(*, _ats_nodes: list[ATS]) -> None:
    """Stop every node and confirm each exits cleanly and logs that its STEK updater stopped.

    The updater sleeps up to ten seconds between key checks. A shutdown that
    does not wait for it exits without the updater's stop message, and the
    wait timeout matches that sleep, so a shutdown that does not wake it
    tends to time out.

    :param _ats_nodes: Test-local ats nodes configured by the test.
    """

    for ats in _ats_nodes:
        ats.send_signal(signal.SIGTERM)
    for ats in _ats_nodes:
        ats.wait(timeout=10)
    missing = [ats.name for ats in _ats_nodes if STEK_SHARE__UPDATER_STOPPED not in ats.traffic_out.read_text(errors="replace")]
    assert not missing, f"exited before the STEK updater thread stopped: {missing}"


def test_stek_share(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """All stek_share peers resume the same TLS session ticket, then exit cleanly.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Transport-aware curl command runner.
    """
    _origin = configure_origin(services)
    _cluster_ports = [services.allocate_port() for _index in range(5)]
    _ats_nodes = [configure_ats(ats_factory, index, _cluster_ports=_cluster_ports, _origin=_origin) for index in range(5)]
    _session_file = ats_factory.run_directory / "stek-session.pem"

    _origin.start()
    for ats in _ats_nodes:
        ats.start()
    wait_for_cluster(_ats_nodes=_ats_nodes)
    verify_basic_request(_ats_nodes=_ats_nodes, _curl=curl)
    verify_shared_ticket(_ats_nodes=_ats_nodes, _session_file=_session_file)
    verify_clean_shutdown(_ats_nodes=_ats_nodes)


def traffic_server_pid(ats: ATS, timeout: float) -> int:
    """Find the traffic_server process that writes this instance's traffic.out.

    :param ats: Traffic Server instance being started.
    :param timeout: Maximum number of seconds to wait.
    """

    marker = str(ats.traffic_out).encode()
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        for entry in Path("/proc").iterdir():
            if not entry.name.isdigit():
                continue
            try:
                arguments = (entry / "cmdline").read_bytes().split(b"\0")
            except OSError:
                continue
            if arguments and arguments[0].endswith(b"traffic_server") and marker in arguments:
                return int(entry.name)
        time.sleep(0.05)
    raise AssertionError(f"traffic_server for {ats.name} did not start within {timeout} seconds")


def send_sigterm_to_event_thread(pid: int) -> None:
    """Deliver SIGTERM to one of Traffic Server's event threads.

    A process-directed signal usually lands on the main thread, which is blocked
    opening or reading the plugin configuration FIFO. ATS installs its handler
    without SA_RESTART, so that open or read would fail with EINTR. An event
    thread takes the signal just as well and leaves the main thread alone.

    :param pid: Traffic Server process id.
    """

    threads = []
    for task in (Path("/proc") / str(pid) / "task").iterdir():
        if task.name != str(pid):
            threads.append(((task / "comm").read_text().strip(), int(task.name)))
    event_threads = [tid for name, tid in threads if name.startswith("[ET_NET")]
    assert event_threads, f"no event thread found among {threads}"
    libc = ctypes.CDLL(None, use_errno=True)
    if hasattr(libc, "tgkill"):
        result = libc.tgkill(pid, event_threads[0], signal.SIGTERM)
    else:
        result = libc.syscall(SYS_TGKILL[platform.machine()], pid, event_threads[0], signal.SIGTERM)
    if result != 0:
        raise OSError(ctypes.get_errno(), "tgkill failed")


def suppress_unstarted_acceptor_leaks(ats: ATS, path: Path) -> None:
    """Let LeakSanitizer ignore the HTTP acceptors of a server stopped during startup.

    Traffic Server builds its HTTP acceptors after plugin init and before the
    proxy starts, and a server shut down during plugin init exits before it
    frees them, whatever the plugin does. Any suppressions already in LSAN_OPTIONS are kept.

    :param ats: Traffic Server instance to configure.
    :param path: Suppression file to write.
    """

    options = []
    rules = ["leak:MakeHttpProxyAcceptor"]
    for option in os.environ.get("LSAN_OPTIONS", "").split(":"):
        if option.startswith("suppressions="):
            existing = Path(option.split("=", 1)[1])
            if existing.is_file():
                rules.extend(existing.read_text().splitlines())
        elif option:
            options.append(option)
    path.write_text("\n".join(rules) + "\n")
    ats.set_environment("LSAN_OPTIONS", ":".join([*options, f"suppressions={path}"]))


def test_stek_share_shutdown_during_init(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """A shutdown that runs while stek_share is still initializing leaves no raft server behind.

    The plugin reads its configuration from a FIFO, which holds TSPluginInit()
    after it registers the shutdown hook. SIGTERM then runs that hook before
    the configuration arrives, so the plugin must not start raft afterwards:
    nothing would ever stop it.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """

    if not sys.platform.startswith("linux"):
        pytest.skip("Driving startup needs Linux /proc, tgkill and FIFOs")
    if not hasattr(ctypes.CDLL(None), "tgkill") and platform.machine() not in SYS_TGKILL:
        pytest.skip(f"No tgkill wrapper in libc and no known tgkill syscall number for {platform.machine()}")
    _origin = configure_origin(services)
    _cluster_ports = [services.allocate_port() for _index in range(5)]
    fifo_path = ats_factory.run_directory / "stek_share_conf.fifo"
    os.mkfifo(fifo_path, 0o666)
    os.chmod(fifo_path, 0o666)
    ats = configure_ats(ats_factory, 0, _cluster_ports=_cluster_ports, _origin=_origin, plugin_conf_path=fifo_path)
    ats.records.update({"proxy.config.diags.debug.tags": "stek_share|server"})
    ats.expect_start_failure("received exit signal", return_code=0)
    suppress_unstarted_acceptor_leaks(ats, ats_factory.run_directory / "lsan-unstarted-acceptors.supp")
    conf_text = plugin_config(ats, 1, _cluster_ports=_cluster_ports)

    def drive_startup() -> None:
        pid = traffic_server_pid(ats, timeout=30)
        # Opening the write end without blocking succeeds only once the plugin is blocked opening the read end, so the
        # shutdown hook is registered by then.
        deadline = time.monotonic() + 30
        while True:
            try:
                fifo = os.open(fifo_path, os.O_WRONLY | os.O_NONBLOCK)
                break
            except OSError as error:
                if error.errno != errno.ENXIO or time.monotonic() > deadline:
                    raise
                time.sleep(0.05)
        try:
            send_sigterm_to_event_thread(pid)
            wait_for_file_lines(ats.traffic_out, re.escape(STEK_SHARE__SHUTDOWN_HOOK), 1, timeout=10)
            os.write(fifo, conf_text.encode())
        finally:
            os.close(fifo)

    with ThreadPoolExecutor(max_workers=1) as pool:
        driver = pool.submit(drive_startup)
        try:
            ats.start()
        finally:
            # A failure here explains a start() failure, so it takes precedence.
            driver.result(timeout=60)

    content = ats.traffic_out.read_text(errors="replace")
    if ats.diags_log != ats.traffic_out and ats.diags_log.exists():
        content += ats.diags_log.read_text(errors="replace")
    assert "Server ID:" not in content, "stek_share started raft after the shutdown hook had run"
    assert STEK_SHARE__SKIPPED_STARTUP in content, "stek_share did not report skipping raft startup"
    failures = STEK_SHARE__STARTUP_FAILURE.findall(content)
    assert not failures, f"stek_share failed before it could decide whether to start raft: {failures}"


def test_stek_share_loaded_twice(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """A second plugin.config entry for stek_share is ignored, and the first still works and shuts down cleanly.

    The loader warns about the duplicate and runs TSPluginInit() again in the
    same image. A second run would take the shared raft launcher and state
    from the running server and add a second shutdown and message hook. The
    duplicate names a config that does not exist, so a second run that reads
    its arguments fails with a config error.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """

    _origin = configure_origin(services)
    # One member, so the node elects itself leader and activates a key on its own.
    _cluster_ports = [services.allocate_port()]
    ats = configure_ats(ats_factory, 0, _cluster_ports=_cluster_ports, _origin=_origin)
    conf_path = ats.config_directory / "stek_share_conf.yaml"
    duplicate_conf_path = ats.config_directory / "stek_share_duplicate_conf.yaml"
    ats.plugin_config.add_line(f"stek_share.so {duplicate_conf_path}")
    ignored = (
        f"Only the first plugin entry (config '{conf_path}') is used; "
        f"ignoring the duplicate entry with config '{duplicate_conf_path}'."
    )
    ats.allow_errors(re.escape(ignored))

    _origin.start()
    ats.start()
    # Checked before waiting for a key, so a second run that reads the duplicate's config fails here, not on a timeout.
    # Both entries finish loading with or without the guard, so wait until diags.log shows that.
    wait_for_file_lines(ats.diags_log, r"plugin '.*stek_share\.so' finished loading", 2, timeout=30)
    logs = read_stek_logs(ats)
    failures = [failure for text in logs for failure in STEK_SHARE__STARTUP_FAILURE.findall(text)]
    assert not failures, f"stek_share failed to start: {failures}"
    assert most_in_one_log(logs, "multiple loading of plugin") == 1, "the loader did not load stek_share a second time"
    assert most_in_one_log(logs, ignored) == 1, "the duplicate entry was not ignored"

    wait_for_cluster(_ats_nodes=[ats])
    logs = stop_and_check_one_updater(ats)
    assert most_in_one_log(logs, "Server ID:") == 1, "stek_share did not start raft exactly once"


def read_stek_logs(ats: ATS) -> list[str]:
    """Return the text of traffic.out and diags.log, once each if they are the same file.

    :param ats: Traffic Server instance whose logs are read.
    """

    return [log.read_text(errors="replace") for log in dict.fromkeys((ats.traffic_out, ats.diags_log)) if log.exists()]


def most_in_one_log(logs: list[str], line: str) -> int:
    """Count a line in each log and return the largest count, since a message can be written to more than one log.

    :param logs: Log texts from read_stek_logs().
    :param line: Exact text to count.
    """

    return max((text.count(line) for text in logs), default=0)


def stop_and_check_one_updater(ats: ATS) -> list[str]:
    """Stop a node with SIGTERM, check that it exits cleanly and ran one updater and one shutdown hook, and return its logs.

    :param ats: Traffic Server instance to stop.
    """

    ats.send_signal(signal.SIGTERM)
    ats.wait(timeout=10)
    logs = read_stek_logs(ats)
    assert most_in_one_log(logs, STEK_SHARE__UPDATER_STARTED) == 1, "stek_share did not start exactly one updater"
    assert most_in_one_log(logs, STEK_SHARE__SHUTDOWN_HOOK) == 1, "stek_share did not run exactly one shutdown hook"
    assert most_in_one_log(logs, STEK_SHARE__UPDATER_STOPPED) == 1, "exited before the STEK updater thread stopped"
    return logs


def send_reload(ats: ATS) -> None:
    """Send stek_share a reload message and wait for traffic_ctl to finish delivering it.

    :param ats: Traffic Server instance to message.
    """

    result = ats.traffic_ctl("plugin", "msg", "stek_share", "reload", timeout=20)
    assert result.returncode == 0, result.output


def hold_port(port: int) -> socket.socket:
    """Listen on a TCP port on every IPv4 address, so a raft server cannot bind it.

    :param port: Port to hold.
    """

    holder = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    holder.bind(("0.0.0.0", port))
    holder.listen()
    return holder


def test_stek_share_reload_after_failed_start(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """A node whose raft server could not start recovers through a reload, and a failing reload does not crash it.

    The raft port is held when Traffic Server starts, so startup cannot start
    raft and backs up no config. A reload while the port is still held fails
    again and has no earlier config to go back to. Once the port is free, a
    reload starts raft and the STEK updater, and the node activates a key.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """

    _origin = configure_origin(services)
    # One member, so the node elects itself leader and activates a key on its own.
    _cluster_ports = [services.allocate_port()]
    ats = configure_ats(ats_factory, 0, _cluster_ports=_cluster_ports, _origin=_origin)
    no_earlier_config = "Raft initialization failed with new config, and no earlier config started Raft."
    ats.allow_errors(re.escape("[stek_share] Raft initialization failed."))
    ats.allow_errors(re.escape(no_earlier_config))

    holder = hold_port(_cluster_ports[0])
    try:
        _origin.start()
        ats.start()
        wait_for_file_lines(ats.diags_log, re.escape("[stek_share] Raft initialization failed."), 1, timeout=30)
        send_reload(ats)
        wait_for_file_lines(ats.diags_log, re.escape(no_earlier_config), 1, timeout=10)
    finally:
        holder.close()

    send_reload(ats)
    wait_for_cluster(_ats_nodes=[ats])
    logs = stop_and_check_one_updater(ats)
    assert most_in_one_log(logs, "Server ID:") == 1, "stek_share did not start raft exactly once"
    # stop_and_check_one_updater() counted one start line; it must come after the second reload, the one that started raft.
    # A thread started earlier logs that line first thing, long before the second reload is sent.
    traffic = ats.traffic_out.read_text(errors="replace")
    reloads = [match.start() for match in re.finditer(re.escape(STEK_SHARE__RELOADING), traffic)]
    assert len(reloads) == 2, f"expected two reloads in traffic.out, found {len(reloads)}"
    assert traffic.find(STEK_SHARE__UPDATER_STARTED) > reloads[1], "the updater started before the reload that started raft"
    # A reload marks the updater's loop for restart; a new updater must not inherit that and replace its first key.
    assert most_in_one_log(logs, "Generating initial STEK...") == 1, "the new updater replaced its initial key at once"


def test_stek_share_duplicate_after_missing_config(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """A duplicate entry is ignored even when the first stek_share entry named no config.

    The first entry fails with no config to read. The second names a valid
    one, but only the first entry is used, so raft and the updater never
    start, and the error names the first entry's config as none.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """

    _origin = configure_origin(services)
    _cluster_ports = [services.allocate_port()]
    ats = configure_ats(ats_factory, 0, _cluster_ports=_cluster_ports, _origin=_origin, pass_plugin_conf=False)
    conf_path = ats.config_directory / "stek_share_conf.yaml"
    ats.plugin_config.add_line(f"stek_share.so {conf_path}")
    ignored = f"Only the first plugin entry (config 'none') is used; ignoring the duplicate entry with config '{conf_path}'."
    ats.allow_errors(re.escape("[stek_share] Must specify config file."))
    ats.allow_errors(re.escape(ignored))

    _origin.start()
    ats.start()
    wait_for_file_lines(ats.diags_log, r"plugin '.*stek_share\.so' finished loading", 2, timeout=30)
    ats.send_signal(signal.SIGTERM)
    ats.wait(timeout=10)

    logs = read_stek_logs(ats)
    assert most_in_one_log(logs, "Must specify config file.") == 1, "the first entry did not fail on its missing config"
    assert most_in_one_log(logs, ignored) == 1, "the duplicate entry was not ignored"
    assert most_in_one_log(logs, "Server ID:") == 0, "stek_share started raft from the ignored entry"
    assert most_in_one_log(logs, STEK_SHARE__UPDATER_STARTED) == 0, "stek_share started an updater from the ignored entry"
    assert most_in_one_log(logs, STEK_SHARE__SHUTDOWN_HOOK) == 1, "stek_share did not run exactly one shutdown hook"


def test_stek_share_reload_during_init(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """A reload sent while stek_share is still initializing does not reach it, and one sent afterwards does.

    The plugin adds its message hook at the end of TSPluginInit(). The JSON-RPC
    server is already up, so a reload can arrive while init is held reading
    its config from a FIFO. That reload must not run: it would start a raft
    server that startup then replaces without stopping. A reload that did
    reach the plugin would block reading the same FIFO, which the test only
    writes after the reload returns, so it shows up as a reload that times
    out. This pins the hook after the config load, not the narrower window
    between the config load and the startup lock.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """

    if not sys.platform.startswith("linux"):
        pytest.skip("Holding plugin init on a FIFO needs Linux FIFO semantics")
    _origin = configure_origin(services)
    _cluster_ports = [services.allocate_port()]
    fifo_path = ats_factory.run_directory / "stek_share_conf.fifo"
    os.mkfifo(fifo_path, 0o666)
    os.chmod(fifo_path, 0o666)
    ats = configure_ats(ats_factory, 0, _cluster_ports=_cluster_ports, _origin=_origin, plugin_conf_path=fifo_path)
    conf_text = plugin_config(ats, 1, _cluster_ports=_cluster_ports)

    def drive_startup() -> None:
        # Opening the write end without blocking succeeds only once the plugin is blocked opening the read end.
        deadline = time.monotonic() + 30
        while True:
            try:
                fifo = os.open(fifo_path, os.O_WRONLY | os.O_NONBLOCK)
                break
            except OSError as error:
                if error.errno != errno.ENXIO or time.monotonic() > deadline:
                    raise
                time.sleep(0.05)
        try:
            try:
                send_reload(ats)
            except subprocess.TimeoutExpired:
                raise AssertionError("a reload sent during plugin init reached stek_share and blocked reading the config FIFO")
            os.write(fifo, conf_text.encode())
        finally:
            os.close(fifo)

    with ThreadPoolExecutor(max_workers=1) as pool:
        driver = pool.submit(drive_startup)
        try:
            _origin.start()
            ats.start()
        finally:
            # A failure here explains a start() failure, so it takes precedence.
            driver.result(timeout=60)

    # Later reloads read the config again, so replace the FIFO with a regular file.
    regular_conf = ats_factory.run_directory / "stek_share_conf.regular"
    regular_conf.write_text(conf_text)
    os.replace(regular_conf, fifo_path)
    wait_for_cluster(_ats_nodes=[ats])
    logs = read_stek_logs(ats)
    assert most_in_one_log(logs, STEK_SHARE__RELOADING) == 0, "a reload sent during plugin init reached stek_share"
    assert most_in_one_log(logs, "Server ID:") == 1, "stek_share did not start raft exactly once"

    send_reload(ats)
    wait_for_file_lines(ats.traffic_out, re.escape(STEK_SHARE__RELOADING), 1, timeout=10)
    logs = stop_and_check_one_updater(ats)
    assert most_in_one_log(logs, "Server ID:") == 2, "the reload after startup did not restart raft"


def test_stek_share_reload_falls_back_to_old_config(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """A reload whose new config cannot start raft goes back to the running config.

    The new config names a raft port that another socket holds, so its raft
    server cannot start. The plugin must restart raft on the running config's
    endpoint, log that endpoint, and keep its one updater.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """

    _origin = configure_origin(services)
    _cluster_ports = [services.allocate_port()]
    ats = configure_ats(ats_factory, 0, _cluster_ports=_cluster_ports, _origin=_origin)
    retrying = "Raft initialization failed with new config, retrying with old config."
    ats.allow_errors(re.escape(retrying))

    _origin.start()
    ats.start()
    wait_for_cluster(_ats_nodes=[ats])
    held_port = services.allocate_port()
    holder = hold_port(held_port)
    try:
        conf_path = ats.config_directory / "stek_share_conf.yaml"
        conf_path.write_text(plugin_config(ats, 1, _cluster_ports=[held_port]))
        send_reload(ats)
        wait_for_file_lines(ats.diags_log, re.escape(retrying), 1, timeout=10)
    finally:
        holder.close()
    # The restarted updater loop makes and shares a fresh initial key once raft is back.
    wait_for_file_lines(ats.traffic_out, r"Using initial STEK", 2, timeout=30)

    logs = stop_and_check_one_updater(ats)
    # Each endpoint line ends at the port, so the newline keeps one port from matching another that it prefixes.
    running = f"Server ID: 1, Endpoint: 127.0.0.1:{_cluster_ports[0]}\n"
    assert most_in_one_log(logs, running) == 2, "stek_share did not restart raft with the old config"
    assert most_in_one_log(logs, f"Endpoint: 127.0.0.1:{held_port}\n") == 0, "stek_share logged the failed config as running"
    assert most_in_one_log(logs, retrying) == 1, "stek_share did not fall back to the old config exactly once"
    # One key at start and one after the reload restarts the key loop. If the updater never cleared config_reloading, its
    # loop would spin without sharing a key and the wait above would time out; this catches a loop restarted more than once.
    assert most_in_one_log(logs, "Generating initial STEK...") == 2, "the reload did not restart the key loop exactly once"


def test_stek_share_unexpected_msg_logged(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """A plugin message that is not a reload is logged with its text and does not reload.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """

    _origin = configure_origin(services)
    _cluster_ports = [services.allocate_port()]
    ats = configure_ats(ats_factory, 0, _cluster_ports=_cluster_ports, _origin=_origin)
    unexpected = "[stek_share] Unexpected msg bogus"
    ats.allow_errors(re.escape(unexpected))

    _origin.start()
    ats.start()
    wait_for_cluster(_ats_nodes=[ats])
    result = ats.traffic_ctl("plugin", "msg", "stek_share", "bogus", timeout=20)
    assert result.returncode == 0, result.output
    # The text catches padding printed in place of the message; the end-of-line anchor catches anything printed after it.
    wait_for_file_lines(ats.diags_log, re.escape(unexpected) + "$", 1, timeout=10)

    logs = stop_and_check_one_updater(ats)
    assert most_in_one_log(logs, STEK_SHARE__RELOADING) == 0, "a message that is not a reload reloaded stek_share"
