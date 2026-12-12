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

import re
import time

from tools.uranium.services import ATS, wait_for_file_lines
from uranium_tests.lib.jsonrpc import Request

_HOST = "origin.example.com"
_HOST_RE = re.escape(_HOST)


def _set_status(ats: ATS, operation: str, reason: str | None = None, down_time: int = 0) -> None:
    """Mark the test host up or down through JSON-RPC.

    :param ats: Traffic Server instance whose host status is changed.
    :param operation: ``up`` or ``down``.
    :param reason: Reason name to send, or None to leave the field out.
    :param down_time: Seconds the reason stays down; 0 means until marked up.
    """

    params: dict[str, object] = {"operation": operation, "host": [_HOST], "time": str(down_time)}
    if reason is not None:
        params["reason"] = reason
    result = ats.rpc(Request.admin_host_set_status(**params))

    assert result.returncode == 0, result.output


def test_host_status_reasons_logged(ats: ATS) -> None:
    """Up and down Notes name the requested reasons and what remains in effect.

    :param ats: Traffic Server instance whose diags.log is inspected.
    """

    ats.start()

    _set_status(ats, "down", "active")
    wait_for_file_lines(
        ats.diags_log, rf"Host {_HOST_RE} has been marked down, down_time: indefinitely, reasons: active, all reasons: active\.", 1
    )

    _set_status(ats, "down", "manual")
    wait_for_file_lines(
        ats.diags_log,
        rf"Host {_HOST_RE} has been marked down, down_time: indefinitely, reasons: manual, all reasons: active,manual\.",
        1,
    )

    # Clearing one of two reasons leaves the host down.
    _set_status(ats, "up", "active")
    wait_for_file_lines(ats.diags_log, rf"Host {_HOST_RE} is still down, cleared reasons: active, remaining reasons: manual\.", 1)

    # The host is no longer down for active, so this request clears nothing.
    _set_status(ats, "up", "active")
    wait_for_file_lines(ats.diags_log, rf"Host {_HOST_RE} is still down, cleared reasons: none, remaining reasons: manual\.", 1)

    _set_status(ats, "up", "manual")
    wait_for_file_lines(ats.diags_log, rf"Host {_HOST_RE} has been marked up, cleared reasons: manual\.", 1)

    # A request without a reason uses manual, so a later manual up clears it.
    _set_status(ats, "down")
    wait_for_file_lines(
        ats.diags_log, rf"Host {_HOST_RE} has been marked down, down_time: indefinitely, reasons: manual, all reasons: manual\.", 1
    )

    _set_status(ats, "up", "manual")
    wait_for_file_lines(ats.diags_log, rf"Host {_HOST_RE} has been marked up, cleared reasons: manual\.", 2)


def test_host_status_reason_expiry_logged(ats: ATS) -> None:
    """A reason whose down_time lapses is cleared and logged when the host is next looked up.

    :param ats: Traffic Server instance whose diags.log is inspected.
    """

    ats.start()

    _set_status(ats, "down", "manual")
    _set_status(ats, "down", "active", down_time=1)
    wait_for_file_lines(
        ats.diags_log,
        rf"Host {_HOST_RE} has been marked down, down_time: 1 seconds, reasons: active, all reasons: active,manual\.",
        1,
    )

    # Expiry is applied only when the host is looked up, so keep looking it up until the Note appears.
    expired = rf"Host {_HOST_RE} is still down, cleared reasons: active, remaining reasons: manual\."
    deadline = time.monotonic() + 10
    while not re.search(expired, ats.diags_log.read_text(errors="replace")):
        assert time.monotonic() < deadline, f"Expected {expired!r} in {ats.diags_log}"
        result = ats.rpc(Request.admin_host_get_status([_HOST]))

        assert result.returncode == 0, result.output
        time.sleep(0.5)
