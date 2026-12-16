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
"""Collect ``*.test.yaml`` Proxy Verifier files as pytest items."""

from __future__ import annotations

from collections.abc import Callable, Generator, Iterator, Sequence
from pathlib import Path
from typing import Any, Protocol
import os
import shutil
import sys
import fcntl
import zlib

import pytest

from .config import ReplayConfigError, ReplaySpec
from .process import ProcessError
from .replay import ReplaySkip, ReplayTest
from .runtime import PORT_COUNTER_NAME, PORT_RANGE_FIRST, PORT_RESERVATIONS_NAME, TestRuntime
from .services.ats import ATS, ATSFactory
from .services.ats_config import ATSConfigError
from .services.context import ProceduralContext
from .services.curl import Curl
from .services.service_factory import ServiceFactory


class MarkableItem(Protocol):
    """Describe the marker operations used by manual-test selection."""

    def get_closest_marker(self, name: str) -> pytest.Mark | None:
        """Return the nearest marker named @a name."""

    def add_marker(self, marker: str | pytest.MarkDecorator, append: bool = True) -> None:
        """Attach @a marker to this item."""


# pytest.Config attribute caching the TestRuntime that get_runtime() builds.
RUNTIME_CACHE_NAME = "_uranium_test_runtime"
# Teardown-report user property naming the ports a failed test kept.
KEPT_PORTS_PROPERTY = "uranium_kept_ports"
KEPT_PORTS_PLUGIN_NAME = "uranium-kept-ports"


def pytest_addoption(parser: pytest.Parser) -> None:
    """Register ATS Uranium test runtime paths."""

    group = parser.getgroup("ATS Uranium tests")
    group.addoption("--ats-bin", help="Directory containing installed ATS executables")
    group.addoption("--proxy-verifier-bin", help="Directory containing verifier-client and verifier-server")
    group.addoption("--build-root", help="ATS build directory containing test plugins")
    group.addoption("--sandbox", help="Directory for isolated test process trees")
    group.addoption("--keep-sandboxes", action="store_true", help="Keep sandboxes for successful Uranium tests")
    group.addoption("--urtest-shard-index", type=int, help="Zero-based CI shard to collect")
    group.addoption("--urtest-shard-count", type=int, help="Total number of CI shards")
    group.addoption("--curl-uds", action="store_true", help="Run supported Uranium tests with curl Unix sockets")
    group.addoption(
        "--run-manual",
        action="store_true",
        help="Run Uranium tests marked manual; they are skipped by default",
    )


def pytest_configure(config: pytest.Config) -> None:
    """Register the replay marker used for selection."""

    config.addinivalue_line("markers", "uranium_replay: Uranium test driven by a Proxy Verifier replay file")
    config.addinivalue_line("markers", "uranium_procedural: Uranium test written as a pytest function")
    config.addinivalue_line("markers", "manual: Uranium test run only when --run-manual is passed")
    config.addinivalue_line("markers", "serial: Uranium test that must run without parallel peers")
    config.addinivalue_line("markers", "uranium_sandbox_collision: Uranium test whose sandbox name is not unique")
    if getattr(config.option, "numprocesses", None) and getattr(config.option, "dist", None) == "load":
        config.option.dist = "loadgroup"
    config.pluginmanager.register(KeptPortsReport(), KEPT_PORTS_PLUGIN_NAME)


def pytest_collect_file(file_path: Path, parent: pytest.Collector) -> pytest.File | None:
    """Collect direct replay files; pytest collects procedural Python normally."""

    if file_path.name.endswith((".test.yaml", ".test.yml")):
        return ReplayFile.from_parent(parent, path=file_path)
    return None


def pytest_sessionstart(session: pytest.Session) -> None:
    """Reserve the sandbox root for this controller and all of its workers.

    :param session: Pytest session whose controller owns the root lock.
    """

    config = session.config
    if hasattr(config, "workerinput"):
        return
    root = config.getoption("sandbox") or os.environ.get("ATS_URTEST_SANDBOX")
    if not root:
        return
    directory = Path(root).resolve()
    directory.mkdir(parents=True, exist_ok=True)
    lock = (directory / ".session-lock").open("a+")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        lock.close()
        raise pytest.UsageError(f"Uranium sandbox is already in use: {directory}. Choose a different --sandbox.") from None
    except OSError as error:
        lock.close()
        raise pytest.UsageError(f"Cannot lock Uranium sandbox {directory}: {error}. Choose a different --sandbox.") from None
    config.add_cleanup(lock.close)
    (directory / PORT_COUNTER_NAME).write_text(str(PORT_RANGE_FIRST - 1))
    (directory / PORT_RESERVATIONS_NAME).unlink(missing_ok=True)


