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
"""Installed ATS and test-program discovery."""

from __future__ import annotations

from collections.abc import Iterator
from contextlib import contextmanager
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, TextIO
import json
import os
import re
import shutil
import socket
import subprocess
import errno

import fcntl

from .utils import version_tuple


# Session-wide port allocation state, shared by xdist workers in the sandbox
# root. The counter holds the most recently allocated port; the reservations
# file lists the ports of tests that have not finished and of failed tests,
# which keep theirs for the rest of the session.
PORT_COUNTER_NAME = ".port-counter"
PORT_RESERVATIONS_NAME = ".port-reservations"
PORT_RANGE_FIRST = 10001
PORT_RANGE_LAST = 29999

# microDNS listens on UDP and TCP at the same port.
MICRODNS_SOCKET_TYPES = (socket.SOCK_DGRAM, socket.SOCK_STREAM)

_SOCKET_TYPE_NAMES = {socket.SOCK_STREAM: "TCP", socket.SOCK_DGRAM: "UDP"}

# What socket() or bind() reports for ::1 on a host without IPv6.
_NO_IPV6_ERRNOS = (errno.EAFNOSUPPORT, errno.EADDRNOTAVAIL)


class RuntimeConfigError(ValueError):
    """Report an invalid Uranium test runtime."""


def _is_port_free(port: int, socket_types: tuple[int, ...]) -> bool:
    """Bind the IPv4 and IPv6 loopback port for each socket type in turn, stopping at the first busy one.

    :param port: Candidate port.
    :param socket_types: Socket kinds the port must be free for.
    :return: False when a bind reports the port in use.
    :raises RuntimeConfigError: A probe failed for any other reason.
    """

    for socket_type in socket_types:
        with socket.socket(socket.AF_INET, socket_type) as probe:
            try:
                probe.bind(("127.0.0.1", port))
            except OSError as error:
                if error.errno == errno.EADDRINUSE:
                    return False
                kind = _SOCKET_TYPE_NAMES.get(socket_type, str(socket_type))
                raise RuntimeConfigError(f"{kind} port probe for 127.0.0.1:{port} failed: {error}") from error
        if _is_ipv6_loopback_port_busy(port, socket_type):
            return False
    return True


def _is_ipv6_loopback_port_busy(port: int, socket_type: int) -> bool:
    """Report whether an IPv6 socket already holds the port, which an IPv4 bind cannot see.

    A host without IPv6 fails socket() or the bind to ::1 with EAFNOSUPPORT or
    EADDRNOTAVAIL. Nothing on it can hold an IPv6 port, so those read as free.

    :param port: Candidate port.
    :param socket_type: Socket kind the port must be free for.
    :return: True when the bind reports the port in use.
    :raises RuntimeConfigError: The probe failed for any other reason.
    """

    try:
        with socket.socket(socket.AF_INET6, socket_type) as probe:
            probe.bind(("::1", port))
    except OSError as error:
        if error.errno == errno.EADDRINUSE:
            return True
        if error.errno in _NO_IPV6_ERRNOS:
            return False
        kind = _SOCKET_TYPE_NAMES.get(socket_type, str(socket_type))
        raise RuntimeConfigError(f"{kind} port probe for [::1]:{port} failed: {error}") from error
    return False


