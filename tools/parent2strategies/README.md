<!--
  Licensed to the Apache Software Foundation (ASF) under one
  or more contributor license agreements.  See the NOTICE file
  distributed with this work for additional information
  regarding copyright ownership.  The ASF licenses this file
  to you under the Apache License, Version 2.0 (the
  "License"); you may not use this file except in compliance
  with the License.  You may obtain a copy of the License at

      http://www.apache.org/licenses/LICENSE-2.0

  Unless required by applicable law or agreed to in writing, software
  distributed under the License is distributed on an "AS IS" BASIS,
  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
  See the License for the specific language governing permissions and
  limitations under the License.
-->

# parent2strategies

Best effort conversion of `parent.config` to `strategies.yaml`.

```sh
parent2strategies.py parent.config -o strategies.yaml \
    --remap remap.config --remap-out remap.config.new \
    [--hrw-dir parent_hrw] [--default-parent "p1:8080;p2:8080"] [--report report.txt]
```

Runs on Python 3.11 or later and needs only the standard library. Run the unit tests with
`python3 -m unittest test_parent2strategies` from this directory.

`tests/uranium_tests/parent_config/test_parent2strategies.py` runs the tool
and checks that ATS sends the same requests to the same parents with the
original parent.config and with the converted configuration. Run it with
`<build>/tests/urtest.sh -k parent2strategies`.

## How binding is handled

`parent.config` is matched per request against the remapped URL, first
matching line wins. A strategy is attached to a remap rule. For every forward
mapping in `remap.config` the tool walks the `parent.config` lines in order
using only what the mapping's target URL tells it:

* decided by the target: `dest_host`, `dest_domain`, `host_regex`, `scheme`,
  `port`, `prefix`, and `dest_ip` when the target host is an IP literal;
  `dest_host` and `dest_domain` compare the last label of the host without
  case and the next two exactly, as ATS's host table does, and of overlapping
  `dest_ip` ranges only the last line holding the address is tried;
* sometimes decided: `url_regex`, `url`, `prefix` longer than the target
  path, `dest_ip` for a target hostname (ATS matches the address it resolves
  to), and anything in a `regex_map` target that contains `$N`;
* only known per request: `method`, `src_ip`, `time`, `internal`, `iport`,
  `tag`, `suffix`.

When the outcome is the same for every request, the mapping gets
`@strategy=<name>`, inserted before the mapping's first `@` option, or
straight after the target URL when none precedes it, because `remap.config`
only honours `@strategy` as the first `@` option.

When it depends on the request (a `url_regex`, `method`, `src_ip`, ...
line comes first) and `--hrw-dir DIR` is given, the mapping gets the
`@strategy` of the line that would match otherwise, plus a header_rewrite
instance (`DIR/parent-<remap file>-L<line>.conf`, e.g. `parent-remap-L12.conf`) appended to the end of its plugin
chain. ATS resolves a relative `DIR` against its config directory, so the
tool writes a relative `DIR` next to `--remap-out`; write `--remap-out` into
the ATS config directory, or give an absolute `DIR`. That instance re-tests
the request-dependent lines in parent.config order with `if`/`elif` and calls
`set-next-hop-strategy`, or `set-next-hop-strategy null` for a line that goes
direct. It tests `%{URL:...}`, which inside a remap instance is the URL after
the mapping, the same URL parent.config sees; `url_regex` uses `[NORM]`
because parent.config matches the percent-decoded URL (see Known differences
for `+`). `time`, `iport`, `tag` and `dest_ip` cannot
be expressed, so such mappings are left alone and reported.

Without `--hrw-dir` those mappings are left alone and the report lists the
lines that may apply. `.include` files are not followed; run the tool on them
separately.

## Translation

| parent.config | strategies.yaml |
| --- | --- |
| `round_robin=false/true/strict/latched/consistent_hash` | `policy: first_live/rr_ip/rr_strict/latched/consistent_hash` |
| `parent`, `secondary_parent` | first and second host group; ports become a `protocol` entry without a scheme |
| `qstring=consider` (default) / `ignore` | `hash_key: path+query` / `path`, with `hash_url: parent` |
| `secondary_mode=2` | `ring_mode: exhaust_ring` |
| `secondary_mode=1` (default) / `3` | `ring_mode: alternate_ring` (approximation, reported) |
| `parent_retry` and the retry lists/counts | `failover` codes and counts, defaults written out; a list with no valid code drops that code key; a code in both lists stays only in `response_codes`, since parent.config never retries it as unavailable |
| `go_direct`, `parent_is_proxy`, `host_override`, `ignore_self_detect`, `hash_*` | same keys; `go_direct` is turned off with `parent_is_proxy=false`, where parent.config never goes direct |

