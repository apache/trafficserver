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
"""Shared operations for native configuration-reload scenarios."""

from typing import Any
import json
import os
import time

from tools.uranium.services import ATS, CommandResult


def rpc(ats: ATS, method: str, params: object | None = None, *, request_id: str = "1") -> dict[str, Any]:
    """Invoke one JSON-RPC method and decode its response.

    :param ats: Running Traffic Server instance.
    :param method: JSON-RPC method name.
    :param params: Optional method parameters.
    :param request_id: JSON-RPC request identifier.
    """

    request: dict[str, object] = {"jsonrpc": "2.0", "id": request_id, "method": method}
    if params is not None:
        request["params"] = params
    result = ats.rpc(request)
    assert result.returncode == 0, result.output
    return json.loads(result.stdout)


def require_command(result: CommandResult, *contains: str, excludes: tuple[str, ...] = (), return_code: int = 0) -> str:
    """Require a command's exit status and its expected output fragments.

    :param result: Completed command result.
    :param contains: Text fragments that must appear in combined output.
    :param excludes: Text fragments forbidden in combined output.
    :param return_code: Exact expected command status.
    """

    assert result.returncode == return_code, result.output
    for fragment in contains:
        assert fragment in result.output, result.output
    for fragment in excludes:
        assert fragment not in result.output, result.output
    return result.output


def wait_for_status(
    ats: ATS,
    token: str,
    *contains: str,
    excludes: tuple[str, ...] = (),
    extra_arguments: tuple[str, ...] = (),
    timeout: float = 20,
    return_code: int = 0,
) -> str:
    """Wait for one reload status to satisfy an output contract.

    :param ats: Running Traffic Server instance.
    :param token: Reload token supplied to ``traffic_ctl``.
    :param contains: Text fragments that must all appear.
    :param excludes: Text fragments forbidden from the final output.
    :param extra_arguments: Additional ``config status`` arguments.
    :param timeout: Maximum number of seconds to wait.
    :param return_code: Exact expected ``config status`` exit status: 2 for a reload that failed.
    """

    deadline = time.monotonic() + timeout
    output = ""
    status = None
    while time.monotonic() < deadline:
        result = ats.traffic_ctl("config", "status", "-t", token, *extra_arguments)
        output = result.output
        status = result.returncode
        if (
            status == return_code
            and root_task_status(ats, token) in TERMINAL_STATUSES
            and all(fragment in output for fragment in contains)
            and all(fragment not in output for fragment in excludes)
        ):
            return output
        time.sleep(0.2)
    raise AssertionError(f"Reload {token!r} did not reach the expected status (last exit {status}):\n{output}")


TERMINAL_STATUSES = frozenset(("success", "fail", "timeout"))


def root_task_status(ats: ATS, token: str) -> str | None:
    """Return the status of one reload's root task, or None if it is unknown.

    :param ats: Running Traffic Server instance.
    :param token: Reload token supplied to ``traffic_ctl``.
    """

    response = rpc(ats, "get_reload_config_status", {"token": token})
    tasks = response.get("result", {}).get("tasks", [])
    return tasks[0].get("status") if tasks else None


def wait_for_reload(ats: ATS, token: str, timeout: float = 30, *, after_log: str | None = None) -> str:
    """Wait for one reload's root task to finish and return its status.

    A root task that already succeeded returns to ``in_progress`` when a
    handler reserves a late subtask, so callers expecting one should pass the
    diagnostic that reports the reservation as @a after_log.

    :param ats: Running Traffic Server instance.
    :param token: Reload token supplied to ``traffic_ctl``.
    :param timeout: Maximum number of seconds to wait.
    :param after_log: traffic.out text that must appear before the root status is trusted.
    """

    deadline = time.monotonic() + timeout
    status = None
    while after_log is not None and after_log not in ats.traffic_out.read_text(errors="replace"):
        if time.monotonic() >= deadline:
            raise AssertionError(f"Reload {token!r} never logged {after_log!r}")
        time.sleep(0.2)
    while time.monotonic() < deadline:
        status = root_task_status(ats, token)
        if status in TERMINAL_STATUSES:
            return status
        time.sleep(0.2)
    raise AssertionError(f"Reload {token!r} did not finish; root task status is {status!r}")


def reload_task_statuses(ats: ATS, token: str) -> dict[str, str]:
    """Map every task in one reload's tree to its reported status.

    Tasks are keyed by description and by the basename of their filename, so
    either ``virtualhost`` or ``sni.yaml`` style names can be looked up.

    :param ats: Running Traffic Server instance.
    :param token: Reload token supplied to ``traffic_ctl``.
    """

    response = rpc(ats, "get_reload_config_status", {"token": token})
    assert "error" not in response, response
    statuses: dict[str, str] = {}
    pending = list(response.get("result", {}).get("tasks", [])[:1])
    while pending:
        task = pending.pop()
        for field in ("description", "filename"):
            value = task.get(field)
            if value and value != "<none>":
                statuses.setdefault(os.path.basename(value), task.get("status", "unknown"))
        pending.extend(task.get("sub_tasks", []))
    return statuses
