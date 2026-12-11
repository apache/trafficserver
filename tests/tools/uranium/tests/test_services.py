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
"""Unit tests for procedural Uranium service objects."""

from collections.abc import Callable, Iterator
from contextlib import contextmanager
from importlib import import_module
from pathlib import Path
import dataclasses
import json
import os
import subprocess
import socket
import errno
import sys
from typing import Any

import pytest

from tools.uranium import services as service_api
from tools.uranium.runtime import TestRuntime as UraniumRuntime
from tools.uranium.runtime import RuntimeConfigError
from tools.uranium.services.dns import MICRODNS_SOCKET_TYPES
from tools.uranium.config import ReplaySpec
from tools.uranium.process import ManagedProcess
from tools.uranium.services import (
    ATS,
    ATSFactory,
    Curl,
    DNSServer,
    ProceduralContext,
    ProcessService,
    ServiceFactory,
    VerifierServer,
)
from tools.uranium.replay import ReplayTest


class FakeRuntime:
    """Allocate deterministic ports without requiring an ATS installation."""

    def __init__(self, root: Path) -> None:
        self.repository_root = root
        self.features: dict[str, bool] = {}
        self._port = 12344

    def allocate_port(self, *_args: Any) -> int:
        self._port += 1
        return self._port

    def item_sandbox(self, *_args: Any) -> Path:
        return self.repository_root / "unused"


class FakeProcess:
    """Record native managed-process lifecycle calls."""

    def __init__(self) -> None:
        self.return_code: int | None = None
        self.was_stopped = False
        self.config: dict[str, Any] = {}

    def stop(self) -> None:
        self.was_stopped = True
        self.return_code = 0

    def output(self) -> str:
        """Return a diagnostic marker for exit-status tests."""

        return "captured process output"


def make_context(tmp_path: Path) -> ProceduralContext:
    """Create a native procedural context for service unit tests."""

    test_path = tmp_path / "test_example.py"
    test_path.touch()
    run_directory = tmp_path / "run"
    run_directory.mkdir()
    return ProceduralContext(FakeRuntime(tmp_path), "test_example", test_path, run_directory)  # type: ignore[arg-type]


def attach_process(ats: ATS) -> FakeProcess:
    """Replace ATS startup with a lifecycle-recording fake process."""

    process = FakeProcess()
    ats.log_directory.mkdir(parents=True, exist_ok=True)
    ats.diags_log.write_text("ATS initialized\n")

    def launch(config: dict[str, Any]) -> FakeProcess:
        """Record the staged configuration ATS would have materialized.

        :param config: Configuration in the ``urtest.ats`` schema.
        """

        process.config = config
        return process

    ats._launch = launch  # type: ignore[method-assign,assignment]
    return process


def test_cache_yaml_configuration_is_staged(tmp_path: Path) -> None:
    """Native tests preserve structured cache rules through startup.

    :param tmp_path: Temporary sandbox for the fake ATS instance.
    """

    ats = ATS(make_context(tmp_path))
    process = attach_process(ats)
    document = {"cache": [{"match": {"dest_domain": "example.com"}, "action": {"cache": "never"}}]}
    ats.set_cache_yaml(document)
    ats.start()
    assert process.config["cache_yaml"] == document


def test_services_facade_reexports_focused_implementations() -> None:
    """Keep the existing scenario import surface stable after the split."""

    implementations = {
        "ATS": "tools.uranium.services.ats",
        "ATSFactory": "tools.uranium.services.ats",
        "CommandResult": "tools.uranium.services.context",
        "ConfigFile": "tools.uranium.services.ats",
        "Curl": "tools.uranium.services.curl",
        "DNSServer": "tools.uranium.services.dns",
        "HttpBinServer": "tools.uranium.services.httpbin",
        "OriginServer": "tools.uranium.services.origin",
        "ProceduralContext": "tools.uranium.services.context",
        "ProcessService": "tools.uranium.services.process_service",
        "RecordsConfig": "tools.uranium.services.ats",
        "ServiceFactory": "tools.uranium.services.service_factory",
        "VerifierClient": "tools.uranium.services.verifier",
        "VerifierServer": "tools.uranium.services.verifier",
        "assert_matches_gold": "tools.uranium.assertions",
        "send_tcp": "tools.uranium.services.service_utils",
        "wait_for_file_lines": "tools.uranium.services.service_utils",
        "wait_for_metric": "tools.uranium.services.service_utils",
    }

    assert set(service_api.__all__) == set(implementations)
    for name, module_name in implementations.items():
        assert getattr(service_api, name) is getattr(import_module(module_name), name)


def test_procedural_sandbox_preserves_name_and_cleans_previous_run(tmp_path: Path) -> None:
    """Reuse the complete test name and discard stale artifacts on rerun.

    :param tmp_path: Temporary root used to construct a synthetic runtime.
    """

    runtime = UraniumRuntime(
        repository_root=tmp_path,
        build_root=tmp_path,
        ats_bin=tmp_path,
        verifier_bin=tmp_path,
        sandbox_root=tmp_path,
        layout={},
        features={},
    )
    sandbox = runtime.item_sandbox(
        "uranium_tests/cache/test_cache_shm_control_size_mismatch.py::test_cache_shm_control_size_mismatch"
    )
    assert sandbox.name == "test_cache_shm_control_size_mismatch"
    runtime.prepare_sandbox(sandbox)
    (sandbox / "previous-run.log").write_text("old output")
    unrelated = tmp_path / "another-test"
    unrelated.mkdir()
    runtime.prepare_sandbox(sandbox)
    assert list(sandbox.iterdir()) == []
    assert unrelated.is_dir()


def test_replay_sandbox_identifies_test_and_avoids_name_collisions(tmp_path: Path) -> None:
    """Put readable, unique replay directories directly below the root.

    :param tmp_path: Temporary repository root used by the synthetic runtime.
    """

    runtime = UraniumRuntime(
        repository_root=tmp_path,
        build_root=tmp_path,
        ats_bin=tmp_path,
        verifier_bin=tmp_path,
        sandbox_root=Path("/tmp/ats-urtest-12345678"),
        layout={},
        features={},
    )
    first = runtime.item_sandbox("uranium_tests/cache/cache.test.yaml::cache-default")
    second = runtime.item_sandbox("uranium_tests/cache/cache.test.yaml::cache-tls")

    assert first.parent == runtime.sandbox_root
    assert first.name == "cache-default"
    assert second.name == "cache-tls"
    assert first != second


def test_long_sandbox_uses_short_uds_path(tmp_path: Path) -> None:
    """Keep Unix listeners usable under full-length sandbox names.

    :param tmp_path: Temporary root for a deeply nested sandbox.
    """

    long_root = tmp_path / ("long-sandbox-name-" * 8)
    long_root.mkdir()
    ats = ATS(make_context(long_root))
    try:
        socket_path = Path(ats.uds_path)
        assert len(os.fsencode(socket_path)) < 104
        assert ats.uds_path == str(socket_path)
        assert socket_path.parent.is_dir()
    finally:
        ats.close()
    assert not socket_path.parent.exists()