@dataclass(frozen=True)
class TestRuntime:
    """Paths and build features shared by replay test items."""

    repository_root: Path
    build_root: Path
    ats_bin: Path
    verifier_bin: Path
    sandbox_root: Path
    layout: dict[str, str]
    features: dict[str, Any]
    # Library versions ATS was built with, keyed as traffic_layout --versions
    # reports them, e.g. "openssl_str" for the TLS library.
    versions: dict[str, str] = field(default_factory=dict)
    # Ports the current test on this worker allocated, released after its
    # teardown unless the test failed.
    _held_ports: list[int] = field(default_factory=list, init=False, repr=False, compare=False)

    @classmethod
    def create(
        cls,
        repository_root: Path,
        build_root: Path,
        ats_bin: Path,
        verifier_bin: Path,
        sandbox_root: Path,
    ) -> "TestRuntime":
        """Validate paths and query the installed ATS layout."""

        traffic_layout = ats_bin / "traffic_layout"
        required = [
            traffic_layout,
            ats_bin / "traffic_server",
            ats_bin / "traffic_ctl",
            verifier_bin / "verifier-client",
            verifier_bin / "verifier-server",
        ]
        missing = [str(path) for path in required if not path.is_file()]
        if missing:
            raise RuntimeConfigError("Missing required test programs: " + ", ".join(missing))

        try:
            layout = json.loads(subprocess.check_output([traffic_layout, "--json"], text=True))
            features = json.loads(subprocess.check_output([traffic_layout, "--features", "--json"], text=True))
            versions = json.loads(subprocess.check_output([traffic_layout, "--versions", "--json"], text=True))
        except (subprocess.CalledProcessError, json.JSONDecodeError) as error:
            raise RuntimeConfigError(f"Could not query {traffic_layout}: {error}") from error

        return cls(
            repository_root=repository_root.resolve(),
            build_root=build_root.resolve(),
            ats_bin=ats_bin.resolve(),
            verifier_bin=verifier_bin.resolve(),
            sandbox_root=sandbox_root.resolve(),
            layout={key: value.rstrip("/") for key, value in layout.items()},
            features=features,
            versions=versions,
        )

    @property
    def test_tools(self) -> Path:
        """Return the source test-tools directory."""

        return self.repository_root / "tests" / "tools"

    @property
    def build_uranium_tests(self) -> Path:
        """Return the build-tree mirror of uranium_tests."""

        return self.build_root / "tests" / "uranium_tests"

    @property
    def test_plugins(self) -> Path:
        """Return the directory containing test-only plugins."""

        return self.build_root / "tests" / "tools" / "plugins" / ".libs"

    def allocate_port(self, *socket_types: int) -> int:
        """Allocate a port no running test on any xdist worker holds.

        The port stays reserved for the current test until release_ports()
        runs after its teardown. Ports of finished tests are reused once the
        cursor wraps around the range, so the range bounds how many ports
        running tests hold plus those that failed tests keep, rather than the
        session total. A failed test calls keep_ports() instead of
        release_ports(), and its ports stay reserved for the rest of the
        session.

        :param socket_types: Socket kinds the port must be free for, normally
            TCP, UDP or both. TCP when none is given.
        """

        socket_types = socket_types or (socket.SOCK_STREAM,)
        with self._port_state() as (state, cursor, reserved):
            candidate = cursor
            for _ in range(PORT_RANGE_LAST - PORT_RANGE_FIRST + 1):
                candidate = PORT_RANGE_FIRST if candidate >= PORT_RANGE_LAST else candidate + 1
                if candidate in reserved:
                    continue
                if not _is_port_free(candidate, socket_types):
                    continue
                reserved.add(candidate)
                self._held_ports.append(candidate)
                self._write_port_state(state, candidate, reserved)
                return candidate
            raise RuntimeConfigError(
                f"Exhausted available test ports in {PORT_RANGE_FIRST}..{PORT_RANGE_LAST}: "
                f"{len(reserved)} are reserved by running tests and failed ones in "
                f"{self.sandbox_root / PORT_RESERVATIONS_NAME}, and the rest are in use on this host; "
                f"counter: {self.sandbox_root / PORT_COUNTER_NAME}"
            )

    def release_ports(self) -> None:
        """Return the ports this worker's finished test allocated to the shared pool."""

        if not self._held_ports:
            return
        with self._port_state() as (state, cursor, reserved):
            reserved.difference_update(self._held_ports)
            self._held_ports.clear()
            self._write_port_state(state, cursor, reserved)

    def keep_ports(self) -> list[int]:
        """Leave the ports this worker's failed test allocated reserved for the rest of the session.

        A failed test may have left a process holding them, in a way the probe
        in allocate_port() cannot always see, so they are never handed to a
        later test.

        :return: The ports kept, in allocation order.
        """

        kept = list(self._held_ports)
        self._held_ports.clear()
        return kept

    @contextmanager
    def _port_state(self) -> Iterator[tuple[TextIO, int, set[int]]]:
        """Hold the session port lock and yield the locked counter file, cursor, and reserved ports.

        The cursor is the most recently allocated port. The reserved set holds
        every port that a test on any worker has allocated and not yet
        released, including those failed tests keep.
        """

        self.sandbox_root.mkdir(parents=True, exist_ok=True)
        state_path = self.sandbox_root / PORT_COUNTER_NAME
        try:
            state = state_path.open("r+")
        except FileNotFoundError:
            raise RuntimeConfigError(f"Missing port counter {state_path}; the sandbox session must initialize it") from None
        with state:
            fcntl.flock(state, fcntl.LOCK_EX)
            try:
                content = state.read().strip()
                try:
                    cursor = int(content)
                    if not PORT_RANGE_FIRST - 1 <= cursor <= PORT_RANGE_LAST:
                        raise ValueError
                except ValueError:
                    raise RuntimeConfigError(f"Invalid port counter in {state_path}: {content!r}") from None
                reservations_path = self.sandbox_root / PORT_RESERVATIONS_NAME
                try:
                    reserved = {int(line) for line in reservations_path.read_text().split()}
                except FileNotFoundError:
                    reserved = set()
                except ValueError:
                    raise RuntimeConfigError(f"Invalid port reservations in {reservations_path}") from None
                yield state, cursor, reserved
            finally:
                fcntl.flock(state, fcntl.LOCK_UN)

    def _write_port_state(self, state: TextIO, cursor: int, reserved: set[int]) -> None:
        """Persist the port state while _port_state() holds the lock.

        :param state: Locked counter file from _port_state().
        :param cursor: Most recently allocated port.
        :param reserved: Ports held by tests that have not finished, and those failed tests keep.
        """

        reservations_path = self.sandbox_root / PORT_RESERVATIONS_NAME
        temporary = reservations_path.with_name(reservations_path.name + ".tmp")
        temporary.write_text("".join(f"{port}\n" for port in sorted(reserved)))
        temporary.replace(reservations_path)
        state.seek(0)
        state.truncate()
        state.write(str(cursor))
        state.flush()

    @contextmanager
    def execution_lock(self, is_exclusive: bool) -> Iterator[None]:
        """Coordinate tests that must run without any parallel peers."""

        self.sandbox_root.mkdir(parents=True, exist_ok=True)
        with (self.sandbox_root / ".execution-lock").open("a+") as lock:
            operation = fcntl.LOCK_EX if is_exclusive else fcntl.LOCK_SH
            fcntl.flock(lock, operation)
            try:
                yield
            finally:
                fcntl.flock(lock, fcntl.LOCK_UN)

    def item_sandbox(self, node_name: str) -> Path:
        """Return the named sandbox for one replay or procedural item.

        :param node_name: Pytest node identifier or replay name.
        """

        return self.sandbox_root / self.sandbox_name(node_name)

    @staticmethod
    def sandbox_name(node_name: str) -> str:
        """Keep the full test name, making it safe as one directory component.

        :param node_name: Pytest node identifier or replay name.
        """

        parts = node_name.split("::")
        label = "__".join(parts[1:]) if len(parts) > 1 else node_name
        return re.sub(r"[^A-Za-z0-9_.\[\]-]+", "_", label).strip("_.-") or "test"

    def prepare_sandbox(self, path: Path) -> None:
        """Create an empty sandbox directly below the session root.

        :param path: Directory for this test item.
        """

        resolved = path.resolve()
        owner = self.sandbox_root
        if resolved.parent != owner or resolved == self.sandbox_root:
            raise RuntimeConfigError(f"Refusing to clean unsafe sandbox path: {resolved}")
        if len(os.fsencode(path.name)) > os.pathconf(owner, "PC_NAME_MAX"):
            raise RuntimeConfigError(f"Sandbox name exceeds the filesystem component limit: {path.name!r}")
        if resolved.exists():
            shutil.rmtree(resolved)
        resolved.mkdir(parents=True)

    def requirement_failure(self, requirements: dict[str, Any]) -> str | None:
        """Return why a replay should be skipped, or None when it can run."""

        for program in requirements.get("programs", []):
            if shutil.which(str(program)) is None:
                return f"Required program is unavailable: {program}"

        for feature in requirements.get("ats_features", []):
            if not self.features.get(feature):
                return f"ATS was built without {feature}"

        plugin_dir = Path(self.layout["PLUGINDIR"])
        for plugin in requirements.get("plugins", []):
            if not (plugin_dir / plugin).is_file():
                return f"ATS plugin is not installed: {plugin}"

        minimum_openssl = requirements.get("openssl")
        if minimum_openssl:
            output = subprocess.check_output(["openssl", "version"], text=True)
            if version_tuple(output) < version_tuple(str(minimum_openssl)):
                return f"OpenSSL {minimum_openssl} or newer is required"

        minimum_verifier = requirements.get("proxy_verifier")
        if minimum_verifier:
            output = subprocess.check_output([self.verifier_bin / "verifier-client", "--version"], text=True)
            if version_tuple(output) < version_tuple(str(minimum_verifier)):
                return f"Proxy Verifier {minimum_verifier} or newer is required"

        curl_requirements = requirements.get("curl_features", [])
        if curl_requirements:
            curl_output = subprocess.check_output(["curl", "--version"], text=True).lower()
            for feature in curl_requirements:
                if str(feature).lower() not in curl_output:
                    return f"curl does not provide {feature}"
        return None

    def resolve_artifact(self, test_directory: Path, value: str) -> Path:
        """Resolve a source or build artifact referenced by replay metadata."""

        variables = {
            "AtsTestPluginsDir": self.test_plugins,
            "ATS_TEST_PLUGINS_DIR": self.test_plugins,
            "AtsBuildUraniumTestsDir": self.build_uranium_tests,
            "RepoDir": self.repository_root,
        }
        expanded = re.sub(
            r"\{([A-Za-z_][A-Za-z0-9_]*)\}",
            lambda match: str(variables.get(match.group(1), match.group(0))),
            value,
        )
        candidate = Path(os.path.expandvars(expanded))
        if candidate.is_absolute():
            return candidate
        candidates = [test_directory / candidate]
        uranium_source = self.repository_root / "tests" / "uranium_tests"
        if test_directory.is_relative_to(uranium_source):
            candidates.append(self.build_uranium_tests / test_directory.relative_to(uranium_source) / candidate)
        candidates.append(self.build_uranium_tests / candidate)
        return next((path for path in candidates if path.exists()), candidates[-1])
