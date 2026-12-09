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
"""Verify that a QUERY without a cache key does not use the cache.

A QUERY without content, or without Content-Type, has no digest for its cache
key. It must not use the cache, also when ATS follows a redirect for it.
"""

import re
import sys
from pathlib import Path

from tools.uranium.services import ATSFactory, Curl, ServiceFactory, wait_for_metric

TEST_DIRECTORY = Path(__file__).parent


def test_query_without_cache_key(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """Send QUERY requests without a cache key, then a GET for the same target.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory for the origin process.
    :param curl: Transport-aware curl command runner.
    """
    origin_port = services.allocate_port()
    origin = services.process(
        "origin",
        (sys.executable, TEST_DIRECTORY / "query_redirect_origin.py", str(origin_port)),
        ready_port=origin_port,
    )

    ats = ats_factory.create("ts", enable_cache=True)
    ats.records.update(
        {
            'proxy.config.http.cache.query_method': 1,
            'proxy.config.http.number_of_redirections': 1,
            'proxy.config.http.redirect.actions': 'self:follow',
            'proxy.config.diags.debug.enabled': 1,
            'proxy.config.diags.debug.tags': 'http_seq|http_cache',
        }
    )
    ats.remap_config.add_line(f'map / http://127.0.0.1:{origin_port}/')

    origin.start()
    ats.start()

    def request(method: str, path: str, options: str = '') -> str:
        result = curl.run_for(
            ats,
            f"--silent --max-time 30 --write-out '\\n%{{http_code}}\\n' --request {method} {options} "
            f"http://127.0.0.1:{ats.http_port}{path}",
            timeout=40,
        )
        assert result.returncode == 0, result.output
        return result.stdout

    # The GET response for the redirect target is in the cache before the first QUERY.
    for _ in range(2):
        assert re.search(r'^GET answer\n200$', request('GET', '/target'), re.MULTILINE)

    empty_query = "--header 'Content-Type: application/sql' --data-binary ''"
    for _ in range(2):
        assert re.search(r'^QUERY answer\n200$', request('QUERY', '/search', empty_query), re.MULTILINE)

    no_content_type = "--header 'Content-Type:' --data-binary 'select-a'"
    for _ in range(2):
        assert re.search(r'^QUERY answer\n200$', request('QUERY', '/target', no_content_type), re.MULTILINE)

    # The QUERY responses are not in the cache, so the GET must get its own response.
    assert re.search(r'^GET answer\n200$', request('GET', '/search'), re.MULTILINE)

    # Only the GET requests look up the cache: two for /target, then one for /search and one for its redirect target.
    wait_for_metric(ats, 'proxy.process.http.cache_lookups', 4)

    # A QUERY without a cache key does not try to write, so it is not a failed write. The lookup check stops the
    # request before the write lock, thus the exemption in handle_cache_write_lock() is only a second barrier.
    wait_for_metric(ats, 'proxy.process.http.cache_open_write_fail_count', 0)

    origin.close()
    assert origin.stdout_text.count('request method=QUERY path=/target') == 4, origin.stdout_text
    assert origin.stdout_text.count('request method=GET path=/target') == 1, origin.stdout_text
