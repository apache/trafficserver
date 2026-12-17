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
"""Unit tests for pytest collection behavior."""

from dataclasses import dataclass, field
from pathlib import Path
from types import SimpleNamespace
from typing import Any

import pytest
import errno
import socket
import fcntl
import os
import subprocess
import sys

from tools.uranium import plugin as uranium_plugin
from tools.uranium.plugin import (
    RUNTIME_CACHE_NAME,
    _mark_manual_tests,
    _update_sandbox_retention,
    pytest_collection_modifyitems,
    pytest_runtest_makereport,
    pytest_sessionstart,
)
from tools.uranium.runtime import PORT_COUNTER_NAME, PORT_RESERVATIONS_NAME
from tools.uranium.runtime import TestRuntime as UraniumRuntime


@pytest.mark.parametrize("workers", [0, 2])
def test_collision_diagnostic_reaches_terminal(tmp_path: Path, workers: int) -> None:
    """Show both conflicting tests even when collection happens in xdist workers.

    :param tmp_path: Temporary collection tree.
    :param workers: Number of subprocess workers, or zero for serial collection.
    """

    directory = tmp_path / "uranium_tests"
    directory.mkdir()
    for name in ("a", "b"):
        (directory / f"test_{name}.py").write_text("def test_duplicate():\n    pass\n")
    parent_sandbox = tmp_path / "parent-sandbox"
    parent_sandbox.mkdir()
    environment = {
        **os.environ,
        "PYTHONPATH": str(Path(__file__).parents[3]),
        "ATS_URTEST_SANDBOX": str(parent_sandbox),
    }
    # Model an enclosing test session whose sandbox must not be reused.
    with (parent_sandbox / ".session-lock").open("a+") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        result = subprocess.run(
            [
                sys.executable,
                "-m",
                "pytest",
                "-p",
                "tools.uranium.plugin",
                "--import-mode=importlib",
                "--sandbox",
                str(tmp_path / "child-sandbox"),
                "-n",
                str(workers),
                str(directory),
            ],
            cwd=tmp_path,
            env=environment,
            capture_output=True,
            text=True,
            timeout=30,
        )
    assert result.returncode != 0
    assert "INTERNALERROR" not in result.stdout + result.stderr
    assert "Give these tests distinct names" in result.stdout + result.stderr
    assert "test_a.py" in result.stdout + result.stderr
    assert "test_b.py" in result.stdout + result.stderr
    if workers:
        assert "2 errors" in result.stdout


def test_concurrent_session_cannot_enter_shared_sandbox(tmp_path: Path) -> None:
    """Reject a second controller before it can reset ports or delete artifacts.

    :param tmp_path: Temporary sandbox root held by the first session.
    """

    evidence = tmp_path / "retained-artifact"
    evidence.write_text("first session")
    environment = {**os.environ, "PYTHONPATH": str(Path(__file__).parents[3])}
    with (tmp_path / ".session-lock").open("a+") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        result = subprocess.run(
            [sys.executable, "-m", "pytest", "-p", "tools.uranium.plugin", "--sandbox", str(tmp_path), "--collect-only"],
            cwd=tmp_path,
            env=environment,
            capture_output=True,
            text=True,
            timeout=15,
        )
    assert result.returncode == 4
    assert "already in use" in result.stdout + result.stderr
    assert evidence.read_text() == "first session"


