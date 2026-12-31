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

import shlex

import pytest

from tools.uranium.services import ATS, ATSFactory, Curl, OriginServer, ServiceFactory

BODY = "lets go surfin now"
BLOCK_SIZE = 7
LAST_MODIFIED = "Fri, 07 Mar 2025 18:06:58 GMT"
OLDER = "Thu, 06 Mar 2025 18:06:58 GMT"
NEWER = "Sat, 08 Mar 2025 18:06:58 GMT"

VALIDATORS = {
    "strong": f'Etag: "current"\r\nLast-Modified: {LAST_MODIFIED}\r\n',
    "weak": 'Etag: W/"current"\r\n',
    "none": "",
}

WHOLE = ("200 OK", None, BODY)
UNSATISFIABLE = ("416 Requested Range Not Satisfiable", None, None)


def partial(first: int, last: int) -> tuple[str, str, str]:
    """Describe the 206 response for one satisfiable range.

    :param first: Offset of the first byte.
    :param last: Offset of the last byte.
    """

    return "206 Partial Content", f"bytes {first}-{last}/{len(BODY)}", BODY[first : last + 1]


def configure_origin(services: ServiceFactory) -> OriginServer:
    """Serve every block of one object per validator kind.

    :param services: Factory owning support services and their cleanup.
    """

    origin = services.origin("origin", lookup_key="{PATH}{%Range}")
    for path, validators in VALIDATORS.items():
        for first in range(0, len(BODY), BLOCK_SIZE):
            block = BODY[first : first + BLOCK_SIZE]
            origin.add_response(
                {"headers": (f"GET /{path} HTTP/1.1\r\nHost: origin\r\nRange: bytes={first}-{first + BLOCK_SIZE - 1}\r\n\r\n")},
                {
                    "headers": (
                        "HTTP/1.1 206 Partial Content\r\nConnection: close\r\nCache-Control: max-age=5000\r\n"
                        f"Content-Range: bytes {first}-{first + len(block) - 1}/{len(BODY)}\r\n{validators}\r\n"
                    ),
                    "body": block,
                },
            )
        origin.add_response(
            {"headers": f"GET /{path} HTTP/1.1\r\nHost: origin\r\nRange: bytes=49-55\r\n\r\n"},
            {
                "headers": (
                    "HTTP/1.1 416 Requested Range Not Satisfiable\r\nConnection: close\r\n"
                    f"Content-Range: bytes */{len(BODY)}\r\nContent-Length: 0\r\n\r\n"
                ),
                "body": "",
            },
        )
    # Block 0 still claims a length from before the object shrank.
    shrunk = "Connection: close\r\nCache-Control: max-age=5000\r\nEtag: \"current\"\r\n"
    origin.add_response(
        {"headers": f"GET /shrunk HTTP/1.1\r\nHost: origin\r\nRange: bytes=0-{BLOCK_SIZE - 1}\r\n\r\n"},
        {
            "headers": f"HTTP/1.1 206 Partial Content\r\n{shrunk}Content-Range: bytes 0-{BLOCK_SIZE - 1}/100\r\n\r\n",
            "body": BODY[:BLOCK_SIZE],
        },
    )
    origin.add_response(
        {"headers": "GET /shrunk HTTP/1.1\r\nHost: origin\r\nRange: bytes=49-55\r\n\r\n"},
        {"headers": "HTTP/1.1 416 Requested Range Not Satisfiable\r\nConnection: close\r\nContent-Length: 0\r\n\r\n", "body": ""},
    )
    return origin


def configure_ats(ats_factory: ATSFactory, *, _origin: OriginServer) -> ATS:
    """Configure slice with block 0 and with the first requested block as the reference.

    :param _origin: Test-local origin configured by the test.
    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    ats = ats_factory.create("ts")
    if not all(ats.plugin_exists(plugin) for plugin in ("slice.so", "cache_range_requests.so")):
        pytest.skip("slice.so and cache_range_requests.so are required")
    plugin = f"@plugin=slice.so @pparam=--blockbytes-test={BLOCK_SIZE}"
    crr = "@plugin=cache_range_requests.so"
    ats.remap_config.add_lines(
        (
            f"map http://slice/ http://127.0.0.1:{_origin.port}/ {plugin} {crr}",
            f"map http://relative/ http://127.0.0.1:{_origin.port}/ {plugin} @pparam=--ref-relative {crr}",
        )
    )
    return ats


def test_slice_if_range(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """A range is only honored when If-Range names the object slice is serving.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Transport-aware curl command runner.
    """
    _origin = configure_origin(services)
    _ats = configure_ats(ats_factory, _origin=_origin)
    _origin.start()
    _ats.start()

    cases = (
        ("strong", "bytes=9-", '"current"', partial(9, 17)),
        ("strong", "bytes=9-", LAST_MODIFIED, partial(9, 17)),
        ("strong", "bytes=-3", '"current"', partial(15, 17)),
        ("strong", "bytes=50-", '"current"', UNSATISFIABLE),
        ("strong", "bytes=9-", '"previous"', WHOLE),
        ("strong", "bytes=9-", 'W/"current"', WHOLE),
        ("strong", "bytes=9-", OLDER, WHOLE),
        ("strong", "bytes=9-", NEWER, WHOLE),
        ("strong", "bytes=9-", "current", WHOLE),
        ("strong", "bytes=9-", "", WHOLE),
        ("strong", "bytes=-3", '"previous"', WHOLE),
        ("strong", "bytes=50-", '"previous"', WHOLE),
        ("strong", None, '"previous"', WHOLE),
        ("weak", "bytes=9-", 'W/"current"', WHOLE),
        ("weak", "bytes=9-", LAST_MODIFIED, WHOLE),
        ("none", "bytes=9-", '"current"', WHOLE),
        ("none", "bytes=9-", None, partial(9, 17)),
    )
    requests = [(host, *case) for host in ("slice", "relative") for case in cases]
    requests.append(("relative", "shrunk", "bytes=50-", '"current"', UNSATISFIABLE))
    for host, path, byte_range, if_range, (status, content_range, body) in requests:
        # "Name;" is how curl spells a header with an empty value.
        headers = [] if byte_range is None else [f"Range: {byte_range}"]
        if if_range is not None:
            headers.append(f"If-Range: {if_range}" if if_range else "If-Range;")
        arguments = ["--silent", "--dump-header", "/dev/stdout", "--output", "/dev/stderr"]
        arguments += ["--proxy", f"http://127.0.0.1:{_ats.http_port}"]
        for header in headers:
            arguments += ["--header", header]
        result = curl.run_for(_ats, shlex.join([*arguments, f"http://{host}/{path}"]))
        context = f"{host}/{path} {headers}\n{result.output}"
        assert result.returncode == 0, context
        assert status in result.stdout, context
        if content_range is not None:
            assert f"Content-Range: {content_range}" in result.stdout, context
        elif body is not None:
            assert "Content-Range" not in result.stdout, context
        if body is not None:
            assert result.stderr == body, context
