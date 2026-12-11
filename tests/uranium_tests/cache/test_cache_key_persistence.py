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
"""Objects cached by one Traffic Server process are found by the next.

The cache is addressed on disk by hashes: each object by the hash of its URL, and
each stripe by the hash of its span's path, offset and size, which decides the
stripe an object lands in. A restarted process can only find what an earlier one
wrote if it computes exactly the same hashes, so this fills a two-span cache with
URLs of assorted shapes, restarts on the same spans, and requires every one to be
a hit. Unit tests pin the hash values to those of earlier releases; this checks
the running server end to end.
"""

from pathlib import Path
import json

from tools.uranium.services import ATS, ATSFactory, ServiceFactory

DISK_SIZE = 256 * 1024 * 1024
CACHE_GENERATION = 3

# Paths whose cache keys take different routes through the URL hashing code:
# query strings, path parameters, escapes that hashing unescapes, a URL longer
# than the hashing scratch buffer so it is hashed in pieces, and an object large
# enough to span several cache fragments.
OBJECTS: list[tuple[str, str, int]] = [
    ("plain", "/persist/plain/object.jpg", 1024),
    ("query", "/persist/query?a=1&b=two", 1024),
    ("params", "/persist/params;type=a?q=1", 1024),
    ("escaped", "/persist/escaped%20path/%7Euser", 1024),
    ("long", "/persist/long/" + "a" * 6000 + "?q=" + "b" * 500, 1024),
    ("large", "/persist/large/object.bin", 3 * 1024 * 1024),
]
for index in range(16):
    OBJECTS.append((f"spread-{index}", f"/persist/spread/{index}/object", 2048))


def make_span(root: Path, name: str) -> Path:
    """Create a sparse cache span both Traffic Server processes share."""

    directory = root / "shared-storage"
    directory.mkdir(parents=True, exist_ok=True)
    path = directory / name
    with path.open("ab") as span:
        span.truncate(DISK_SIZE)
    path.chmod(0o666)
    return path


def transaction(key: str, path: str, server_status: int, size: int, cache_status: str) -> dict:
    """One replay transaction requiring the proxy to answer with cache_status."""

    server_headers = [["Content-Length", str(size)]]
    if server_status == 200:
        server_headers.append(["Cache-Control", "max-age=3600,public"])
    return {
        "client-request": {
            "method": "GET",
            "version": "1.1",
            "scheme": "http",
            "url": path,
            "headers": {"fields": [["Host", "example.com"], ["uuid", key], ["X-Debug", "x-cache"]]},
        },
        "server-response": {
            "status": server_status,
            "reason": "OK" if server_status == 200 else "Bad Gateway",
            "headers": {"fields": server_headers},
        },
        "proxy-response": {
            "status": 200,
            "headers": {"fields": [["X-Cache", {"value": cache_status, "as": "equal"}]]},
        },
    }


def write_replay(path: Path) -> None:
    """Write the replay: a fill and a hit per object, and one never-filled object.

    A hit transaction's origin response is a 502 sentinel, so it can only pass if
    the proxy answers from cache. The never-filled object must miss after the
    restart, which shows the hit checks are not vacuous.
    """

    transactions = []
    for name, url, size in OBJECTS:
        transactions.append(transaction(f"fill-{name}", url, 200, size, "miss"))
        transactions.append(transaction(f"hit-{name}", url, 502, 0, "hit-fresh"))
    transactions.append(transaction("miss-never-filled", "/persist/never/filled", 200, 512, "miss"))
    # JSON is valid YAML, and spares quoting the long URL by hand.
    path.write_text(json.dumps({"meta": {"version": "1.0"}, "sessions": [{"transactions": transactions}]}, indent=1))


def configure_ats(factory: ATSFactory, name: str, spans: list[Path], origin_port: int) -> ATS:
    """Create a Traffic Server process caching to spans."""

    ats = factory.create(name)
    storage_lines = ["cache:", "  spans:"]
    for index, span in enumerate(spans):
        storage_lines.extend([f"    - name: disk.{index}", f"      path: {span}", f"      size: {DISK_SIZE}"])
    storage_lines.extend(["  volumes:", "    - id: 1", "      scheme: http", "      size: 100%"])
    ats.storage_config.add_lines(storage_lines)
    ats.records.update(
        {
            "proxy.config.http.cache.generation": CACHE_GENERATION,
            "proxy.config.http.wait_for_cache": 1,
        }
    )
    ats.plugin_config.add_line("xdebug.so --enable=x-cache")
    ats.remap_config.add_line(f"map / http://127.0.0.1:{origin_port}/")
    return ats


def test_cache_key_persistence(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """Every object written before a restart is a cache hit after it.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """

    replay = ats_factory.run_directory / "cache_key_persistence.replay.yaml"
    write_replay(replay)
    spans = [make_span(ats_factory.run_directory, "span0.img"), make_span(ats_factory.run_directory, "span1.img")]

    origin = services.verifier_server("persist-origin", replay)
    origin.start()
    writer = configure_ats(ats_factory, "persist_ts1", spans, origin.http_port)
    reader = configure_ats(ats_factory, "persist_ts2", spans, origin.http_port)

    writer.start()
    result = services.verifier_client(
        "persist-fill-client",
        replay,
        http_ports=[writer.http_port],
        keys=[f"fill-{name}" for name, _, _ in OBJECTS],
        other_args="--thread-limit 1",
    ).run()
    assert result.returncode == 0, result.output
    # A clean stop writes the cache directory to the spans, which is what the reader loads.
    writer.drain_and_stop()

    reader.start()
    result = services.verifier_client(
        "persist-hit-client",
        replay,
        http_ports=[reader.http_port],
        keys=[f"hit-{name}" for name, _, _ in OBJECTS] + ["miss-never-filled"],
        other_args="--thread-limit 1",
    ).run()
    assert result.returncode == 0, result.output
    reader.drain_and_stop()
