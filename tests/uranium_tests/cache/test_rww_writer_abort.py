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
"""Verify a read-while-writer reader survives its writer's client disconnecting."""

from pathlib import Path
import sys

from tools.uranium.services import ATS, ATSFactory, ProcessService, ServiceFactory

TEST_DIRECTORY = Path(__file__).parent
WRITER_HOST = "rww-writer.example.com"
READER_HOST = "rww-reader.example.com"
BODY_SIZE = 10 * 1024 * 1024
# More than one cache fragment, so the reader can attach before the write completes.
FIRST_PART_SIZE = 2 * 1024 * 1024
ORIGIN_PAUSE_SECONDS = 4
REQUEST_RECEIVED = "Received request"
SENDING_REST = "Sending the rest of the body"
READ_PART_MARKER = "Holding the response after body bytes:"


def configure_origin(services: ServiceFactory, port: int) -> ProcessService:
    """Create the origin that pauses partway through the body.

    :param services: Factory for bespoke support processes.
    :param port: TCP port on which the origin listens.
    """

    return services.process(
        "origin",
        (
            sys.executable,
            TEST_DIRECTORY / "rww_paced_origin.py",
            str(port),
            "--body-size",
            str(BODY_SIZE),
            "--first-part-size",
            str(FIRST_PART_SIZE),
            "--pause",
            str(ORIGIN_PAUSE_SECONDS),
        ),
        ready_port=port,
    )


def configure_ats(ats_factory: ATSFactory, origin_port: int) -> ATS:
    """Map both hosts to one cache key, with read-while-writer only on the reader's rule.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param origin_port: Port of the paced origin.
    """

    ats = ats_factory.create("ts", enable_cache=True)
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "http|cache_read_agg",
            "proxy.config.cache.enable_read_while_writer": 0,
            "proxy.config.cache.read_while_writer.max_retries": 30,
            # The writer's client disconnects well below this threshold.
            "proxy.config.http.background_fill_completed_threshold": 0.5,
            "proxy.config.http.background_fill_active_timeout": 0,
        }
    )
    ats.remap_config.add_line(f"map http://{WRITER_HOST}/ http://127.0.0.1:{origin_port}/")
    ats.remap_config.add_line(
        f"map http://{READER_HOST}/ http://127.0.0.1:{origin_port}/ @plugin=conf_remap.so"
        " @pparam=proxy.config.cache.enable_read_while_writer=1"
        " @pparam=proxy.config.http.background_fill_completed_threshold=0"
    )
    return ats


def configure_client(services: ServiceFactory, name: str, ats: ATS, host: str, *extra_args: str) -> ProcessService:
    """Create a client that requests the shared object through the remap rule for ``host``.

    :param services: Factory for bespoke support processes.
    :param name: Name of the client process.
    :param ats: Traffic Server instance to send the request to.
    :param host: Host header selecting the remap rule.
    :param extra_args: Additional arguments for the client script.
    """

    return services.process(
        name,
        (sys.executable, TEST_DIRECTORY / "rww_client.py", str(ats.http_port), host, "/object", *extra_args),
    )


def test_rww_reader_survives_writer_client_abort(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """The writer completes the fill for a reader whose rule allows read-while-writer.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin and client processes.
    """
    origin_port = services.allocate_port()
    origin = configure_origin(services, origin_port)
    ats = configure_ats(ats_factory, origin_port)
    writer = configure_client(services, "writer", ats, WRITER_HOST, "--abort-after", str(FIRST_PART_SIZE))
    reader = configure_client(services, "reader", ats, READER_HOST)

    origin.start()
    ats.start()
    writer.start()
    origin.wait_for_output(REQUEST_RECEIVED)
    reader.start()

    # The reader gets the response header only after it attaches to the cache write.
    reader.wait_for_output(r"^HTTP/1\.1 200 ")
    writer.wait_for_output(READ_PART_MARKER)
    assert SENDING_REST not in origin.output, "the writer must disconnect before the fill would finish anyway"
    writer.stop()

    reader_result = reader.wait(timeout=20)
    assert reader_result.returncode == 0, reader_result.output
    assert f"BODY_BYTES={BODY_SIZE}" in reader_result.output
    assert origin.output.count(REQUEST_RECEIVED) == 1, origin.output