def pytest_collection_modifyitems(config: pytest.Config, items: list[pytest.Item]) -> None:
    """Apply serial scheduling, UDS exclusions, and zero-based CI sharding."""

    _mark_manual_tests(items, enabled=config.getoption("run_manual"))
    sandbox_owners: dict[str, pytest.Item] = {}
    for item in items:
        if item.path.name.startswith("test_") and "uranium_tests" in item.path.parts:
            item.add_marker("uranium_procedural")
        if isinstance(item, ReplayItem) or item.get_closest_marker("uranium_procedural"):
            name = TestRuntime.sandbox_name(item.nodeid)
            if owner := sandbox_owners.get(name):
                message = (
                    f"Uranium sandbox name {name!r} is shared by {owner.nodeid} and {item.nodeid}. "
                    "Give these tests distinct names so they cannot overwrite each other's artifacts."
                )
                print(message, file=sys.stderr, flush=True)
                # A UsageError raised in an xdist worker crashes the controller, so fail the items instead.
                if not hasattr(config, "workerinput"):
                    raise pytest.UsageError(message)
                for colliding in (owner, item):
                    colliding.add_marker(pytest.mark.uranium_sandbox_collision(message))
                continue
            sandbox_owners[name] = item
        if _is_serial_test(Path(item.path)):
            item.add_marker("serial")
            item.add_marker(pytest.mark.xdist_group("ats_serial"))

    selected = items
    deselected: list[pytest.Item] = []
    if config.getoption("curl_uds"):
        unsupported = {"h2", "tls", "tls_hooks"}
        selected, rejected = _partition_items(
            selected,
            lambda item: not _is_below_uranium_directory(item, unsupported),
        )
        deselected.extend(rejected)

    shard_index = config.getoption("urtest_shard_index")
    shard_count = config.getoption("urtest_shard_count")
    if (shard_index is None) != (shard_count is None):
        raise pytest.UsageError("--urtest-shard-index and --urtest-shard-count must be provided together")
    if shard_count is not None:
        if shard_count <= 0 or shard_index < 0 or shard_index >= shard_count:
            raise pytest.UsageError("ATS shard values must satisfy 0 <= index < count")
        # Hash the test id rather than its sorted position, so adding or
        # removing a test never moves other tests to a different shard.
        selected, rejected = _partition_items(
            selected,
            lambda item: zlib.crc32(item.nodeid.encode()) % shard_count == shard_index,
        )
        deselected.extend(rejected)

    if deselected:
        config.hook.pytest_deselected(items=deselected)
    regular_items = [item for item in selected if item.get_closest_marker("serial") is None]
    serial_items = sorted(
        (item for item in selected if item.get_closest_marker("serial") is not None),
        key=lambda item: ("tls_conn_timeout" not in item.name, item.nodeid),
    )
    items[:] = regular_items + serial_items


def pytest_runtest_setup(item: pytest.Item) -> None:
    """Fail tests whose sandbox would be shared with another collected test.

    :param item: Pytest item about to run.
    """

    if marker := item.get_closest_marker("uranium_sandbox_collision"):
        pytest.fail(marker.args[0], pytrace=False)


@pytest.hookimpl(wrapper=True)
def pytest_runtest_makereport(
    item: pytest.Item,
    call: pytest.CallInfo[None],
) -> Generator[None, pytest.TestReport, pytest.TestReport]:
    """Discard successful Uranium sandboxes and settle the test's ports after fixture teardown.

    :param item: Pytest item whose phase just completed.
    :param call: Result information for the completed pytest phase.
    """

    report = yield
    try:
        _update_sandbox_retention(item, report)
    finally:
        _settle_ports(item, report)
    return report


def _settle_ports(item: pytest.Item, report: pytest.TestReport) -> None:
    """Return a test's ports to the pool after its teardown, or keep them if the test failed.

    A test with no failed phase returns its ports, and so do a skip and a
    non-strict xpass. A test that failed any phase, or an xfail, whose body
    raised, keeps them for the rest of the session: replays stop their
    processes in the call phase and procedural tests in teardown, and a failed
    stop can leave a process holding a port. The kept ports go on the teardown
    report so the terminal summary can name them.

    :param item: Pytest item whose phase just completed.
    :param report: Report for the item's current setup, call, or teardown phase.
    """

    if report.failed or (report.skipped and hasattr(report, "wasxfail")):
        setattr(item, "_uranium_ports_failed", True)
    if report.when != "teardown" or (runtime := getattr(item.config, RUNTIME_CACHE_NAME, None)) is None:
        return
    if not getattr(item, "_uranium_ports_failed", False):
        runtime.release_ports()
    elif kept := runtime.keep_ports():
        report.user_properties = [*report.user_properties, (KEPT_PORTS_PROPERTY, kept)]