Lines with identical behaviour share one strategy, except with
`round_robin=strict` or `latched`: parent.config keeps their rotation per line,
a strategy keeps it per strategy, so each such line gets its own. Lines without
parents (go direct) need no strategy. A line without parents that has
`parent_is_proxy=false` makes ATS fail matching requests, which no strategy
reproduces, so remap rules that may reach it are left for manual review.
The same holds for a line with a parent port outside 1-65535 or a weight of
`inf` or `nan`: parent.config accepts it, but strategies.yaml cannot express
it, so no strategy is written. A `url_regex` or `host_regex` that Python cannot
compile is also left for review, since ATS discards the line when PCRE cannot
compile it either.

A line ATS would reject is reported and not converted. That includes a label
parent.config does not know and a repeated `parent`, `secondary_parent` or
retry response list; any other repeated directive takes its last value, as in
ATS. Invalid `time`, `scheme` and `dest_ip` values and a `url` value an earlier
line already uses are rejected too.

ATS hands the record of a rejected `url_regex`, `host_regex`, `url` or
`dest_ip` line, with whatever settings it stored before the error, to the next
line of the same kind. That line is rejected if it gives a parent list the
record already has, and otherwise inherits the settings it does not give. The
tool does the same and reports the inherited settings.

## Exit status

* 0: everything was converted.
* 1: an input file could not be read.
* 2: the command line was invalid.
* 3: the output was written, but the report lists parent.config lines that
  were rejected or could not be converted, or remap rules left for manual
  review.

## Known differences

* `proxy.config.regex.anchor_policy_rules=1` anchors `url_regex` and
  `host_regex` to the whole URL or host in ATS. The tool ignores the record,
  both when binding remap rules and in the generated header_rewrite regexes.
* parent.config takes the consistent hash algorithm, seeds and replicas from
  the `proxy.config.http.parent_proxy.consistent_hash_algorithm`, `_seed0`,
  `_seed1` and `_replicas` records; strategies ignore them and use
  `siphash24`, seeds 0 and 1024 replicas unless the line sets `hash_algorithm`,
  `hash_seed0`, `hash_seed1` or `hash_replicas`.
* Strategies mark this host down whenever a host group lists it, whatever
  `proxy.config.http.parent_proxy.self_detect` says. Where parent.config ran
  with `self_detect=0` and listed this host, set `ignore_self_detect: true`.

* Lines that share a strategy also share its passive health state: a parent
  marked down by requests matching one line is down for the others too,
  where parent.config tracks it per line.
* When parent.config has `dest_host` or `dest_domain` lines, ATS may look up
  the reverse DNS name of the origin address and match those lines against
  it. The tool matches the remap target host and notes remap rules whose
  target is an IP address.
* A URL set through `TSHttpTxnParentSelectionUrlSet()` is hashed on its
  path+query rather than the whole URL string.
* `secondary_mode` 1 and 3 are approximated.
* Requests that match no remap rule get no `@strategy`; only a global
  header_rewrite `set-next-hop-strategy` rule could give them one.
* `set-next-hop-strategy null` hands the request back to parent.config; once
  parent.config is empty it goes direct, unless
  `proxy.config.http.parent_proxies` is still set. Remap rules left without
  `@strategy` because they go direct behave the same way, so clear
  `parent_proxies` after converting; `--default-parent` attaches the default
  parents explicitly wherever they applied.
* A remap plugin earlier in the chain that ends the chain skips the generated
  header_rewrite rules.
* parent.config decodes `+` in the request URL to a space before matching
  `url_regex` and `url`; header_rewrite's `[NORM]` only decodes `%XX` (and
  leaves encoded control characters encoded). A generated `url_regex`
  condition can therefore decide differently for a URL containing `+` when
  the regex looks for a space or a `+`.
