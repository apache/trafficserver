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
"""Inbound HTTP/2 SETTINGS frames over max_settings_frames_per_minute get GOAWAY ENHANCE_YOUR_CALM."""

import sys
from pathlib import Path

from tools.uranium.services import ATSFactory, ServiceFactory, wait_for_metric

CLIENT = Path(__file__).parent / "clients" / "h2_settings_flood.py"
LIMIT = 3
METRIC = "proxy.process.http2.max_settings_frames_per_minute_exceeded"


def test_h2_settings_frame_limit(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """At the limit ATS ACKs every SETTINGS frame; one frame over it, ATS closes with ENHANCE_YOUR_CALM and counts it.

    :param ats_factory: Proxy factory.
    :param services: Client factory.
    """
    ats = ats_factory.create("ts", enable_tls=True)
    ats.add_default_ssl_files()
    ats.records.update({"proxy.config.http2.max_settings_frames_per_minute": LIMIT})
    ats.remap_config.add_line("map / http://127.0.0.1:1")
    # The over-limit connection error is logged at ERROR level; it is the behavior under test.
    ats.allow_errors(r"HTTP/2 connection error code=0x0b .* too frequent SETTINGS frames")
    ats.start()

    # The preface's SETTINGS counts toward the limit, so a burst of LIMIT - 1 more reaches it.
    for name, count, expect in (("at-limit", LIMIT - 1, "acks"), ("over-limit", LIMIT, "calm")):
        # run() raises unless the client saw the expected answer.
        services.process(
            f"client-{name}", [sys.executable, CLIENT, str(ats.https_port), "--count", str(count), "--expect", expect]
        ).run(timeout=20)
    # Only the over-limit connection counts.
    wait_for_metric(ats, METRIC, 1)