class KeptPortsReport:
    """Collect the ports failed and xfailed tests kept and list them at the end of the session.

    It runs on the xdist controller as well as without xdist, since the
    teardown report carries the ports from the worker.
    """

    def __init__(self) -> None:
        self.kept: list[tuple[str, list[int]]] = []

    def pytest_runtest_logreport(self, report: pytest.TestReport) -> None:
        """Record the ports a failed or xfailed test kept.

        :param report: Report for one phase of one test, from this process or an xdist worker.
        """

        if report.when != "teardown":
            return
        for name, value in report.user_properties:
            if name == KEPT_PORTS_PROPERTY:
                self.kept.append((report.nodeid, list(value)))

    def pytest_terminal_summary(self, terminalreporter: pytest.TerminalReporter) -> None:
        """Name each failed or xfailed test whose ports stay reserved for the rest of the session.

        :param terminalreporter: Terminal reporter of the controller or the only process.
        """

        if not self.kept:
            return
        terminalreporter.section("Uranium ports kept by failed and xfailed tests")
        for nodeid, ports in self.kept:
            terminalreporter.line(f"{nodeid}: {' '.join(str(port) for port in ports)}")


def _update_sandbox_retention(item: pytest.Item, report: pytest.TestReport) -> None:
    """Retain one Uranium sandbox only when any test phase failed.

    :param item: Pytest item that owns the sandbox.
    :param report: Report for the item's current setup, call, or teardown phase.
    """

    is_replay = isinstance(item, ReplayItem)
    is_procedural = item.get_closest_marker("uranium_procedural") is not None
    if not is_replay and not is_procedural:
        return
    if item.config.getoption("keep_sandboxes"):
        return
    if report.failed:
        setattr(item, "_uranium_sandbox_failed", True)
    if report.when != "teardown" or getattr(item, "_uranium_sandbox_failed", False):
        return

    runtime = get_runtime(item.config)
    shutil.rmtree(runtime.item_sandbox(item.nodeid), ignore_errors=True)


def _mark_manual_tests(items: Sequence[MarkableItem], *, enabled: bool) -> None:
    """Skip explicitly opt-in tests unless @a enabled is true."""

    if enabled:
        return
    for item in items:
        if marker := item.get_closest_marker("manual"):
            detail = marker.kwargs.get("reason") or "manual Uranium test"
            reason = f"{detail}; pass --run-manual to execute it"
            item.add_marker(pytest.mark.skip(reason=reason))


class ReplayFile(pytest.File):
    """Represent one directly collected replay file."""

    def collect(self) -> Iterator[pytest.Item]:
        """Load collection metadata and yield one test item."""

        try:
            specs = ReplaySpec.load_all(Path(self.path))
        except ReplayConfigError as error:
            raise self.CollectError(str(error)) from error
        for spec in specs:
            suffix = ".test.yaml" if spec.path.name.endswith(".test.yaml") else ".test.yml"
            name = spec.path.name.removesuffix(suffix)
            if spec.variant_name is not None:
                name += f"-{spec.variant_name}"
            item = ReplayItem.from_parent(self, name=name, spec=spec)
            item.add_marker("uranium_replay")
            if manual := spec.urtest.get("manual"):
                marker = pytest.mark.manual if manual is True else pytest.mark.manual(reason=str(manual))
                item.add_marker(marker)
            yield item


class ReplayItem(pytest.Item):
    """Execute one replay file as a pytest test item."""

    def __init__(self, *, spec: ReplaySpec, **kwargs: Any) -> None:
        super().__init__(**kwargs)
        self.spec = spec

    def runtest(self) -> None:
        """Run this item's replay lifecycle."""

        runtime = get_runtime(self.config)
        with runtime.execution_lock(is_exclusive=False):
            try:
                ReplayTest(self.spec, runtime, self.nodeid).run()
            except ReplaySkip as reason:
                pytest.skip(str(reason))

    def repr_failure(self, excinfo: pytest.ExceptionInfo[BaseException], style: str | None = None) -> str:
        """Present system-test failures without pytest's internal collector frames."""

        if isinstance(excinfo.value, (AssertionError, ATSConfigError, ProcessError, ReplayConfigError)):
            return str(excinfo.value)
        return super().repr_failure(excinfo, style=style)

    def reportinfo(self) -> tuple[Path, int, str]:
        """Identify the replay file in pytest reports."""

        return self.spec.path, 0, self.spec.description


