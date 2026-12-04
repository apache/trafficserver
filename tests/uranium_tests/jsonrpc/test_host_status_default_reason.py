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

from pathlib import Path
import re

from tools.uranium.services import ATS, ServiceFactory
from tools.uranium.services.service_utils import wait_for_file_lines

from .config_reload_helpers import rpc

HOST = "parent.example.com"
DOWN_TIME = 3600


def get_status(ats: ATS) -> str:
    """Return the serialized status record of the test host.

    :param ats: Running Traffic Server instance.
    """

    response = rpc(ats, "admin_host_get_status", [HOST])
    statuses = response["result"]["statusList"]
    assert len(statuses) == 1, response
    return statuses[0]["status"]


def test_host_status_default_reason(ats: ATS, services: ServiceFactory) -> None:
    """A host marked down without a reason is down for the manual reason, and stays so after a restart.

    :param ats: Traffic Server instance whose run root is reused for the restart.
    :param services: Runs the restarted Traffic Server.
    """

    ats.start()
    response = rpc(ats, "admin_host_set_status", {"operation": "down", "host": [HOST], "time": str(DOWN_TIME)})
    assert "error" not in response, response

    status = get_status(ats)
    assert re.fullmatch(
        rf"HOST_STATUS_DOWN,ACTIVE:UP:0:0,LOCAL:UP:0:0,MANUAL:DOWN:[1-9]\d*:{DOWN_TIME},SELF_DETECT:UP:0", status
    ), status

    # The save is asynchronous.
    store = Path(ats.replace_placeholders("{RUNTIME_DIR}")) / "host_records.yaml"
    wait_for_file_lines(store, re.escape(status), 1)
    ats.stop()

    # The fixture can only be started once. Its environment selects the same run root, and so the same saved file.
    restarted = services.process(
        "restarted",
        [ats.run_directory / "bin" / "traffic_server"],
        environment=ats.environment,
        ready_port=ats.http_port,
    )
    restarted.start()
    assert get_status(ats) == status

    response = rpc(ats, "admin_host_set_status", {"operation": "up", "host": [HOST], "time": "0"})
    assert "error" not in response, response
    assert get_status(ats) == "HOST_STATUS_UP,ACTIVE:UP:0:0,LOCAL:UP:0:0,MANUAL:UP:0:0,SELF_DETECT:UP:0"