def test_sandbox_names_preserve_parameter_ids() -> None:
    """Keep parameterized cases distinct without adding generated suffixes."""

    assert UraniumRuntime.sandbox_name("test_tls.py::test_timeout[get-handshake]") == "test_timeout[get-handshake]"
    assert UraniumRuntime.sandbox_name("test_tls.py::test_timeout[post-handshake]") == "test_timeout[post-handshake]"


def test_sandbox_rejects_overlong_filesystem_component(tmp_path: Path) -> None:
    """Reject unrepresentable labels instead of silently shortening them.

    :param tmp_path: Existing sandbox root on the test filesystem.
    """

    runtime = UraniumRuntime(tmp_path, tmp_path, tmp_path, tmp_path, tmp_path, {}, {})
    path = tmp_path / ("x" * (os.pathconf(tmp_path, "PC_NAME_MAX") + 1))
    with pytest.raises(RuntimeConfigError, match="filesystem component limit"):
        runtime.prepare_sandbox(path)


@pytest.mark.parametrize("content", [None, "", "garbage", "9999", "30000"])
def test_port_counter_rejects_missing_or_corrupt_state(tmp_path: Path, content: str | None) -> None:
    """Refuse to allocate when the session counter is missing, unparsable, or out of range.

    :param tmp_path: Isolated session root.
    :param content: Counter contents, or None to leave the file absent.
    """

    runtime = UraniumRuntime(tmp_path, tmp_path, tmp_path, tmp_path, tmp_path, {}, {})
    counter = tmp_path / ".port-counter"
    if content is not None:
        counter.write_text(content)
    with pytest.raises(RuntimeConfigError, match=str(counter)):
        runtime.allocate_port()


class FakeProbe:
    """Stand in for a port probe socket, so a synthetic probe test runs the same on a host without IPv6.

    On such a host socket(AF_INET6) fails before a bind replacement can run,
    so these tests replace socket construction as well as bind.
    """

    def __init__(self, bind: Callable[["FakeProbe", tuple[str, int]], None], family: int, socket_type: int) -> None:
        """Remember the probe's family and type, and how to bind it.

        :param bind: Called with the probe and the address on each bind.
        :param family: Address family the allocator asked for.
        :param socket_type: Socket kind the allocator asked for.
        """

        self.family = family
        self.type = socket_type
        self._bind = bind

    def __enter__(self) -> "FakeProbe":
        return self

    def __exit__(self, *_exc_info: object) -> None:
        pass

    def bind(self, address: tuple[str, int]) -> None:
        """Hand the bind to the test's replacement; nothing is bound.

        :param address: Requested loopback address and port.
        """

        self._bind(self, address)


ProbeBind = Callable[[FakeProbe, tuple[str, int]], None]


def fake_probe_sockets(monkeypatch: pytest.MonkeyPatch, bind: ProbeBind) -> None:
    """Make every socket.socket() call return a FakeProbe that binds through @a bind.

    :param monkeypatch: Replace socket construction for the rest of the test.
    :param bind: Called with the probe and the address on each bind.
    """

    def create(family: int = socket.AF_INET, socket_type: int = socket.SOCK_STREAM, *_args: Any) -> FakeProbe:
        """Build a fake probe instead of a real socket.

        :param family: Address family.
        :param socket_type: Socket kind.
        """

        return FakeProbe(bind, family, socket_type)

    monkeypatch.setattr(socket, "socket", create)