def get_runtime(config: pytest.Config) -> TestRuntime:
    """Build and cache the runtime selected by pytest command-line options."""

    cached = getattr(config, RUNTIME_CACHE_NAME, None)
    if cached is not None:
        return cached

    repository_root = Path(__file__).resolve().parents[3]
    values = {
        "ats_bin": config.getoption("ats_bin") or os.environ.get("ATS_BIN"),
        "verifier_bin": config.getoption("proxy_verifier_bin") or os.environ.get("PROXY_VERIFIER_BIN"),
        "build_root": config.getoption("build_root") or os.environ.get("ATS_BUILD_ROOT"),
        "sandbox": config.getoption("sandbox") or os.environ.get("ATS_URTEST_SANDBOX"),
    }
    missing = [name for name, value in values.items() if not value]
    if missing:
        raise pytest.UsageError("ATS Uranium tests require " + ", ".join(f"--{name.replace('_', '-')}" for name in missing))
    runtime = TestRuntime.create(
        repository_root=repository_root,
        build_root=Path(values["build_root"]),
        ats_bin=Path(values["ats_bin"]),
        verifier_bin=Path(values["verifier_bin"]),
        sandbox_root=Path(values["sandbox"]),
    )
    setattr(config, RUNTIME_CACHE_NAME, runtime)
    return runtime


@pytest.fixture(scope="session")
def uranium_test_runtime(pytestconfig: pytest.Config) -> TestRuntime:
    """Provide installed ATS paths and capabilities to handwritten tests."""

    return get_runtime(pytestconfig)


@pytest.fixture
def procedural_context(
    uranium_test_runtime: TestRuntime,
    request: pytest.FixtureRequest,
) -> Iterator[ProceduralContext]:
    """Own the execution lock and sandbox for a native procedural test."""

    is_serial = request.node.get_closest_marker("serial") is not None
    with uranium_test_runtime.execution_lock(is_exclusive=is_serial):
        yield ProceduralContext.create(
            uranium_test_runtime,
            request.node.nodeid,
            Path(request.node.path),
            use_uds=request.config.getoption("curl_uds"),
        )


@pytest.fixture
def ats_factory(procedural_context: ProceduralContext) -> Iterator[ATSFactory]:
    """Create Traffic Server instances with fixture-owned cleanup."""

    factory = ATSFactory(procedural_context)
    try:
        yield factory
    finally:
        factory.close()


@pytest.fixture
def ats(ats_factory: ATSFactory) -> ATS:
    """Provide one configured Traffic Server with fixture-owned cleanup."""

    return ats_factory.create("ats")


@pytest.fixture
def curl(procedural_context: ProceduralContext) -> Curl:
    """Provide a curl client rooted in this test's sandbox."""

    return Curl(
        procedural_context.run_directory,
        use_uds=procedural_context.use_uds,
    )


@pytest.fixture
def services(procedural_context: ProceduralContext) -> Iterator[ServiceFactory]:
    """Create support processes with fixture-owned cleanup."""

    factory = ServiceFactory(procedural_context)
    try:
        yield factory
    finally:
        factory.close()


def _partition_items(
    items: list[pytest.Item], predicate: Callable[[pytest.Item], bool]
) -> tuple[list[pytest.Item], list[pytest.Item]]:
    """Split collected items while preserving their order."""

    selected = []
    rejected = []
    for item in items:
        (selected if predicate(item) else rejected).append(item)
    return selected, rejected


def _is_below_uranium_directory(item: pytest.Item, directories: set[str]) -> bool:
    """Return whether an item is in a curl-UDS-incompatible directory."""

    parts = item.path.parts
    try:
        uranium_index = parts.index("uranium_tests")
    except ValueError:
        return False
    return uranium_index + 1 < len(parts) and parts[uranium_index + 1] in directories


def _is_serial_test(test_path: Path) -> bool:
    """Read the existing list of tests that require exclusive execution."""

    tests_root = Path(__file__).resolve().parents[2]
    try:
        relative = test_path.resolve().relative_to(tests_root / "uranium_tests").as_posix()
    except ValueError:
        return False
    serial_file = tests_root / "serial_tests.txt"
    entries = {line.strip() for line in serial_file.read_text().splitlines() if line.strip() and not line.lstrip().startswith("#")}
    return relative in entries