def test_unlockable_sandbox_reports_the_directory(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    """Report a filesystem that cannot lock the sandbox as a usage error.

    :param tmp_path: User-supplied sandbox stand-in.
    :param monkeypatch: Fixture simulating a filesystem without lock support.
    """

    def flock(*_args: Any) -> None:
        raise OSError(errno.ENOLCK, os.strerror(errno.ENOLCK))

    monkeypatch.setattr(fcntl, "flock", flock)
    config = SimpleNamespace(getoption=lambda name: str(tmp_path) if name == "sandbox" else None)
    with pytest.raises(pytest.UsageError, match=f"Cannot lock Uranium sandbox {tmp_path}"):
        pytest_sessionstart(SimpleNamespace(config=config))  # type: ignore[arg-type]


def test_duplicate_sandbox_names_fail_collection(monkeypatch: pytest.MonkeyPatch) -> None:
    """Reject colliding names before either test can erase the other's files.

    :param monkeypatch: Fixture isolating collection from serial-test metadata.
    """

    monkeypatch.setattr("tools.uranium.plugin._is_serial_test", lambda path: False)
    config = SimpleNamespace(getoption=lambda name: False)
    items = [
        SimpleNamespace(
            nodeid=f"uranium_tests/{directory}/test_example.py::test_example",
            path=Path(f"uranium_tests/{directory}/test_example.py"),
            add_marker=lambda marker: None,
            get_closest_marker=lambda name: name == "uranium_procedural",
        )
        for directory in ("first", "second")
    ]
    with pytest.raises(pytest.UsageError, match="Give these tests distinct names"):
        pytest_collection_modifyitems(config, items)


@dataclass
class FakeItem:
    """Record markers applied to one synthetic pytest item."""

    is_manual: bool
    manual_reason: str | None = None
    markers: list[Any] = field(default_factory=list)

    def get_closest_marker(self, name: str) -> pytest.Mark | None:
        """Return a marker only for manual synthetic items."""

        if name != "manual" or not self.is_manual:
            return None
        return pytest.mark.manual(reason=self.manual_reason).mark

    def add_marker(self, marker: Any, append: bool = True) -> None:
        """Record one marker added by the collection hook."""

        del append
        self.markers.append(marker)


def test_manual_tests_are_skipped_by_default() -> None:
    """Keep opt-in tests visible without executing them in normal runs."""

    manual = FakeItem(is_manual=True)
    regular = FakeItem(is_manual=False)

    _mark_manual_tests([manual, regular], enabled=False)

    assert [marker.mark.name for marker in manual.markers] == ["skip"]
    assert "--run-manual" in manual.markers[0].mark.kwargs["reason"]
    assert regular.markers == []


def test_manual_skip_preserves_the_marker_reason() -> None:
    """Explain why an opt-in scenario is excluded from normal runs."""

    manual = FakeItem(is_manual=True, manual_reason="requires root")

    _mark_manual_tests([manual], enabled=False)

    assert manual.markers[0].mark.kwargs["reason"] == "requires root; pass --run-manual to execute it"


def test_run_manual_enables_manual_tests() -> None:
    """Do not add a skip when the explicit opt-in flag is present."""

    manual = FakeItem(is_manual=True)

    _mark_manual_tests([manual], enabled=True)

    assert manual.markers == []


@pytest.mark.parametrize(
    ("did_fail", "keep_sandboxes", "is_retained"),
    ((False, False, False), (True, False, True), (False, True, True)),
)
def test_procedural_sandbox_retention_policy(
    monkeypatch: pytest.MonkeyPatch,
    tmp_path: Path,
    did_fail: bool,
    keep_sandboxes: bool,
    is_retained: bool,
) -> None:
    """Keep failed sandboxes and explicitly retained successful sandboxes.

    :param monkeypatch: Pytest fixture used to provide a synthetic runtime.
    :param tmp_path: Temporary directory containing the item sandbox.
    :param did_fail: Whether the synthetic call phase failed.
    :param keep_sandboxes: Whether successful sandboxes were explicitly requested.
    :param is_retained: Whether the sandbox should remain after teardown.
    """

    sandbox = tmp_path / "sandbox"
    sandbox.mkdir()

    class Runtime:
        """Return the sandbox owned by the synthetic item."""

        @staticmethod
        def item_sandbox(_nodeid: str) -> Path:
            """Return the item sandbox for one node identifier.

            :param _nodeid: Synthetic pytest node identifier.
            """

            return sandbox

    class Item:
        """Provide the pytest item attributes used by retention handling."""

        class Config:
            """Expose the sandbox-retention pytest option."""

            @staticmethod
            def getoption(name: str) -> bool:
                """Return the requested synthetic option value.

                :param name: Pytest option name being queried.
                """

                assert name == "keep_sandboxes"
                return keep_sandboxes

        config = Config()
        nodeid = "uranium_tests/example/test_example.py::test_example"

        @staticmethod
        def get_closest_marker(name: str) -> pytest.Mark | None:
            """Return the procedural marker requested by the hook.

            :param name: Marker name being queried.
            """

            return pytest.mark.uranium_procedural.mark if name == "uranium_procedural" else None

    monkeypatch.setattr("tools.uranium.plugin.get_runtime", lambda _config: Runtime())
    item = Item()
    call = type("Report", (), {"failed": did_fail, "when": "call"})()
    teardown = type("Report", (), {"failed": False, "when": "teardown"})()

    _update_sandbox_retention(item, call)  # type: ignore[arg-type]
    _update_sandbox_retention(item, teardown)  # type: ignore[arg-type]

    assert sandbox.exists() is is_retained


def _port_item(runtime: UraniumRuntime) -> SimpleNamespace:
    """Return a procedural item whose config carries @a runtime, as get_runtime() leaves it.

    :param runtime: Session runtime the hook finds on the pytest config.
    """

    config = SimpleNamespace(getoption=lambda name: False)
    setattr(config, RUNTIME_CACHE_NAME, runtime)
    return SimpleNamespace(
        config=config,
        nodeid="uranium_tests/example/test_example.py::test_example",
        get_closest_marker=lambda name: pytest.mark.uranium_procedural.mark if name == "uranium_procedural" else None,
    )


def _send_report(item: SimpleNamespace, phase: str, outcome: str) -> pytest.TestReport:
    """Send one phase's report through the plugin's makereport hook and return it.

    :param item: Item from _port_item().
    :param phase: setup, call, or teardown.
    :param outcome: passed, failed, or skipped.
    """

    report = pytest.TestReport(item.nodeid, ("test_example.py", 0, "test_example"), {}, outcome, None, phase)
    hook = pytest_runtest_makereport(item, SimpleNamespace(when=phase))  # type: ignore[arg-type]
    next(hook)
    with pytest.raises(StopIteration) as returned:
        hook.send(report)
    assert returned.value.value is report
    return report


def _run_phases(runtime: UraniumRuntime, failed_phase: str | None) -> int:
    """Allocate a port in setup and send every phase's report through the plugin's makereport hook.

    :param runtime: Session runtime the hook finds on the pytest config.
    :param failed_phase: Phase whose report fails, or None when the test passes.
    :return: The port the test allocated.
    """

    item = _port_item(runtime)
    port = runtime.allocate_port()
    for phase in ("setup", "call", "teardown"):
        _send_report(item, phase, "failed" if phase == failed_phase else "passed")
    return port


def _reserved_ports(root: Path) -> set[int]:
    """Return the ports the session reservation list holds.

    :param root: Session sandbox root.
    """

    return {int(line) for line in (root / PORT_RESERVATIONS_NAME).read_text().split()}


@pytest.fixture
def port_runtime(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> UraniumRuntime:
    """Provide a runtime with a fresh session port counter and every probed port free.

    :param tmp_path: Session sandbox root.
    :param monkeypatch: Treat every probed port as free.
    """

    monkeypatch.setattr(socket.socket, "bind", lambda *_args: None)
    (tmp_path / PORT_COUNTER_NAME).write_text("10000")
    return UraniumRuntime(tmp_path, tmp_path, tmp_path, tmp_path, tmp_path, {}, {})


def test_teardown_report_returns_the_ports_of_a_passed_test(port_runtime: UraniumRuntime, tmp_path: Path) -> None:
    """Hand a passed test's port to a later test once its teardown report goes through the hook.

    :param port_runtime: Runtime with a fresh port counter.
    :param tmp_path: Session sandbox root.
    """

    port = _run_phases(port_runtime, failed_phase=None)
    assert port not in _reserved_ports(tmp_path)
    (tmp_path / PORT_COUNTER_NAME).write_text(str(port - 1))
    assert port_runtime.allocate_port() == port


@pytest.mark.parametrize("failed_phase", ["setup", "call", "teardown"])
def test_failed_test_keeps_its_ports_for_the_session(port_runtime: UraniumRuntime, tmp_path: Path, failed_phase: str) -> None:
    """Never hand a failed test's port out again, even after a later test on the worker passes.

    :param port_runtime: Runtime with a fresh port counter.
    :param tmp_path: Session sandbox root.
    :param failed_phase: Phase whose report fails.
    """

    failed_port = _run_phases(port_runtime, failed_phase=failed_phase)
    assert _reserved_ports(tmp_path) == {failed_port}
    passed_port = _run_phases(port_runtime, failed_phase=None)
    assert _reserved_ports(tmp_path) == {failed_port}
    (tmp_path / PORT_COUNTER_NAME).write_text(str(failed_port - 1))
    assert port_runtime.allocate_port() == passed_port


def test_ports_settle_when_sandbox_cleanup_raises(
    port_runtime: UraniumRuntime, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """Return a passed test's ports even when sandbox cleanup raises, so the next test cannot carry them.

    :param port_runtime: Runtime with a fresh port counter.
    :param tmp_path: Session sandbox root.
    :param monkeypatch: Make sandbox cleanup raise.
    """

    item = _port_item(port_runtime)
    cleanup = uranium_plugin._update_sandbox_retention

    def fail_cleanup(cleaned: Any, report: pytest.TestReport) -> None:
        """Raise the way a broken sandbox cleanup would, for this test's item only.

        The outer session runs the same plugin, so its own items keep the real cleanup.

        :param cleaned: Item whose sandbox is being settled.
        :param report: Report for the item's current phase.
        """

        if cleaned is not item:
            cleanup(cleaned, report)
            return
        raise OSError(errno.EIO, "sandbox cleanup failed")

    monkeypatch.setattr(uranium_plugin, "_update_sandbox_retention", fail_cleanup)
    port = port_runtime.allocate_port()
    for phase in ("setup", "call", "teardown"):
        with pytest.raises(OSError, match="sandbox cleanup failed"):
            _send_report(item, phase, "passed")
    assert port not in _reserved_ports(tmp_path)
    assert port_runtime.keep_ports() == []


PORT_OUTCOME_TESTS = """
import pytest

from tools.uranium.plugin import RUNTIME_CACHE_NAME


@pytest.fixture
def port(request):
    allocated = getattr(request.config, RUNTIME_CACHE_NAME).allocate_port()
    with open(request.config.getoption("sandbox") + "/allocated", "a") as allocated_ports:
        allocated_ports.write(f"{request.node.name} {allocated}\\n")
    return allocated


@pytest.fixture
def broken(port):
    raise RuntimeError("setup failed")


def test_pass(port):
    pass


def test_skip(port):
    pytest.skip("skipped")


@pytest.mark.xfail(reason="expected")
def test_xfail(port):
    assert False


@pytest.mark.xfail(reason="expected")
def test_xpass(port):
    pass


@pytest.mark.xfail(reason="expected", strict=True)
def test_strict_xpass(port):
    pass


def test_fail(port):
    assert False


def test_failed_setup(broken):
    pass
"""

PORT_OUTCOME_CONFTEST = """
from pathlib import Path

from tools.uranium.plugin import RUNTIME_CACHE_NAME
from tools.uranium.runtime import TestRuntime


def pytest_configure(config):
    root = Path(config.getoption("sandbox"))
    setattr(config, RUNTIME_CACHE_NAME, TestRuntime(root, root, root, root, root, {}, {}))
"""


@pytest.mark.parametrize("workers", [0, 2])
def test_real_outcomes_decide_which_ports_are_kept(tmp_path: Path, workers: int) -> None:
    """Keep the ports of failures, errors, xfails and strict xpasses; return those of passes, skips and xpasses.

    :param tmp_path: Directory holding the inner test session and its sandbox.
    :param workers: Number of xdist workers, or zero for one process.
    """

    directory = tmp_path / "tests"
    directory.mkdir()
    (directory / "conftest.py").write_text(PORT_OUTCOME_CONFTEST)
    (directory / "test_outcomes.py").write_text(PORT_OUTCOME_TESTS)
    sandbox = tmp_path / "sandbox"
    result = subprocess.run(
        [
            sys.executable,
            "-m",
            "pytest",
            "-p",
            "tools.uranium.plugin",
            "--import-mode=importlib",
            "-p",
            "no:cacheprovider",
            "--sandbox",
            str(sandbox),
            "-n",
            str(workers),
            "-rA",
            str(directory),
        ],
        cwd=tmp_path,
        env={**os.environ, "PYTHONPATH": str(Path(__file__).parents[3])},
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )
    output = result.stdout + result.stderr
    assert "1 passed, 1 skipped, 1 xfailed, 1 xpassed" in output, output
    assert "2 failed" in output and "1 error" in output, output
    allocated = dict(line.split() for line in (sandbox / "allocated").read_text().splitlines())
    kept = {"test_xfail", "test_strict_xpass", "test_fail", "test_failed_setup"}
    assert set(allocated) == kept | {"test_pass", "test_skip", "test_xpass"}
    assert _reserved_ports(sandbox) == {int(allocated[name]) for name in kept}
    summary = output.split("Uranium ports kept by failed and xfailed tests", 1)[1]
    for name in kept:
        assert f"test_outcomes.py::{name}: {allocated[name]}" in summary, output
    for name in allocated.keys() - kept:
        assert f"::{name}:" not in summary, output


def _shard_membership(monkeypatch: pytest.MonkeyPatch, nodeids: list[str], shard_count: int) -> dict[str, int]:
    """Collect every shard and return the shard each test landed in.

    :param monkeypatch: Fixture isolating collection from serial-test metadata.
    :param nodeids: Test ids to distribute.
    :param shard_count: Number of CI shards.
    """

    monkeypatch.setattr("tools.uranium.plugin._is_serial_test", lambda path: False)
    membership: dict[str, int] = {}
    for shard_index in range(shard_count):
        options = {"urtest_shard_index": shard_index, "urtest_shard_count": shard_count}
        config = SimpleNamespace(
            getoption=lambda name, options=options: options.get(name, False),
            hook=SimpleNamespace(pytest_deselected=lambda items: None),
        )
        items = [
            SimpleNamespace(
                nodeid=nodeid,
                name=nodeid,
                path=Path("framework/example.py"),
                add_marker=lambda marker: None,
                get_closest_marker=lambda name: None,
            )
            for nodeid in nodeids
        ]
        pytest_collection_modifyitems(config, items)
        for item in items:
            assert item.nodeid not in membership, f"{item.nodeid} was collected by two shards"
            membership[item.nodeid] = shard_index
    assert set(membership) == set(nodeids)
    return membership


def test_adding_a_test_does_not_move_other_tests_between_shards(monkeypatch: pytest.MonkeyPatch) -> None:
    """Keep each test in its shard when the suite grows.

    Rerunning one failed shard must rerun the test that failed. If adding an
    unrelated test moves existing tests to other shards, a rerun on a newer
    base can silently leave the failing test out.

    :param monkeypatch: Fixture isolating collection from serial-test metadata.
    """

    nodeids = [f"uranium_tests/area{index:03d}/case.test.yaml::case{index:03d}" for index in range(200)]
    before = _shard_membership(monkeypatch, nodeids, shard_count=3)
    # Sorts ahead of every existing id, the worst case for position-based shards.
    after = _shard_membership(monkeypatch, ["uranium_tests/aaa/new.test.yaml::new", *nodeids], shard_count=3)

    moved = [nodeid for nodeid in nodeids if before[nodeid] != after[nodeid]]
    assert moved == []
    # Every shard still gets a fair share of the work.
    assert all(list(after.values()).count(shard) > 40 for shard in range(3))