def test_port_counter_wraps_to_released_ports(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    """Reuse ports of finished tests instead of exhausting the range.

    :param tmp_path: Isolated session root.
    :param monkeypatch: Treat every probed port as free.
    """

    fake_probe_sockets(monkeypatch, lambda *_args: None)
    finished = UraniumRuntime(tmp_path, tmp_path, tmp_path, tmp_path, tmp_path, {}, {})
    running = UraniumRuntime(tmp_path, tmp_path, tmp_path, tmp_path, tmp_path, {}, {})
    (tmp_path / ".port-counter").write_text("29997")

    assert finished.allocate_port() == 29998
    finished.release_ports()
    assert running.allocate_port() == 29999
    assert running.allocate_port() == 10001
    (tmp_path / ".port-counter").write_text("29997")
    assert running.allocate_port() == 29998


def test_port_counter_never_reuses_held_ports(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    """Exhaust the range only when running tests hold every port.

    :param tmp_path: Isolated session root.
    :param monkeypatch: Treat every probed port as free.
    """

    fake_probe_sockets(monkeypatch, lambda *_args: None)
    runtime = UraniumRuntime(tmp_path, tmp_path, tmp_path, tmp_path, tmp_path, {}, {})
    counter = tmp_path / ".port-counter"
    counter.write_text("10000")
    (tmp_path / ".port-reservations").write_text("".join(f"{port}\n" for port in range(10001, 29999)))

    assert runtime.allocate_port() == 29999
    with pytest.raises(RuntimeConfigError, match="Exhausted") as exhausted:
        runtime.allocate_port()
    assert f"19999 are reserved by running tests and failed ones in {tmp_path / '.port-reservations'}" in str(exhausted.value)
    runtime.release_ports()
    assert runtime.allocate_port() == 29999


@pytest.mark.parametrize("error_number", [errno.EADDRINUSE, errno.EADDRNOTAVAIL, errno.ENOBUFS])
def test_port_probe_retries_only_occupied_ports(tmp_path: Path, monkeypatch: pytest.MonkeyPatch, error_number: int) -> None:
    """Report environmental errors instead of treating them as occupied ports.

    :param tmp_path: Isolated session root.
    :param monkeypatch: Replace socket binding with a deterministic failure.
    :param error_number: Operating-system error raised by the first bind.
    """

    runtime = UraniumRuntime(tmp_path, tmp_path, tmp_path, tmp_path, tmp_path, {}, {})
    (tmp_path / ".port-counter").write_text("10000")
    attempted = []

    def bind(probe: FakeProbe, address: tuple[str, int]) -> None:
        """Fail the initial probe.

        :param probe: Fake probe under test.
        :param address: Requested loopback address and port.
        """

        attempted.append(address)
        if len(attempted) == 1:
            raise OSError(error_number, os.strerror(error_number))

    fake_probe_sockets(monkeypatch, bind)
    if error_number == errno.EADDRINUSE:
        assert runtime.allocate_port() == 10002
    else:
        with pytest.raises(RuntimeConfigError, match="127.0.0.1:10001"):
            runtime.allocate_port()
        assert len(attempted) == 1


@pytest.mark.parametrize(
    "busy_type, expected",
    [
        (
            socket.SOCK_STREAM,
            [
                (socket.AF_INET, socket.SOCK_DGRAM, 10001),
                (socket.AF_INET6, socket.SOCK_DGRAM, 10001),
                (socket.AF_INET, socket.SOCK_STREAM, 10001),
                (socket.AF_INET, socket.SOCK_DGRAM, 10002),
                (socket.AF_INET6, socket.SOCK_DGRAM, 10002),
                (socket.AF_INET, socket.SOCK_STREAM, 10002),
                (socket.AF_INET6, socket.SOCK_STREAM, 10002),
            ],
        ),
        (
            socket.SOCK_DGRAM,
            [
                (socket.AF_INET, socket.SOCK_DGRAM, 10001),
                (socket.AF_INET, socket.SOCK_DGRAM, 10002),
                (socket.AF_INET6, socket.SOCK_DGRAM, 10002),
                (socket.AF_INET, socket.SOCK_STREAM, 10002),
                (socket.AF_INET6, socket.SOCK_STREAM, 10002),
            ],
        ),
    ],
    ids=["tcp-busy", "udp-busy"],
)
def test_port_counter_probes_every_requested_socket_type(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, busy_type: int, expected: list[tuple[int, int, int]]
) -> None:
    """Hand out a port only when it is free for every socket type the caller will bind.

    Each type is probed on IPv4 and then IPv6. A port busy on the first type
    gets no probe on the second.

    :param tmp_path: Isolated session root.
    :param monkeypatch: Replace socket binding so 10001 reads as occupied on one type.
    :param busy_type: Socket type on which 10001 is occupied.
    :param expected: Probes in the order they must happen.
    """

    runtime = make_runtime(tmp_path)
    attempted = []

    def bind(probe: FakeProbe, address: tuple[str, int]) -> None:
        """Report 10001 as already in use on the busy type.

        :param probe: Fake probe under test.
        :param address: Requested loopback address and port.
        """

        attempted.append((probe.family, probe.type, address[1]))
        if probe.type == busy_type and address[1] == 10001:
            raise OSError(errno.EADDRINUSE, os.strerror(errno.EADDRINUSE))

    fake_probe_sockets(monkeypatch, bind)
    assert runtime.allocate_port(socket.SOCK_DGRAM, socket.SOCK_STREAM) == 10002
    assert attempted == expected


def test_port_probe_reports_an_error_on_the_second_socket_type(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    """Raise a TCP probe error after a good UDP probe instead of treating the port as busy.

    :param tmp_path: Isolated session root.
    :param monkeypatch: Replace socket binding so UDP binds succeed and TCP binds are refused.
    """

    runtime = make_runtime(tmp_path)
    attempted = []

    def bind(probe: FakeProbe, address: tuple[str, int]) -> None:
        """Refuse every TCP bind with an error that does not mean the port is in use.

        :param probe: Fake probe under test.
        :param address: Requested loopback address and port.
        """

        attempted.append((probe.family, probe.type, address[1]))
        if probe.type == socket.SOCK_STREAM:
            raise OSError(errno.EACCES, os.strerror(errno.EACCES))

    fake_probe_sockets(monkeypatch, bind)
    with pytest.raises(RuntimeConfigError, match="TCP port probe for 127.0.0.1:10001 failed"):
        runtime.allocate_port(socket.SOCK_DGRAM, socket.SOCK_STREAM)
    assert attempted == [
        (socket.AF_INET, socket.SOCK_DGRAM, 10001),
        (socket.AF_INET6, socket.SOCK_DGRAM, 10001),
        (socket.AF_INET, socket.SOCK_STREAM, 10001),
    ]


def test_port_counter_probes_tcp_by_default(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    """Probe TCP only when the caller names no socket type.

    :param tmp_path: Isolated session root.
    :param monkeypatch: Record every bind.
    """

    runtime = make_runtime(tmp_path)
    attempted = []
    fake_probe_sockets(monkeypatch, lambda probe, address: attempted.append((probe.family, probe.type, address[1])))
    assert runtime.allocate_port() == 10001
    assert attempted == [(socket.AF_INET, socket.SOCK_STREAM, 10001), (socket.AF_INET6, socket.SOCK_STREAM, 10001)]


def refuse_ipv6_binds(error_number: int) -> ProbeBind:
    """Return a bind that accepts every IPv4 bind and fails every IPv6 bind with @a error_number.

    :param error_number: Operating-system error raised by each IPv6 bind.
    """

    def bind(probe: FakeProbe, address: tuple[str, int]) -> None:
        """Accept IPv4 and refuse IPv6.

        :param probe: Fake probe under test.
        :param address: Requested loopback address and port.
        """

        if probe.family == socket.AF_INET6:
            raise OSError(error_number, os.strerror(error_number))

    return bind


@pytest.mark.parametrize("busy_type", [socket.SOCK_DGRAM, socket.SOCK_STREAM], ids=["udp", "tcp"])
def test_port_probe_skips_a_port_busy_only_on_ipv6_loopback(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, busy_type: int
) -> None:
    """Skip a port whose ::1 bind reports it in use, even when 127.0.0.1 is free.

    test_port_counter_skips_a_port_held_only_on_ipv6 checks this with a real
    listener, but it skips on a host without IPv6.

    :param tmp_path: Isolated session root.
    :param monkeypatch: Make 10001 busy on ::1 only.
    :param busy_type: Socket type 10001 is busy for on ::1.
    """

    runtime = make_runtime(tmp_path)

    def bind(probe: FakeProbe, address: tuple[str, int]) -> None:
        """Report 10001 as in use on ::1 for the busy type only.

        :param probe: Fake probe under test.
        :param address: Requested loopback address and port.
        """

        if probe.family == socket.AF_INET6 and probe.type == busy_type and address[1] == 10001:
            raise OSError(errno.EADDRINUSE, os.strerror(errno.EADDRINUSE))

    fake_probe_sockets(monkeypatch, bind)
    assert runtime.allocate_port(*MICRODNS_SOCKET_TYPES) == 10002


@pytest.mark.parametrize("error_number", [errno.EADDRNOTAVAIL, errno.EAFNOSUPPORT], ids=["EADDRNOTAVAIL", "EAFNOSUPPORT"])
def test_port_probe_treats_a_host_without_ipv6_loopback_as_free(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, error_number: int
) -> None:
    """Allocate on a host whose ::1 bind fails the way it does when the host has no IPv6.

    :param tmp_path: Isolated session root.
    :param monkeypatch: Fail every IPv6 bind the way a host without IPv6 does.
    :param error_number: Operating-system error raised by the IPv6 bind.
    """

    runtime = make_runtime(tmp_path)
    fake_probe_sockets(monkeypatch, refuse_ipv6_binds(error_number))
    assert runtime.allocate_port(*MICRODNS_SOCKET_TYPES) == 10001


def test_port_probe_treats_a_host_that_cannot_create_ipv6_sockets_as_free(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    """Allocate on a host booted without IPv6, where socket(AF_INET6) itself fails.

    :param tmp_path: Isolated session root.
    :param monkeypatch: Refuse to create IPv6 sockets and fake the IPv4 ones.
    """

    runtime = make_runtime(tmp_path)
    attempted = []

    def create(family: int = socket.AF_INET, socket_type: int = socket.SOCK_STREAM, *_args: Any) -> FakeProbe:
        """Fail IPv6 sockets with EAFNOSUPPORT, as a kernel without IPv6 does.

        :param family: Address family.
        :param socket_type: Socket kind.
        """

        if family == socket.AF_INET6:
            raise OSError(errno.EAFNOSUPPORT, os.strerror(errno.EAFNOSUPPORT))
        return FakeProbe(lambda probe, address: attempted.append((probe.family, probe.type, address[1])), family, socket_type)

    monkeypatch.setattr(socket, "socket", create)
    assert runtime.allocate_port(*MICRODNS_SOCKET_TYPES) == 10001
    assert attempted == [(socket.AF_INET, socket.SOCK_DGRAM, 10001), (socket.AF_INET, socket.SOCK_STREAM, 10001)]


def test_port_probe_reports_other_ipv6_errors(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    """Raise an IPv6 probe error that does not mean the host lacks IPv6, as the IPv4 probe does.

    :param tmp_path: Isolated session root.
    :param monkeypatch: Refuse every IPv6 bind with EACCES.
    """

    runtime = make_runtime(tmp_path)
    fake_probe_sockets(monkeypatch, refuse_ipv6_binds(errno.EACCES))
    with pytest.raises(RuntimeConfigError, match=r"UDP port probe for \[::1\]:10001 failed"):
        runtime.allocate_port(*MICRODNS_SOCKET_TYPES)


@pytest.mark.parametrize("socket_type", [socket.SOCK_STREAM, socket.SOCK_DGRAM], ids=["tcp", "udp"])
def test_port_counter_skips_a_port_held_only_on_ipv6(tmp_path: Path, socket_type: int) -> None:
    """Skip a port that an IPv6 socket holds, which an IPv4 bind does not see.

    :param tmp_path: Isolated session root.
    :param socket_type: Socket kind of the IPv6 holder and of the allocation.
    """

    runtime = make_runtime(tmp_path)
    with held_only_on_ipv6(socket_type) as held:
        (tmp_path / ".port-counter").write_text(str(held - 1))
        assert runtime.allocate_port(socket_type) != held


@contextmanager
def held_only_on_ipv6(socket_type: int) -> Iterator[int]:
    """Hold an IPv6 loopback port in the test range that is free on IPv4.

    :param socket_type: Socket kind to hold and to check on IPv4.
    :return: The held port, kept until the context exits.
    """

    for port in range(20001, 20101):
        try:
            holder = socket.socket(socket.AF_INET6, socket_type)
        except OSError as error:
            pytest.skip(f"No IPv6 sockets: {error}")
        with holder:
            try:
                holder.bind(("::1", port))
            except OSError as error:
                if error.errno == errno.EADDRINUSE:
                    continue
                pytest.skip(f"No IPv6 loopback: {error}")
            with socket.socket(socket.AF_INET, socket_type) as ipv4:
                try:
                    ipv4.bind(("127.0.0.1", port))
                except OSError:
                    continue
            if socket_type == socket.SOCK_STREAM:
                holder.listen()
            yield port
            return
    pytest.fail("No port in 20001..20100 is free on both IPv4 and IPv6 loopback")


def test_long_names_allow_both_unix_sockets(tmp_path: Path) -> None:
    """Bind the actual composed RPC and curl socket paths beneath long names.

    :param tmp_path: Parent of a deliberately long sandbox path.
    """

    root = tmp_path / ("long-test-name-" * 9)
    root.mkdir()
    ats = ATS(make_context(root), "long-process-name-" * 4)
    installation = tmp_path / "installation"
    installation.mkdir()
    ats._context.runtime.layout = {"BINDIR": str(installation), "PLUGINDIR": str(installation), "SYSCONFDIR": str(installation)}
    ats._context.runtime.repository_root = Path(__file__).parents[4]
    try:
        paths = ats._prepare_tree()
        for path in (paths["rpc_runtime"] / "jsonrpc20.sock", Path(ats.uds_path)):
            assert len(os.fsencode(path)) < 104
            with socket.socket(socket.AF_UNIX) as listener:
                listener.bind(str(path))
    finally:
        ats.close()


def test_ats_owns_process_lifecycle(tmp_path: Path) -> None:
    """Start, stop, and validate the fixture-owned ATS process."""

    ats = ATS(make_context(tmp_path))
    process = attach_process(ats)

    assert ats.http_port == 12345
    # A long tmp_path, such as under xdist with a deep TMP, moves the listener
    # to the short directory that test_long_sandbox_uses_short_uds_path covers.
    default_uds = ats._root / "runtime" / "ats.sock"
    if len(os.fsencode(default_uds)) < 104:
        assert ats.uds_path.endswith("/run/ats/runtime/ats.sock")
    assert not ats.is_running

    ats.records.update({"proxy.config.http.server_ports": "12345"})

    ats.start()
    assert ats.is_running
    assert process.config["records_config"] == {"proxy.config.http.server_ports": "12345"}

    ats.close()
    assert process.was_stopped


def make_uds_ats(tmp_path: Path, **process_options: Any) -> ATS:
    """Create an ATS in the curl UDS mode, so start() adds a Unix socket listener."""

    return ATS(dataclasses.replace(make_context(tmp_path), use_uds=True), **process_options)


@pytest.mark.parametrize(
    ("options", "listeners"),
    [
        pytest.param({}, "{http}", id="plain"),
        pytest.param({"enable_tls": True, "enable_quic": True}, "{http} {https}:ssl {https}:quic", id="quic"),
        pytest.param(
            {"enable_tls": True, "enable_proxy_protocol": True},
            "{http} {https}:ssl {pp}:pp {pp_https}:ssl:pp",
            id="proxy_protocol",
        ),
        pytest.param(
            {"enable_tls": True, "enable_proxy_protocol": True, "enable_proxy_protocol_cp_src": True},
            "{http} {https}:ssl {pp}:pp:pp-clnt {pp_https}:ssl:pp:pp-clnt",
            id="proxy_protocol_cp_src",
        ),
    ],
)
def test_uds_mode_adds_the_socket_to_the_default_listeners(tmp_path: Path, options: dict[str, bool], listeners: str) -> None:
    """Without a configured server_ports, UDS mode keeps every default listener and adds the socket."""

    ats = make_uds_ats(tmp_path, **options)
    process = attach_process(ats)

    ats.start()

    expected = listeners.format(
        http=ats.http_port, https=ats.https_port, pp=ats.proxy_protocol_port, pp_https=ats.proxy_protocol_https_port
    )
    assert process.config["records_config"]["proxy.config.http.server_ports"] == f"{expected} {ats.uds_path}"
    ats.close()


@pytest.mark.parametrize("with_socket", [False, True], ids=["without_socket", "with_socket"])
def test_uds_mode_adds_only_the_socket_to_configured_listeners(tmp_path: Path, with_socket: bool) -> None:
    """A configured server_ports gets the socket once and none of the default TLS or PROXY protocol listeners."""

    ats = make_uds_ats(tmp_path, enable_tls=True, enable_proxy_protocol=True)
    process = attach_process(ats)
    configured = f"{ats.http_port} {ats.ipv6_port}:ipv6 {ats.https_port}:ssl {ats.ipv6_https_port}:ssl:ipv6"
    if with_socket:
        configured += f" {ats.uds_path}"
    ats.records.update({"proxy.config.http.server_ports": configured})

    ats.start()

    expected = configured if with_socket else f"{configured} {ats.uds_path}"
    assert process.config["records_config"]["proxy.config.http.server_ports"] == expected
    ats.close()


def test_ats_factory_owns_multiple_process_lifecycles(tmp_path: Path) -> None:
    """Create, stop, and validate multiple independent Traffic Servers."""

    factory = ATSFactory(make_context(tmp_path))

    first = factory.create("first")
    second = factory.create("second", enable_cache=False)
    first_process = attach_process(first)
    second_process = attach_process(second)

    assert first.http_port == 12345
    assert second.http_port > first.http_port

    first.start()
    second.start()
    assert second_process.config["process_config"] == {"enable_cache": False}
    factory.close()

    assert first_process.was_stopped
    assert second_process.was_stopped


def test_ats_factory_rejects_duplicate_names(tmp_path: Path) -> None:
    """Keep each public service handle bound to a distinct process."""

    factory = ATSFactory(make_context(tmp_path))

    factory.create("ats")

    with pytest.raises(ValueError, match="already exists"):
        factory.create("ats")


def test_ats_factory_closes_all_processes_after_validation_failure(tmp_path: Path) -> None:
    """Do not leak one Traffic Server when another fails during teardown."""

    factory = ATSFactory(make_context(tmp_path))
    first = factory.create("first")
    second = factory.create("second")
    first_process = attach_process(first)
    second_process = attach_process(second)
    first.start()
    second.start()
    second.log_directory.mkdir(parents=True, exist_ok=True)
    second.diags_log.write_text("FATAL: validation failed\n")

    with pytest.raises(ExceptionGroup, match="cleanup failed"):
        factory.close()

    assert first_process.was_stopped
    assert second_process.was_stopped


@pytest.mark.parametrize("status", [0, 1, -11, -6])
def test_ats_rejects_unexpected_exit(tmp_path: Path, status: int) -> None:
    """A completed client or positive log marker must not hide an ATS exit.

    :param tmp_path: Temporary test tree.
    :param status: Premature exit status, including clean exits and signals.
    """

    ats = ATS(make_context(tmp_path))
    process = attach_process(ats)
    ats.start()
    process.return_code = status
    with pytest.raises(AssertionError, match="exited unexpectedly"):
        ats.close()


def test_ats_requires_diagnostic_log(tmp_path: Path) -> None:
    """A missing log is missing evidence, not a successful diagnostic check.

    :param tmp_path: Temporary test tree.
    """

    ats = ATS(make_context(tmp_path))
    attach_process(ats)
    ats.start()
    ats.diags_log.unlink()
    with pytest.raises(AssertionError, match="Missing ATS diagnostic log"):
        ats.close()


@pytest.mark.parametrize("destination", ["custom.log", "stdout", "stderr"])
@pytest.mark.parametrize("capture", [True, False])
def test_ats_checks_configured_diagnostic_destination(tmp_path: Path, destination: str, capture: bool) -> None:
    """Renamed logs and redirected streams retain the fatal-diagnostic check.

    :param tmp_path: Temporary test tree.
    :param destination: Configured file name or standard stream.
    :param capture: Whether ATS redirects standard streams to traffic.out.
    """

    ats = ATS(make_context(tmp_path), capture_traffic_out=capture)
    ats.records.update({"proxy.config.diags.logfile.filename": destination})
    attach_process(ats)
    ats.start()
    ats.diags_log.write_text("FATAL: diagnostic in the configured destination\n")
    with pytest.raises(AssertionError, match="unexpected 'FATAL:' diagnostic"):
        ats.close()


@pytest.mark.parametrize("diagnostic", ["ERROR: unexpected failure", "Unrecognized configuration value 'x'"])
def test_ats_rejects_error_diagnostics(tmp_path: Path, diagnostic: str) -> None:
    """Errors in a procedural test's diags.log fail the test by default.

    :param tmp_path: Temporary test tree.
    :param diagnostic: Diagnostic line written to diags.log.
    """

    ats = ATS(make_context(tmp_path))
    attach_process(ats)
    ats.start()
    ats.diags_log.write_text(f"{diagnostic}\n")
    with pytest.raises(AssertionError, match="emitted an unexpected"):
        ats.close()


def test_ats_disable_log_checks_allows_errors_but_not_fatal(tmp_path: Path) -> None:
    """``disable_log_checks`` permits deliberate errors while still rejecting fatal diagnostics.

    :param tmp_path: Temporary test tree.
    """

    ats = ATS(make_context(tmp_path), disable_log_checks=True)
    attach_process(ats)
    ats.start()
    ats.diags_log.write_text("ERROR: deliberate\nUnrecognized configuration value 'x'\n")
    ats.close()

    (tmp_path / "fatal").mkdir()
    fatal = ATS(make_context(tmp_path / "fatal"), disable_log_checks=True)
    attach_process(fatal)
    fatal.start()
    fatal.diags_log.write_text("FATAL: still fatal\n")
    with pytest.raises(AssertionError, match="unexpected 'FATAL:' diagnostic"):
        fatal.close()


def test_ats_allow_errors_accepts_only_matching_errors(tmp_path: Path) -> None:
    """Allowed errors pass, while any other error still fails the test.

    :param tmp_path: Temporary test tree.
    """

    ats = ATS(make_context(tmp_path))
    ats.allow_errors(r"ERROR: \[plugin\] deliberate")
    attach_process(ats)
    ats.start()
    ats.diags_log.write_text("ERROR: [plugin] deliberate failure\n")
    ats.close()

    (tmp_path / "other").mkdir()
    other = ATS(make_context(tmp_path / "other"))
    other.allow_errors(r"ERROR: \[plugin\] deliberate")
    attach_process(other)
    other.start()
    other.diags_log.write_text("ERROR: [plugin] deliberate failure\nERROR: [plugin] unrelated\n")
    with pytest.raises(AssertionError, match="unexpected 'ERROR:' diagnostic"):
        other.close()


def test_origin_healthcheck_has_a_distinct_header_lookup_key(tmp_path: Path) -> None:
    """Keep the internal response from claiming a test's missing-header key.

    :param tmp_path: Temporary directory containing the generated replay data.
    """

    factory = ServiceFactory(make_context(tmp_path))

    factory.origin("origin", lookup_key="{%uuid}")

    healthcheck = tmp_path / "run/origin/data/healthcheck.json"
    document = json.loads(healthcheck.read_text())
    fields = document["sessions"][0]["transactions"][0]["client-request"]["headers"]["fields"]
    assert ["uuid", "uranium-healthcheck"] in fields


@pytest.mark.parametrize(
    ("use_uds", "transport_arguments"),
    [
        (False, ()),
        (True, ("--unix-socket", "/tmp/ats-12345.sock")),
    ],
)
def test_curl_targets_ats_transport(
    monkeypatch: pytest.MonkeyPatch,
    tmp_path: Path,
    use_uds: bool,
    transport_arguments: tuple[str, ...],
) -> None:
    """Expose curl status and output for ordinary pytest assertions.

    :param monkeypatch: Pytest fixture used to observe the subprocess command.
    :param tmp_path: Temporary working directory for the Curl instance.
    :param use_uds: Whether Curl should target ATS through a Unix socket.
    :param transport_arguments: Expected curl arguments for the selected
        transport.
    """

    observed: dict[str, Any] = {}

    def run(command: tuple[str, ...], **kwargs: Any) -> subprocess.CompletedProcess[str]:
        """Record the curl invocation and return a synthetic failure.

        :param command: Tokenized command passed to subprocess.
        :param kwargs: Subprocess execution options.
        """

        observed["command"] = command
        observed.update(kwargs)
        return subprocess.CompletedProcess(command, 7, "response", "diagnostic")

    monkeypatch.setattr("tools.uranium.services.curl.subprocess.run", run)
    ats = ATS(make_context(tmp_path))

    result = Curl(tmp_path, use_uds=use_uds).get(ats, "status", headers={"X-Test": "value"})

    expected_transport = ("--unix-socket", ats.uds_path) if use_uds else ()
    assert observed["command"] == (
        "curl",
        *expected_transport,
        "--header",
        "X-Test: value",
        f"http://127.0.0.1:{ats.http_port}/status",
    )
    assert observed["cwd"] == tmp_path
    assert result.returncode == 7
    assert result.output == "responsediagnostic"


def test_curl_parses_a_shell_style_argument_string(monkeypatch: pytest.MonkeyPatch, tmp_path: Path) -> None:
    """Preserve quoted curl values without invoking a shell.

    :param monkeypatch: Pytest fixture used to observe the subprocess command.
    :param tmp_path: Temporary working directory for the Curl instance.
    """

    observed: dict[str, Any] = {}

    def run(command: tuple[str, ...], **kwargs: Any) -> subprocess.CompletedProcess[str]:
        """Record the parsed curl argument vector.

        :param command: Tokenized command passed to subprocess.
        :param kwargs: Subprocess execution options.
        """

        observed["command"] = command
        observed.update(kwargs)
        return subprocess.CompletedProcess(command, 0, "", "")

    monkeypatch.setattr("tools.uranium.services.curl.subprocess.run", run)

    result = Curl(tmp_path).run("--verbose --header 'X-Test: one two' http://example.test/path")

    assert result.returncode == 0
    assert observed["command"] == (
        "curl",
        "--verbose",
        "--header",
        "X-Test: one two",
        "http://example.test/path",
    )
    assert observed["shell"] is False


@pytest.mark.parametrize(
    ("version_line", "expected"),
    [
        pytest.param("curl 0.0.0 (platform) libcurl/0.0.0 OpenSSL/3.6.4 zlib/0.0.0", True, id="openssl"),
        pytest.param("curl 0.0.0 (platform) libcurl/0.0.0 quictls/0.0.0 nghttp3/0.0.0", True, id="quictls"),
        pytest.param("curl 0.0.0 (platform) libcurl/0.0.0 OpenSSL/1.0.2k zlib/0.0.0", False, id="old-openssl"),
        pytest.param("curl 0.0.0 (platform) libcurl/0.0.0 BoringSSL zlib/0.0.0", False, id="boringssl"),
        pytest.param(
            "curl 0.0.0 (platform) libcurl/0.0.0 (SecureTransport) LibreSSL/0.0.0 zlib/0.0.0", False, id="multissl-libressl-active"
        ),
        pytest.param(
            "curl 0.0.0 (platform) libcurl/0.0.0 SecureTransport (OpenSSL/3.0.0) zlib/0.0.0", False, id="multissl-openssl-inactive"
        ),
    ],
)
def test_curl_accepts_seclevel_follows_the_active_tls_backend(
    monkeypatch: pytest.MonkeyPatch, version_line: str, expected: bool
) -> None:
    """Accept @SECLEVEL only when curl's active TLS backend is OpenSSL 1.1.0+ or quictls.

    :param monkeypatch: Pytest fixture used to supply ``curl --version`` output.
    :param version_line: First line of the synthetic ``curl --version`` output.
    :param expected: Whether the cipher directive should be accepted.
    """

    def run(command: tuple[str, ...], **kwargs: Any) -> subprocess.CompletedProcess[str]:
        """Return the synthetic version output.

        :param command: Tokenized command passed to subprocess.
        :param kwargs: Subprocess execution options.
        """

        return subprocess.CompletedProcess(command, 0, f"{version_line}\nFeatures: HTTP2 SSL\n", "")

    monkeypatch.setattr("tools.uranium.services.curl.subprocess.run", run)

    assert Curl.accepts_seclevel() is expected


@pytest.mark.parametrize(
    ("version_line", "expected"),
    [
        pytest.param("curl 0.0.0 (platform) libcurl/0.0.0 OpenSSL/3.6.4 zlib/0.0.0", True, id="openssl"),
        pytest.param("curl 0.0.0 (platform) libcurl/0.0.0 OpenSSL/1.1.1w zlib/0.0.0", True, id="openssl-1.1.1"),
        pytest.param("curl 0.0.0 (platform) libcurl/0.0.0 OpenSSL/1.1.0l zlib/0.0.0", False, id="openssl-1.1.0"),
        pytest.param("curl 0.0.0 (platform) libcurl/0.0.0 LibreSSL/3.4.0 zlib/0.0.0", True, id="libressl-3.4"),
        pytest.param(
            "curl 0.0.0 (platform) libcurl/0.0.0 (SecureTransport) LibreSSL/3.3.6 zlib/0.0.0",
            False,
            id="multissl-old-libressl-active",
        ),
        pytest.param(
            "curl 0.0.0 (platform) libcurl/0.0.0 SecureTransport (LibreSSL/3.3.6) zlib/0.0.0",
            False,
            id="multissl-securetransport-active",
        ),
        pytest.param(
            "curl 0.0.0 (platform) libcurl/0.0.0 (SecureTransport) OpenSSL/3.6.4 zlib/0.0.0",
            True,
            id="multissl-securetransport-inactive",
        ),
        pytest.param("curl 0.0.0 (platform) libcurl/0.0.0 BoringSSL zlib/0.0.0", True, id="boringssl"),
    ],
)
def test_curl_supports_tls13_follows_the_active_tls_backend(
    monkeypatch: pytest.MonkeyPatch, version_line: str, expected: bool
) -> None:
    """Report TLS 1.3 as missing for SecureTransport, OpenSSL before 1.1.1 and LibreSSL before 3.4.0.

    :param monkeypatch: Pytest fixture used to supply ``curl --version`` output.
    :param version_line: First line of the synthetic ``curl --version`` output.
    :param expected: Whether curl should be able to negotiate TLS 1.3.
    """

    def run(command: tuple[str, ...], **kwargs: Any) -> subprocess.CompletedProcess[str]:
        """Return the synthetic version output.

        :param command: Tokenized command passed to subprocess.
        :param kwargs: Subprocess execution options.
        """

        return subprocess.CompletedProcess(command, 0, f"{version_line}\nFeatures: HTTP2 SSL\n", "")

    monkeypatch.setattr("tools.uranium.services.curl.subprocess.run", run)

    assert Curl.supports_tls13() is expected


def make_runtime(tmp_path: Path) -> UraniumRuntime:
    """Create a real runtime whose port allocator works without an ATS installation.

    :param tmp_path: Directory standing in for the source, build, and sandbox roots.
    """

    (tmp_path / ".port-counter").write_text("10000")
    return UraniumRuntime(tmp_path, tmp_path, tmp_path, tmp_path, tmp_path, {}, {})


def make_replay(tmp_path: Path, urtest: dict[str, Any]) -> ReplayTest:
    """Create a replay whose sandbox exists, without running it.

    :param tmp_path: Directory holding the runtime roots and the manifest.
    :param urtest: The manifest's ``urtest`` mapping.
    """

    manifest = tmp_path / "example.test.yaml"
    manifest.write_text("sessions: []\n")
    replay = ReplayTest(ReplaySpec(manifest, {}, urtest), make_runtime(tmp_path), "example")
    replay.sandbox.mkdir()
    return replay


def normalized_command(service: ProcessService) -> list[str]:
    """Return the service's command with its own output directory made generic.

    :param service: Unstarted service whose command is compared.
    """

    directory = str(service.run_directory)
    return [argument.replace(directory, "<run>") for argument in service.command]


@pytest.mark.parametrize(
    "module_name",
    ["tools.uranium.services", "tools.uranium.services.ats", "tools.uranium.services.service_factory"],
)
def test_services_do_not_depend_on_higher_layers(module_name: str) -> None:
    """Keep the services below the launcher, pytest plugin, manifest parser, and replay engine.

    :param module_name: Service module imported into a fresh interpreter.
    """

    tests_directory = Path(__file__).resolve().parents[3]
    higher_layers = ["tools.uranium.runner", "tools.uranium.plugin", "tools.uranium.config", "tools.uranium.replay"]
    probe = (
        f"import sys, {module_name}; "
        f"loaded = [name for name in {higher_layers!r} if name in sys.modules]; "
        "assert not loaded, loaded"
    )
    result = subprocess.run([sys.executable, "-c", probe], cwd=tests_directory, capture_output=True, text=True, check=False)
    assert result.returncode == 0, result.stderr


def test_replay_and_procedural_tests_stage_ats_identically(tmp_path: Path) -> None:
    """Hand ATS the same staged configuration whether a manifest or a procedural test configures it.

    :param tmp_path: Runtime roots, manifest, and sandboxes.
    """

    manifest = {
        "name": "ts",
        "process_config": {"enable_tls": True},
        "records_config": {"proxy.config.diags.debug.enabled": 1},
        "remap_config": ["map / http://127.0.0.1:{SERVER_HTTP_PORT}/"],
    }
    replay = make_replay(tmp_path, {"server": {}, "client": {}, "ats": manifest})
    from_manifest = attach_process(replay.ats)

    procedural = ATS(ProceduralContext.create(replay.runtime, "native", replay.spec.path), "ts", enable_tls=True)
    from_methods = attach_process(procedural)
    procedural.records.update({"proxy.config.diags.debug.enabled": 1})
    procedural.remap_config.add_line("map / http://127.0.0.1:{SERVER_HTTP_PORT}/")

    replay.ats.start()
    procedural.start()

    assert from_manifest.config == from_methods.config
    assert replay.spec.urtest["ats"] == manifest, "staging must not modify the manifest"
    assert replay.ats.run_directory == replay.sandbox / "ts"


def test_manifest_startup_failure_skips_diagnostic_checks(tmp_path: Path) -> None:
    """Treat a manifest's startup_failure like expect_start_failure, which expects fatal diagnostics.

    :param tmp_path: Runtime roots and sandboxes.
    """

    ats = ATS.from_manifest(make_context(tmp_path), {"startup_failure": "bad config"}, test_directory=tmp_path)
    process = attach_process(ats)
    process.return_code = 33

    ats.start()
    ats.close()

    assert process.was_stopped


def test_replay_and_factory_build_the_same_verifier_client(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    """Build one verifier-client command line whether a manifest or a procedural test asks for it.

    :param tmp_path: Runtime roots, manifest, and sandboxes.
    :param monkeypatch: Keep the replay from launching verifier-client.
    """

    monkeypatch.setattr(ProcessService, "run", lambda _service, timeout=60: None)
    replay = make_replay(
        tmp_path,
        {
            "server": {},
            "client": {"process_config": {"http_ports": ["{ATS_PROXY_PROTOCOL_PORT}"], "keys": "1 2", "poll_timeout": 5}},
            "ats": {"process_config": {"enable_tls": True, "enable_quic": True}},
        },
    )
    from_replay = replay._run_verifier_client()

    factory = ServiceFactory(ProceduralContext.create(replay.runtime, "native", replay.spec.path))
    from_factory = factory.verifier_client(
        "client",
        replay.spec.path,
        http_ports=[replay.ats.proxy_protocol_port],
        https_ports=[replay.ats.https_port],
        http3_ports=[replay.ats.https_port],
        keys="1 2",
        poll_timeout=5,
    )

    command = normalized_command(from_replay)
    assert command == normalized_command(from_factory)
    assert command[command.index("--connect-http") + 1] == f"127.0.0.1:{replay.ats.proxy_protocol_port}"
    for flag in ("--connect-https", "--connect-http3", "--qlog-dir", "--tls-secrets-log-file"):
        assert flag in command
    # Anything after --keys would be read as another key.
    assert command[-3:] == ["--keys", "1", "2"]
    assert command[command.index("--thread-limit") + 1] == "1"


def test_replay_and_factory_build_the_same_verifier_server(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    """Build one verifier-server command line whether a manifest or a procedural test asks for it.

    :param tmp_path: Runtime roots, manifest, and sandboxes.
    :param monkeypatch: Keep the replay from launching verifier-server.
    """

    monkeypatch.setattr(VerifierServer, "start", lambda _service: None)
    replay = make_replay(
        tmp_path,
        {"server": {"process_config": {"listen_extra_http": True, "other_args": "--format '{url}'"}}, "client": {}, "ats": {}},
    )
    from_replay = replay._start_verifier_server()
    assert from_replay is not None

    factory = ServiceFactory(ProceduralContext.create(replay.runtime, "native", replay.spec.path))
    from_factory = factory.verifier_server(
        "server",
        replay.spec.path,
        http_ports=[replay.server_http_port, replay.server_extra_http_port],
        https_ports=[replay.server_https_port],
        other_args="--format '{url}'",
    )

    assert normalized_command(from_replay) == normalized_command(from_factory)
    assert from_factory.http_port == replay.server_http_port
    assert "--tls-secrets-log-file" in from_factory.command


@pytest.mark.parametrize(
    ("http_ports", "https_ports", "probed"),
    [
        pytest.param([1, 2], [3], [1, 2], id="every_clear_text_listener"),
        pytest.param([], [3, 4], [3], id="first_tls_listener"),
    ],
)
def test_verifier_server_waits_for_its_listeners(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, http_ports: list[int], https_ports: list[int], probed: list[int]
) -> None:
    """Wait for every clear-text listener, and probe a TLS listener only when no other exists.

    :param tmp_path: Directory receiving the unlaunched server's output.
    :param monkeypatch: Replace process launch and the TCP probe.
    :param http_ports: Clear-text listener ports.
    :param https_ports: TLS listener ports.
    :param probed: Ports expected to be probed for readiness.
    """

    attempted: list[int] = []
    monkeypatch.setattr(ManagedProcess, "start", lambda _process: None)
    monkeypatch.setattr(ManagedProcess, "wait_until", lambda _process, ready, _timeout, _description: ready())
    monkeypatch.setattr("tools.uranium.services.verifier.tcp_open", lambda port: attempted.append(port) or True)

    server = VerifierServer.create(
        make_runtime(tmp_path), "server", tmp_path, tmp_path / "replay.yaml", http_ports=http_ports, https_ports=https_ports
    )
    server.start()

    assert attempted == probed


def test_replay_and_factory_write_the_same_dns_zone(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    """Write one zone document whether a manifest or a procedural test configures microDNS.

    :param tmp_path: Runtime roots, manifest, and sandboxes.
    :param monkeypatch: Keep microDNS from launching.
    """

    monkeypatch.setattr(DNSServer, "start", lambda _service: None)
    replay = make_replay(
        tmp_path,
        {"dns": {"records": {"origin.test": ["127.0.0.1"], "root.test.": ["::1"]}}, "server": {}, "client": {}, "ats": {}},
    )
    from_replay = replay._start_dns()
    assert from_replay is not None
    assert replay.dns_port == from_replay.port

    factory = ServiceFactory(ProceduralContext.create(replay.runtime, "native", replay.spec.path))
    from_factory = factory.dns("dns", default="127.0.0.1")
    from_factory.add_records({"origin.test": ["127.0.0.1"], "root.test.": "::1"})

    zone = json.loads((from_replay.run_directory / "dns_file.json").read_text())
    assert zone == json.loads((from_factory.run_directory / "dns_file.json").read_text())
    assert zone == {"mappings": [{"origin.test.": ["127.0.0.1"]}, {"root.test.": ["::1"]}], "otherwise": ["127.0.0.1"]}
    assert "otherwise" not in json.loads((factory.dns("refusing").run_directory / "dns_file.json").read_text())


def busy_on(socket_type: int, port: int) -> ProbeBind:
    """Return a bind replacement that reports one port as in use for one socket type only.

    :param socket_type: Socket type the replacement refuses the port for.
    :param port: Port the replacement refuses.
    :return: A bind for fake_probe_sockets().
    """

    def bind(probe: FakeProbe, address: tuple[str, int]) -> None:
        """Refuse the given port for the given socket type.

        :param probe: Fake probe under test.
        :param address: Requested loopback address and port.
        """

        if probe.type == socket_type and address[1] == port:
            raise OSError(errno.EADDRINUSE, os.strerror(errno.EADDRINUSE))

    return bind


parametrize_busy_type = pytest.mark.parametrize("busy_type", [socket.SOCK_STREAM, socket.SOCK_DGRAM], ids=["tcp-busy", "udp-busy"])


@parametrize_busy_type
def test_replay_dns_skips_a_port_that_is_busy_on_either_protocol(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, busy_type: int
) -> None:
    """Give a manifest's microDNS a port free on both UDP and TCP, since it listens on both.

    :param tmp_path: Runtime roots, manifest, and sandbox.
    :param monkeypatch: Make the next port busy and keep microDNS from launching.
    :param busy_type: Socket type the next port is busy for.
    """

    monkeypatch.setattr(DNSServer, "start", lambda _service: None)
    replay = make_replay(tmp_path, {"dns": {}, "server": {}, "client": {}, "ats": {}})
    # The replay reserves its own ports when it is built, so start from wherever that left the counter.
    busy = int((tmp_path / ".port-counter").read_text()) + 1
    fake_probe_sockets(monkeypatch, busy_on(busy_type, busy))
    dns = replay._start_dns()
    assert dns is not None
    assert replay.dns_port == dns.port == busy + 1


@parametrize_busy_type
def test_factory_dns_skips_a_port_that_is_busy_on_either_protocol(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, busy_type: int
) -> None:
    """Give a procedural test's microDNS a port free on both UDP and TCP.

    :param tmp_path: Runtime roots and sandboxes.
    :param monkeypatch: Make 10001 busy.
    :param busy_type: Socket type 10001 is busy for.
    """

    runtime = make_runtime(tmp_path)
    test_path = tmp_path / "test_example.py"
    test_path.touch()
    factory = ServiceFactory(ProceduralContext.create(runtime, "native", test_path))
    fake_probe_sockets(monkeypatch, busy_on(busy_type, 10001))
    assert factory.dns("dns").port == 10002
    assert (tmp_path / ".port-counter").read_text() == "10002"


def test_factory_allocate_port_passes_the_socket_types_through(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    """Pass the caller's socket types through to the runtime's port probe.

    :param tmp_path: Runtime roots and sandboxes.
    :param monkeypatch: Make 10001 busy on UDP only.
    """

    runtime = make_runtime(tmp_path)
    test_path = tmp_path / "test_example.py"
    test_path.touch()
    factory = ServiceFactory(ProceduralContext.create(runtime, "native", test_path))
    fake_probe_sockets(monkeypatch, busy_on(socket.SOCK_DGRAM, 10001))
    assert factory.allocate_port(socket.SOCK_STREAM, socket.SOCK_DGRAM) == 10002


def test_factory_dns_keeps_an_explicit_port_without_allocating(tmp_path: Path) -> None:
    """Use the caller's port as is and leave the session counter alone.

    :param tmp_path: Runtime roots and sandboxes.
    """

    runtime = make_runtime(tmp_path)
    test_path = tmp_path / "test_example.py"
    test_path.touch()
    factory = ServiceFactory(ProceduralContext.create(runtime, "native", test_path))
    assert factory.dns("dns", port=12345).port == 12345
    assert (tmp_path / ".port-counter").read_text() == "10000"
