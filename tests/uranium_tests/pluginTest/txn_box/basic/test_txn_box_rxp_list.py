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
"""Verify txn_box loads a list of regular expressions for the ``rxp`` comparison.

A list with an element that is not a literal, such as an extractor, is kept
as a list of expressions. Its literal elements are compiled while the
configuration loads and its other elements are compiled each time the
comparison runs. The comparison matches when any element matches the active
feature. A literal that does not compile is a configuration error that stops the
configuration load.
"""

import pytest

from tools.uranium.services import ATS, ATSFactory, Curl, OriginServer, ServiceFactory

TXN_BOX_CONFIG = """\
txn_box:
- when: proxy-rsp
  do:
  - with: ua-req-path
    select:
    - rxp: [ PATTERNS, "{ua-req-field<X-Pattern>}" ]
      do:
      - proxy-rsp-field<X-Rxp-Match>: "yes"
"""

# Traffic Server exits with EX_SOFTWARE when a global plugin fails to register.
PLUGIN_INIT_EXIT_CODE = 70


def configure_origin(services: ServiceFactory) -> OriginServer:
    """Create the origin that answers every proxied request.

    :param services: Factory owning support services and their cleanup.
    """

    origin = services.origin("origin")
    for path in ("/ok", "/nope"):
        origin.add_response(
            {"headers": f"GET {path} HTTP/1.1\r\nHost: base.ex\r\n\r\n"},
            {"headers": "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"},
        )
    return origin


def configure_ats(ats_factory: ATSFactory, origin: OriginServer, patterns: str) -> ATS:
    """Configure ATS with a global txn_box rule that matches the path against a list.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param origin: Origin the remap rule forwards to.
    :param patterns: Literal list elements, as YAML flow sequence entries.
    """

    ats = ats_factory.create("ts", enable_cache=False)
    if not ats.plugin_exists("txn_box.so"):
        pytest.skip("txn_box.so is required")
    ats.write_config_file("rxp_list.txnbox.yaml", TXN_BOX_CONFIG.replace("PATTERNS", patterns))
    ats.plugin_config.add_line(f"txn_box.so --key txn_box {ats.config_directory / 'rxp_list.txnbox.yaml'}")
    ats.remap_config.add_line(f"map http://base.ex/ http://127.0.0.1:{origin.port}/")
    return ats


def request(ats: ATS, curl: Curl, path: str, pattern: str) -> str:
    """Send one request and return curl's verbose output.

    :param ats: Traffic Server receiving the request.
    :param curl: Transport-aware curl command runner.
    :param path: Request path.
    :param pattern: Value of the X-Pattern field, the list's extractor element.
    """

    result = curl.get(ats, path, headers={"Host": "base.ex", "X-Pattern": pattern}, options="-v")
    assert result.returncode == 0, result.output
    assert "HTTP/1.1 200 OK" in result.output, result.output
    return result.output


def test_txn_box_rxp_list_matches(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """The path matches when any element of the list matches it.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Transport-aware curl command runner.
    """

    origin = configure_origin(services)
    ats = configure_ats(ats_factory, origin, '"^first$", "^ok$"')

    origin.start()
    ats.start()
    # A literal element matches.
    output = request(ats, curl, "/ok", "^zzz$")
    assert "X-Rxp-Match: yes" in output, output
    # No element matches.
    output = request(ats, curl, "/nope", "^zzz$")
    assert "X-Rxp-Match" not in output, output
    # The extractor element supplies the matching pattern.
    output = request(ats, curl, "/nope", "^nope$")
    assert "X-Rxp-Match: yes" in output, output


def test_txn_box_rxp_list_many_groups(ats_factory: ATSFactory, services: ServiceFactory, curl: Curl) -> None:
    """A literal with more capture groups than the default match data still matches.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    :param curl: Transport-aware curl command runner.
    """

    origin = configure_origin(services)
    # Eight capture groups need nine match pairs, more than a transaction gets
    # unless the configuration asks for them.
    ats = configure_ats(ats_factory, origin, '"^(o)()()()()()()(k)$"')

    origin.start()
    ats.start()
    output = request(ats, curl, "/ok", "^zzz$")
    assert "X-Rxp-Match: yes" in output, output
    output = request(ats, curl, "/nope", "^zzz$")
    assert "X-Rxp-Match" not in output, output


def test_txn_box_rxp_list_invalid_pattern(ats_factory: ATSFactory, services: ServiceFactory) -> None:
    """A literal in the list that does not compile fails the configuration load.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param services: Factory owning support services and their cleanup.
    """

    origin = configure_origin(services)
    ats = configure_ats(ats_factory, origin, '"^ok$", "bad("')
    ats.expect_start_failure(r'Failed to parse regular expression .* in "bad\(".', PLUGIN_INIT_EXIT_CODE)

    origin.start()
    ats.start()
    assert not ats.is_running
    diags = ats.diags_log.read_text(errors="replace")
    assert "initialization failure" in diags, diags
    assert 'While parsing list element for "rxp" comparison.' in diags, diags
