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

import pytest

from tools.uranium.services import ATSFactory, Curl, ServiceFactory


@pytest.mark.parametrize(
    "skip_dns, revalidate, use_parent, lookups",
    [
        pytest.param(True, False, False, 1, id="fresh"),
        pytest.param(False, False, False, 2, id="force-dns"),
        pytest.param(True, True, False, 2, id="revalidate"),
        pytest.param(True, False, True, 1, id="via-parent"),
    ],
)
def test_parent_reverse_lookup(
    ats_factory: ATSFactory, services: ServiceFactory, curl: Curl, skip_dns: bool, revalidate: bool, use_parent: bool, lookups: int
) -> None:
    """Parent host rules need a PTR lookup on a miss but not on a fresh hit."""
    origin = services.origin("origin")
    origin.add_response(
        {"headers": "GET /item HTTP/1.1\r\nHost: example.com\r\n\r\n", "body": ""},
        {
            "headers": "HTTP/1.1 200 OK\r\nCache-Control: public, max-age=3600\r\nContent-Length: 2\r\n\r\n",
            "body": "ok",
        },
    )
    dns = services.dns("dns")
    ats = ats_factory.create("ts", enable_cache=True)
    ats.records.update(
        {
            "proxy.config.diags.debug.enabled": 1,
            "proxy.config.diags.debug.tags": "http_seq",
            "proxy.config.dns.nameservers": f"127.0.0.1:{dns.port}",
            "proxy.config.dns.resolv_conf": "NULL",
            "proxy.config.http.doc_in_cache_skip_dns": int(skip_dns),
            "proxy.config.http.cache.ignore_client_no_cache": 0,
        }
    )
    if use_parent:
        # Only the parent can answer this request.
        ats.remap_config.add_line("map / http://127.0.0.2:1/")
        ats.parent_config.add_line(f'dest_domain=. parent="127.0.0.1:{origin.port}" go_direct=false parent_is_proxy=false')
    else:
        ats.remap_config.add_line(f"map / http://127.0.0.1:{origin.port}/")
        ats.parent_config.add_line('dest_domain=unrelated.example parent="parent.example:8080"')
    dns.start()
    origin.start()
    ats.start()

    def fetch(refresh: bool = False) -> int:
        headers = {"Host": "example.com"}
        if refresh:
            headers["Cache-Control"] = "no-cache"
        result = curl.get(ats, "/item", headers=headers, options="-fsS")
        assert result.returncode == 0, result.output
        assert result.stdout == "ok"
        return ats.traffic_out.read_text(errors="replace").count("Doing reverse DNS Lookup")

    assert fetch() == 1
    if not revalidate:
        origin.stop()
    assert fetch(revalidate) == lookups
    if revalidate:
        assert "Revalidate document with server" in ats.traffic_out.read_text(errors="replace")
