#
# Licensed to the Apache Software Foundation (ASF) under one
# or more contributor license agreements.  See the NOTICE file
# distributed with this work for additional information
# regarding copyright ownership.  The ASF licenses this file
# to you under the Apache License, Version 2.0 (the
# "License"); you may not use this file except in compliance
# with the License.  You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""Unit tests for parent2strategies.py; run with: python3 -m unittest test_parent2strategies"""

import os
import sys
import tempfile
import unittest
from typing import Dict, List, Optional, Set, Tuple

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import parent2strategies as p2s

try:
    import yaml
except ImportError:
    yaml = None


def convert(
    parent_text: str, default: Optional[str] = None
) -> Tuple[List[p2s.ParentLine], List[p2s.Strategy], List[str], Optional[p2s.Strategy]]:
    rules, errors = p2s.parse_parent_config(parent_text)
    strategies = p2s.build_strategies(rules, errors)
    default_strategy = None
    if default:
        default_strategy = p2s.default_parent_strategy(default, strategies)
        strategies.append(default_strategy)
    return rules, strategies, errors, default_strategy


class ParseTest(unittest.TestCase):
    def test_tokenizer_handles_quotes_and_escapes(self) -> None:
        pairs = p2s.tokenize_config_line(r'dest_domain=. parent="a:80, b:80" url_regex="x\"y"')
        self.assertEqual(pairs, [('dest_domain', '.'), ('parent', 'a:80, b:80'), ('url_regex', 'x"y')])

    def test_tokenizer_matches_ats_backslash_handling(self) -> None:
        self.assertEqual(p2s.tokenize_config_line(r'url_regex=\.jpg$'), [('url_regex', '.jpg$')])
        self.assertEqual(p2s.tokenize_config_line(r'url_regex=a\.b'), [('url_regex', r'a\.b')])
        for line in (r'url_regex=x\1', 'url_regex=caf\u00e9'):
            with self.assertRaises(p2s.ConfigError, msg=line):
                p2s.tokenize_config_line(line)

    def test_parent_list_weight_and_hash_string(self) -> None:
        parents = p2s.parse_parent_list('p1:8080|2.5&abc; p2:80,p3:81')
        self.assertEqual(
            [(p.host, p.port, p.weight, p.hash_string) for p in parents],
            [('p1', 8080, 2.5, 'abc'), ('p2', 80, 1.0, None), ('p3', 81, 1.0, None)],
        )

    def test_parent_entries_accepted_and_rejected_as_ats_does(self) -> None:
        accepted = {
            'p:80.5': (80, 1.0, None),
            'p:80x&h': (80, 1.0, 'h'),
            'p:80x|2': (80, 2.0, None),
            'p:80|2.5.1': (80, 2.5, None),
            'p:80|2x&h': (80, 2.0, 'h'),
        }
        for entry, expected in accepted.items():
            p = p2s.parse_parent_list(entry)[0]
            self.assertEqual((p.port, p.weight, p.hash_string), expected, entry)
        for entry in ('p:+80', 'p:8_0', 'p:80x', 'p:80|-1', 'p:80|inf', 'p:80|1_0', 'p:x', 'p:80|x', ':80'):
            with self.assertRaises(p2s.ConfigError, msg=entry):
                p2s.parse_parent_list(entry)

    def test_default_parent_port_must_be_in_range(self) -> None:
        for value in ('p:0', 'p:65536'):
            with self.assertRaises(p2s.ConfigError, msg=value):
                p2s.default_parent_strategy(value, [])

    def test_parent_without_port_is_rejected(self) -> None:
        _, _, errors, _ = convert('dest_domain=. parent=p1\n')
        self.assertEqual(len(errors), 1)
        self.assertIn('no parent port', errors[0])

    def test_go_direct_false_without_parent_is_rejected(self) -> None:
        _, _, errors, _ = convert('dest_domain=. go_direct=false\n')
        self.assertEqual(len(errors), 1)

    def test_whitespace_before_equals_is_part_of_the_label(self) -> None:
        rules, _, errors, _ = convert('dest_domain =example.com parent=p:80\n')
        self.assertEqual((rules, len(errors)), ([], 1))

    def test_src_ip_rejected_as_extract_ip_range_does(self) -> None:
        for spec in ('2001:db8::/64', '10.0.0.0/33', '10.0.0.0/x', '10.0.0.2-10.0.0.1', '1.2.3.4-1.2.3.5-1.2.3.6'):
            rules, _, errors, _ = convert(f'dest_domain=. src_ip={spec} parent=a:80\n')
            self.assertEqual((rules, len(errors)), ([], 1), spec)
        for spec in ('10.0.0.0/8', '2001:db8::1', '2001:db8::1-2001:db8::ff', '10.0.0.1-::1'):
            rules, _, errors, _ = convert(f'dest_domain=. src_ip={spec} parent=a:80\n')
            self.assertEqual((len(rules), errors), (1, []), spec)

    def test_invalid_modifier_value_rejects_line(self) -> None:
        for mod in ('internal=maybe', 'port=abc', 'port=90-80', 'port=1-2-3', 'iport=abc', 'src_ip=not-an-ip'):
            rules, _, errors, _ = convert(f'dest_domain=. {mod} parent=a:80\n')
            self.assertEqual((rules, len(errors)), ([], 1), mod)

    def test_unknown_directive_rejects_line(self) -> None:
        rules, _, errors, _ = convert('dest_domain=. parent=a:80 bogus=1\n')
        self.assertEqual(rules, [])
        self.assertIn('unknown directive', errors[0])

    def test_repeated_directive_takes_last_value(self) -> None:
        rules, _, errors, _ = convert('dest_domain=. round_robin=strict round_robin=false parent=a:80\n')
        self.assertEqual(errors, [])
        self.assertEqual(rules[0].strategy.fields['policy'], 'first_live')

    def test_repeated_directive_with_invalid_earlier_value_rejects_line(self) -> None:
        _, _, errors, _ = convert('dest_domain=. go_direct=bogus go_direct=true parent=a:80\n')
        self.assertEqual(len(errors), 1)

    def test_repeated_parent_list_or_response_list_rejects_line(self) -> None:
        for extra in (
            'parent=b:80',
            'primary_parent=b:80',
            'parent_retry=both simple_server_retry_responses=404 simple_server_retry_responses=500',
            'parent_retry=both unavailable_server_retry_responses=503 unavailable_server_retry_responses=502',
        ):
            rules, _, errors, _ = convert(f'dest_domain=. parent=a:80 {extra}\n')
            self.assertEqual((rules, len(errors)), ([], 1), extra)

    def test_invalid_directive_on_go_direct_line_is_rejected(self) -> None:
        for line in (
            'dest_domain=. go_direct=bogus',
            'dest_domain=. round_robin=bogus',
            'dest_domain=. parent_retry=bogus',
            'dest_domain=. max_simple_retries=0',
        ):
            rules, _, errors, _ = convert(line + '\n')
            self.assertEqual((rules, len(errors)), ([], 1), line)

    def test_retry_counts_outside_ats_bounds_are_rejected(self) -> None:
        for value in ('0', '-1', '5', 'x'):
            for key in ('max_simple_retries', 'max_unavailable_server_retries'):
                _, strategies, errors, _ = convert(f'dest_domain=. parent=p:80 parent_retry=both {key}={value}\n')
                self.assertEqual((strategies, len(errors)), ([], 1), f'{key}={value}')

    def test_comments_and_blank_lines_keep_file_line_numbers(self) -> None:
        rules, _, _, _ = convert('# c\n\ndest_domain=. parent=p:80\n')
        self.assertEqual(rules[0].lineno, 3)


class TranslateTest(unittest.TestCase):
    def strategy(self, line: str) -> p2s.Strategy:
        _, strategies, errors, _ = convert(line + '\n')
        self.assertEqual(errors, [])
        return strategies[0]

    def test_round_robin_policies(self) -> None:
        for rr, policy in p2s.ROUND_ROBIN_TO_POLICY.items():
            s = self.strategy(f'dest_domain=. parent=p:80 round_robin={rr}')
            self.assertEqual(s.fields['policy'], policy)

    def test_default_round_robin_is_first_live(self) -> None:
        self.assertEqual(self.strategy('dest_domain=. parent=p:80').fields['policy'], 'first_live')

    def test_catchall_uses_selector_type_name(self) -> None:
        self.assertEqual(self.strategy('dest_domain=. parent=p:80').name, 'dest_domain')

    def test_strategy_name_uses_short_destination_hostname(self) -> None:
        strategy = self.strategy('dest_domain=media-vip.example.com parent=p:80')
        self.assertEqual(strategy.name, 'media-vip')

    def test_strategy_name_preserves_ip_literal(self) -> None:
        strategy = self.strategy('dest_host=192.0.2.10 parent=p:80')
        self.assertEqual(strategy.name, '192.0.2.10')

    def test_consistent_hash_keeps_query_by_default(self) -> None:
        s = self.strategy('dest_domain=. parent=p:80 round_robin=consistent_hash')
        self.assertEqual(s.fields['hash_key'], 'path+query')
        self.assertEqual(s.fields['hash_url'], 'parent')

    def test_qstring_ignore_hashes_path_only(self) -> None:
        s = self.strategy('dest_domain=. parent=p:80 round_robin=consistent_hash qstring=ignore')
        self.assertEqual(s.fields['hash_key'], 'path')

    def test_hash_settings_only_emitted_for_consistent_hash(self) -> None:
        rules, strategies, _, _ = convert('dest_domain=. parent=p:80 round_robin=strict hash_replicas=10\n')
        self.assertNotIn('hash_replicas', strategies[0].fields)
        self.assertTrue(any('hash_replicas' in w for w in rules[0].warnings))

    def test_retry_defaults_are_explicit(self) -> None:
        s = self.strategy('dest_domain=. parent=p:80 parent_retry=both')
        self.assertEqual(s.failover['response_codes'], [404])
        self.assertEqual(s.failover['markdown_codes'], [503])
        self.assertEqual(s.failover['max_simple_retries'], 1)
        self.assertEqual(s.failover['max_unavailable_retries'], 1)

    def test_retry_codes_and_counts(self) -> None:
        s = self.strategy(
            'dest_domain=. parent=p:80 parent_retry=unavailable_server_retry '
            'unavailable_server_retry_responses="502,503" max_unavailable_server_retries=3'
        )
        self.assertEqual(s.failover['markdown_codes'], [502, 503])
        self.assertEqual(s.failover['max_unavailable_retries'], 3)
        self.assertNotIn('response_codes', s.failover)

    def test_code_599_is_dropped_for_strategies(self) -> None:
        rules, strategies, _, _ = convert(
            'dest_domain=. parent=p:80 parent_retry=both simple_server_retry_responses="404,599" '
            'unavailable_server_retry_responses=599\n'
        )
        self.assertEqual(strategies[0].failover['response_codes'], [404])
        self.assertNotIn('markdown_codes', strategies[0].failover)
        self.assertTrue(any('599' in w for w in rules[0].warnings))

    def test_hash_numbers_use_c_parsing(self) -> None:
        s = self.strategy('dest_domain=. parent=p:80 round_robin=consistent_hash hash_seed0=7x hash_seed1=-1 hash_replicas=3x')
        self.assertEqual((s.fields['hash_seed0'], s.fields['hash_seed1'], s.fields['hash_replicas']), (7, 2**64 - 1, 3))

    def test_retry_codes_split_on_whitespace_and_range_checked(self) -> None:
        s = self.strategy(
            'dest_domain=. parent=p:80 parent_retry=both '
            'simple_server_retry_responses="404 399 500" unavailable_server_retry_responses="502 404\t503"'
        )
        self.assertEqual(s.failover['response_codes'], [404, 500])
        self.assertEqual(s.failover['markdown_codes'], [502, 503])

    def test_explicit_empty_retry_codes_disable_retry(self) -> None:
        rules, strategies, _, _ = convert(
            'dest_domain=. parent=p:80 parent_retry=both simple_server_retry_responses="" unavailable_server_retry_responses=404\n'
        )
        self.assertNotIn('response_codes', strategies[0].failover)
        self.assertNotIn('markdown_codes', strategies[0].failover)
        self.assertTrue(any('never triggers' in w for w in rules[0].warnings))

    def test_go_direct_off_when_parent_is_not_proxy(self) -> None:
        rules, strategies, _, _ = convert('dest_domain=. parent=p:80 parent_is_proxy=false\n')
        self.assertFalse(strategies[0].fields['go_direct'])
        self.assertTrue(rules[0].warnings)

    def test_no_retry_means_no_failover(self) -> None:
        self.assertEqual(self.strategy('dest_domain=. parent=p:80').failover, {})

    def test_secondary_mode_mapping(self) -> None:
        base = 'dest_domain=. parent=p:80 secondary_parent=s:80 round_robin=consistent_hash'
        self.assertEqual(self.strategy(base + ' secondary_mode=2').failover['ring_mode'], 'exhaust_ring')
        for mode in ('02', '2x'):
            self.assertEqual(self.strategy(base + f' secondary_mode={mode}').failover['ring_mode'], 'exhaust_ring')
        self.assertEqual(self.strategy(base + ' secondary_mode=x2').failover['ring_mode'], 'alternate_ring')
        self.assertEqual(self.strategy(base).failover['ring_mode'], 'alternate_ring')
        self.assertEqual(len(self.strategy(base).groups), 2)

    def test_secondary_parent_dropped_without_consistent_hash(self) -> None:
        rules, strategies, _, _ = convert('dest_domain=. parent=p:80 secondary_parent=s:80\n')
        self.assertEqual(len(strategies[0].groups), 1)
        self.assertTrue(rules[0].warnings)

    def test_out_of_range_port_gets_no_strategy(self) -> None:
        for parents in ('parent=p:0', 'parent=p:65536', 'parent=p:80 secondary_parent=s:0 round_robin=consistent_hash'):
            rules, strategies, errors, _ = convert(f'dest_domain=. {parents}\n')
            self.assertEqual((strategies, errors), ([], []))
            self.assertTrue(rules[0].unbindable)

    def test_go_direct_only_line_needs_no_strategy(self) -> None:
        rules, strategies, errors, _ = convert('dest_domain=. go_direct=true\n')
        self.assertEqual((strategies, errors), ([], []))
        self.assertIsNone(rules[0].strategy)

    def test_stateful_policies_get_a_strategy_per_line(self) -> None:
        for rr in ('strict', 'latched'):
            text = f'dest_host=a parent="p:80,q:80" round_robin={rr}\ndest_host=b parent="p:80,q:80" round_robin={rr}\n'
            rules, strategies, _, _ = convert(text)
            self.assertEqual(len(strategies), 2, rr)
            self.assertIsNot(rules[0].strategy, rules[1].strategy)

    def test_identical_lines_share_a_strategy(self) -> None:
        rules, strategies, _, _ = convert('dest_host=a parent=p:80\ndest_host=b parent=p:80\n')
        self.assertEqual(len(strategies), 1)
        self.assertIs(rules[0].strategy, rules[1].strategy)
        self.assertEqual(strategies[0].source_lines, [1, 2])

    def test_duplicate_names_are_made_unique(self) -> None:
        _, strategies, _, _ = convert('dest_host=a parent=p:80\ndest_host=a parent=q:80\n')
        self.assertEqual([s.name for s in strategies], ['a', 'a-2'])

    def test_reserved_name_null_is_avoided(self) -> None:
        _, strategies, _, _ = convert('dest_host=null parent=p:80\n')
        self.assertEqual(strategies[0].name, 'null-2')

    def test_default_parent_name_does_not_collide(self) -> None:
        _, strategies, _, default = convert('dest_host=parent-default parent=p:80\n', default='d:80')
        self.assertEqual([s.name for s in strategies], ['parent-default', 'parent-default-2'])
        self.assertIs(strategies[-1], default)

    def test_rendered_yaml_omits_parent_config_lines(self) -> None:
        source_line = 'dest_domain=media.example.com parent=p:80'
        rules, strategies, _, _ = convert(source_line + '\n')
        rendered = p2s.render_strategies(strategies, rules)
        self.assertIn('# parent.config line 1', rendered)
        self.assertNotIn(source_line, rendered)

    def test_identical_parent_groups_use_yaml_references(self) -> None:
        rules, strategies, _, _ = convert('dest_host=a parent=p:80\ndest_host=b parent=p:80 round_robin=strict\n')
        rendered = p2s.render_strategies(strategies, rules)
        self.assertIn('      - &parent-group-1\n', rendered)
        self.assertIn('      - *parent-group-1\n', rendered)

    @unittest.skipIf(yaml is None, 'PyYAML not installed')
    def test_hash_string_of_yaml_indicators_is_quoted(self) -> None:
        rules, strategies, _, _ = convert('dest_domain=. parent="p1:80&-, p2:80&-x" round_robin=consistent_hash\n')
        doc = yaml.safe_load(p2s.render_strategies(strategies, rules))
        self.assertEqual([p['hash_string'] for p in doc['strategies'][0]['groups'][0]], ['-', '-x'])

    @unittest.skipIf(yaml is None, 'PyYAML not installed')
    def test_rendered_yaml_round_trips(self) -> None:
        rules, strategies, _, _ = convert(
            'dest_domain=. parent="p1:80|2&h1, p2:80" secondary_parent=s:81 round_robin=consistent_hash '
            'go_direct=false parent_retry=simple_retry hash_seed0=7\n',
            default='d:80',
        )
        doc = yaml.safe_load(p2s.render_strategies(strategies, rules))
        first = doc['strategies'][0]
        self.assertEqual(first['policy'], 'consistent_hash')
        self.assertFalse(first['go_direct'])
        self.assertEqual(first['hash_seed0'], 7)
        self.assertEqual(first['groups'][0][0], {'host': 'p1', 'protocol': [{'port': 80}], 'weight': 2.0, 'hash_string': 'h1'})
        self.assertEqual(first['groups'][1][0]['host'], 's')
        self.assertEqual(first['failover']['response_codes'], [404])
        self.assertEqual(doc['strategies'][1]['strategy'], 'parent-default')


class BindTest(unittest.TestCase):
    def bind(self, parent_text: str, url: str, default: Optional[str] = None) -> p2s.Binding:
        rules, _, _, default_strategy = convert(parent_text, default)
        return p2s.bind(rules, p2s.parse_target(url), default_strategy)

    def assert_static_line(self, b: p2s.Binding, lineno: int) -> None:
        self.assertTrue(b.is_static)
        self.assertIsNotNone(b.final_strategy)
        self.assertIn(lineno, b.final_strategy.source_lines)

    def assert_static_direct(self, b: p2s.Binding) -> None:
        self.assertTrue(b.is_static)
        self.assertIsNone(b.final_strategy)

    def test_dest_domain_matches_subdomains(self) -> None:
        text = 'dest_domain=example.com parent=a:80\ndest_domain=. parent=b:80\n'
        self.assert_static_line(self.bind(text, 'http://www.example.com/'), 1)
        self.assert_static_line(self.bind(text, 'http://example.com/'), 1)
        self.assert_static_line(self.bind(text, 'http://notexample.com/'), 2)

    def test_host_regex_sees_target_host_case(self) -> None:
        text = 'host_regex=EXAMPLE parent=a:80\n'
        self.assert_static_line(self.bind(text, 'http://EXAMPLE.com/'), 1)
        self.assert_static_direct(self.bind(text, 'http://example.com/'))
        self.assert_static_line(self.bind('host_regex=^example parent=a:80\n', 'http://example.com:8080/'), 1)

    def test_dest_host_is_exact(self) -> None:
        text = 'dest_host=example.com parent=a:80\n'
        self.assert_static_line(self.bind(text, 'http://EXAMPLE.com/x'), 1)
        self.assert_static_direct(self.bind(text, 'http://www.example.com/'))

    def test_first_matching_line_wins(self) -> None:
        text = 'dest_domain=. parent=a:80\ndest_host=example.com parent=b:80\n'
        self.assert_static_line(self.bind(text, 'http://example.com/'), 1)

    def test_scheme_and_port_are_static(self) -> None:
        text = 'dest_domain=. scheme=https parent=a:80\ndest_domain=. port=8000-8100 parent=b:80\n'
        self.assert_static_line(self.bind(text, 'https://h/'), 1)
        self.assert_static_line(self.bind(text, 'http://h:8080/'), 2)
        self.assert_static_direct(self.bind(text, 'http://h/'))

    def test_runtime_modifier_leaves_maybe_lines(self) -> None:
        b = self.bind('dest_domain=. method=get parent=a:80\ndest_domain=. parent=b:80\n', 'http://h/')
        self.assertFalse(b.is_static)
        self.assertEqual([r.lineno for r in b.maybe_lines], [1])
        self.assertEqual(b.final_line, 2)

    def test_maybe_lines_dropped_when_outcomes_agree(self) -> None:
        self.assert_static_line(self.bind('dest_domain=. method=get parent=a:80\ndest_domain=. parent=a:80\n', 'http://h/'), 1)

    def test_prefix_against_target_path(self) -> None:
        text = 'dest_domain=. prefix=/static parent=a:80\n'
        self.assert_static_line(self.bind(text, 'http://h/static/img/'), 1)
        self.assertFalse(self.bind(text, 'http://h/').is_static)
        self.assert_static_direct(self.bind(text, 'http://h/other/'))
        # prefix=/ is empty once the slash is stripped and matches every path.
        self.assert_static_line(self.bind('dest_domain=. prefix=/ parent=a:80\n', 'http://h/$1'), 1)

    def test_url_regex(self) -> None:
        text = 'url_regex=example parent=a:80\n'
        self.assert_static_line(self.bind(text, 'http://example.com/'), 1)
        self.assertFalse(self.bind(text, 'http://other.com/').is_static)
        self.assertFalse(self.bind('url_regex=example\\.com/$ parent=a:80\n', 'http://example.com/').is_static)

    def test_target_query_is_not_part_of_the_request_url(self) -> None:
        self.assertFalse(self.bind('url_regex=x=1 parent=a:80\n', 'http://h/fixed?x=1').is_static)
        self.assert_static_line(self.bind('url_regex=fixed parent=a:80\n', 'http://h/fixed?x=1'), 1)

    def test_pcre_only_regex_is_decided_per_request(self) -> None:
        text = 'host_regex=^[[:alpha:]]+\\.example\\.com$ parent=a:80\ndest_domain=. parent=b:80\n'
        self.assertFalse(self.bind(text, 'http://www.example.com/').is_static)
        self.assertFalse(self.bind('url_regex=[[:alpha:]] parent=a:80\n', 'http://h/x').is_static)

    def test_word_boundary_regex_is_decided_per_request(self) -> None:
        self.assertFalse(self.bind('url_regex=foo\\b parent=a:80\n', 'http://h/foo').is_static)

    def test_unconvertible_line_leaves_rule_unbound(self) -> None:
        text = 'dest_domain=. method=post parent_is_proxy=false\ndest_domain=. parent=a:80\n'
        self.assertIn('line 1', self.bind(text, 'http://h/').unbindable)
        self.assertTrue(self.bind('dest_domain=. parent_is_proxy=false\n', 'http://h/').unbindable)
        self.assertIn('port 0', self.bind('dest_domain=. parent=a:0\n', 'http://h/').unbindable)
        self.assertIsNone(self.bind('dest_host=x parent=a:0\ndest_domain=. parent=a:80\n', 'http://h/').unbindable)

    def test_suffix_without_tokens_never_matches_and_star_always_does(self) -> None:
        self.assert_static_direct(self.bind('dest_domain=. suffix=, parent=a:80\n', 'http://h/'))
        self.assert_static_line(self.bind('dest_domain=. suffix=,* parent=a:80\n', 'http://h/'), 1)

    def test_url_regex_on_escaped_target_is_decided_per_request(self) -> None:
        text = 'url_regex=example parent=a:80\n'
        self.assertFalse(self.bind(text, 'http://example.com/%41').is_static)
        self.assertFalse(self.bind(text, 'http://example.com/a+b').is_static)

    def test_dest_ip_is_static_only_for_ip_literal_targets(self) -> None:
        text = 'dest_ip=10.0.0.0-10.0.0.255 parent=a:80\n'
        self.assert_static_line(self.bind(text, 'http://10.0.0.5/'), 1)
        self.assert_static_direct(self.bind(text, 'http://10.0.1.5/'))
        self.assertFalse(self.bind(text, 'http://host/').is_static)

    def test_default_parent_used_when_nothing_matches(self) -> None:
        b = self.bind('dest_host=x parent=a:80\n', 'http://y/', default='d:80')
        self.assertTrue(b.is_static)
        self.assertEqual(b.final_strategy.name, 'parent-default')

    def test_regex_map_substituted_host_is_unknown(self) -> None:
        self.assertFalse(self.bind('dest_domain=example.com parent=a:80\n', 'http://$1.example.com/').is_static)

    def test_catch_all_domain_matches_unknown_host(self) -> None:
        self.assert_static_line(self.bind('dest_domain=. parent=a:80\n', 'http://$1.example.com/'), 1)


class HeaderRewriteTest(unittest.TestCase):
    def conds(self, line: str, url: str) -> List[str]:
        rules, _, _, _ = convert(line + '\n')
        return p2s.hrw_conditions(rules[0], p2s.parse_target(url))

    def test_only_undecided_conditions_are_emitted(self) -> None:
        self.assertEqual(self.conds('dest_domain=. method=get parent=a:80', 'http://h/'), ['cond %{METHOD} =get [NOCASE]'])

    def test_url_regex_uses_decoded_url(self) -> None:
        self.assertEqual(self.conds('url_regex=politics parent=a:80', 'http://h/'), ['cond %{URL:URL} /politics/ [NORM]'])

    def test_prefix_suffix_internal(self) -> None:
        self.assertEqual(
            self.conds('dest_domain=. prefix=/img suffix=jpg,png internal=false parent=a:80', 'http://h/'),
            [
                'cond %{URL:PATH} =img [PRE]',
                'cond %{URL:PATH} /(?i)(jpg|png)$/',
                'cond %{INTERNAL-TRANSACTION} [NOT]',
            ],
        )

    def test_src_ip_range_becomes_cidrs(self) -> None:
        self.assertEqual(
            self.conds('dest_domain=. src_ip=10.0.0.0-10.0.1.255 parent=a:80', 'http://h/'),
            ['cond %{IP:CLIENT} {10.0.0.0/23}'],
        )

    def test_src_ip_range_across_families_becomes_cidrs(self) -> None:
        self.assertEqual(
            self.conds('dest_domain=. src_ip=255.255.255.254-::1 parent=a:80', 'http://h/'),
            ['cond %{IP:CLIENT} {255.255.255.254/31,::/127}'],
        )

    def test_unknown_host_gets_host_condition(self) -> None:
        self.assertEqual(
            self.conds('dest_domain=example.com parent=a:80', 'http://$1.example.com/'),
            ['cond %{URL:HOST} /(?i)(^|\\.)example\\.com$/'],
        )

    def test_slashes_in_regex_are_escaped(self) -> None:
        self.assertEqual(self.conds('url_regex=/api/v1 parent=a:80', 'http://h/'), ['cond %{URL:URL} /\\/api\\/v1/ [NORM]'])
        self.assertEqual(self.conds('url_regex=a\\/b parent=a:80', 'http://h/'), ['cond %{URL:URL} /a\\/b/ [NORM]'])

    def test_regex_ending_in_backslash_is_unsupported(self) -> None:
        with self.assertRaises(p2s.Unsupported):
            self.conds('url_regex=a\\\\ parent=a:80', 'http://h/')

    def test_url_is_compared_decoded(self) -> None:
        self.assertEqual(self.conds('url=http://h/x parent=a:80', 'http://$1/'), ['cond %{URL:URL} =http://h/x [NORM]'])

    def test_literal_the_parser_would_split_is_unsupported(self) -> None:
        for line in (
            'url=http://h/x?a=1 parent=a:80',
            'dest_domain=. prefix=a{b} parent=a:80',
            'dest_domain=. prefix=a(b parent=a:80',
        ):
            with self.assertRaises(p2s.Unsupported, msg=line):
                self.conds(line, 'http://$1/')

    def test_regex_python_cannot_compile_is_unsupported(self) -> None:
        rules, _, _, _ = convert('url_regex=a( parent=a:80\n')
        self.assertTrue(any('does not compile' in w for w in rules[0].warnings))
        with self.assertRaises(p2s.Unsupported):
            p2s.hrw_conditions(rules[0], p2s.parse_target('http://h/'))

    def test_time_is_unsupported(self) -> None:
        with self.assertRaises(p2s.Unsupported):
            self.conds('dest_domain=. time=08:00-14:00 parent=a:80', 'http://h/')

    def test_regex_with_whitespace_is_unsupported(self) -> None:
        with self.assertRaises(p2s.Unsupported):
            self.conds('url_regex="a b" parent=a:80', 'http://h/')


class RemapTest(unittest.TestCase):
    def run_remap(
        self, parent_text: str, remap_text: str, hrw_dir: Optional[str] = None
    ) -> Tuple[str, List[p2s.RemapResult], Set[str], Dict[str, str]]:
        rules, _, _, _ = convert(parent_text)
        return p2s.bind_remap(remap_text, rules, None, hrw_dir)

    def test_strategy_inserted_before_other_options(self) -> None:
        out, results, used, _ = self.run_remap('dest_domain=. parent=a:80\n', 'map http://a/ http://b/ @plugin=x.so @pparam=1\n')
        self.assertEqual(out, 'map http://a/ http://b/ @strategy=dest_domain @plugin=x.so @pparam=1\n')
        self.assertEqual(used, {'dest_domain'})
        self.assertTrue(results[0].changed)
        self.assertTrue(results[0].notes)

    def test_continuation_lines_are_preserved(self) -> None:
        out, _, _, _ = self.run_remap('dest_domain=. parent=a:80\n', 'map http://a/ \\\n  http://b/ \\\n  @action=allow\n')
        self.assertEqual(out, 'map http://a/ \\\n  http://b/ @strategy=dest_domain \\\n  @action=allow\n')

    def test_existing_strategy_and_non_forward_rules_untouched(self) -> None:
        remap = 'map http://a/ http://b/ @strategy=x\nreverse_map http://b/ http://a/\n# map http://c/ http://d/\n'
        out, results, _, _ = self.run_remap('dest_domain=. parent=a:80\n', remap)
        self.assertEqual(out, remap)
        self.assertEqual(len(results), 1)

    def test_direct_rules_untouched(self) -> None:
        out, results, _, _ = self.run_remap('dest_host=x parent=a:80\n', 'map http://a/ http://b/\n')
        self.assertEqual(out, 'map http://a/ http://b/\n')
        self.assertIn('goes direct', results[0].message)

    def test_header_rewrite_file_named_after_remap_file(self) -> None:
        rules, _, _, _ = convert('url_regex=news parent=a:80\n')
        _, _, _, files = p2s.bind_remap('map http://a/ http://b/\n', rules, None, 'hrw', '/etc/ts/cdn.config')
        self.assertEqual(list(files), ['hrw/parent-cdn-L1.conf'])

    def test_include_counted_in_summary(self) -> None:
        rules, strategies, errors, _ = convert('dest_domain=. parent=a:80\n')
        _, results, used, _ = p2s.bind_remap('.include other.config\n', rules, None)
        report = p2s.render_report(rules, strategies, errors, results, used)
        self.assertIn('1 .include file(s) not converted', report)

    def test_rule_hitting_a_failing_line_is_left_unbound(self) -> None:
        out, results, _, _ = self.run_remap('dest_domain=. parent_is_proxy=false\n', 'map http://a/ http://b/\n', 'hrw')
        self.assertEqual(out, 'map http://a/ http://b/\n')
        self.assertTrue(results[0].message.startswith('NOT BOUND'))

    def test_request_dependent_rule_left_alone_without_hrw_dir(self) -> None:
        parent = 'url_regex=news parent=a:80\ndest_domain=. parent=b:80\n'
        out, results, _, files = self.run_remap(parent, 'map http://a/ http://b/\n')
        self.assertEqual(out, 'map http://a/ http://b/\n')
        self.assertTrue(results[0].message.startswith('NOT BOUND'))
        self.assertEqual(files, {})

    def test_request_dependent_rule_gets_header_rewrite(self) -> None:
        parent = 'url_regex=news parent=a:80\ndest_domain=. go_direct=true method=post\ndest_domain=. parent=b:80\n'
        out, _, used, files = self.run_remap(parent, 'map http://a/ http://b/ @plugin=x.so\n', 'hrw')
        self.assertEqual(
            out,
            'map http://a/ http://b/ @strategy=dest_domain @plugin=x.so '
            '@plugin=header_rewrite.so @pparam=hrw/parent-remap-L1.conf\n',
        )
        self.assertEqual(used, {'url_regex', 'dest_domain'})
        hrw = files['hrw/parent-remap-L1.conf']
        body = [line.strip() for line in hrw.splitlines() if line.strip() and not line.startswith('#')]
        self.assertEqual(
            body,
            [
                'cond %{URL:URL} /news/ [NORM]',
                'set-next-hop-strategy url_regex',
                'elif',
                'cond %{METHOD} =post [NOCASE]',
                'set-next-hop-strategy null',
            ],
        )

    def test_header_rewrite_without_final_strategy(self) -> None:
        out, _, _, files = self.run_remap('url_regex=news parent=a:80\n', 'map http://a/ http://b/\n', 'hrw')
        self.assertEqual(out, 'map http://a/ http://b/ @plugin=header_rewrite.so @pparam=hrw/parent-remap-L1.conf\n')
        self.assertEqual(len(files), 1)

    def test_header_rewrite_goes_before_a_dangling_continuation(self) -> None:
        plugin = '@plugin=header_rewrite.so @pparam=hrw/parent-remap-L1.conf'
        for remap, expected in (
            ('map http://a/ http://b/ \\\n\n', f'map http://a/ http://b/ {plugin} \\\n\n'),
            ('map http://a/ http://b/ \\\n', f'map http://a/ http://b/ {plugin} \\\n'),
            ('map http://a/ \\\n  http://b/ \\\n\n', f'map http://a/ \\\n  http://b/ {plugin} \\\n\n'),
        ):
            with self.subTest(remap=remap):
                out, _, _, _ = self.run_remap('url_regex=news parent=a:80\n', remap, 'hrw')
                self.assertEqual(out, expected)

    def test_unsupported_condition_left_for_review(self) -> None:
        parent = 'dest_domain=. time=08:00-14:00 parent=a:80\ndest_domain=. parent=b:80\n'
        out, results, _, files = self.run_remap(parent, 'map http://a/ http://b/\n', 'hrw')
        self.assertEqual(out, 'map http://a/ http://b/\n')
        self.assertIn('cannot be tested by header_rewrite', results[0].message)
        self.assertEqual(files, {})


class MainTest(unittest.TestCase):
    def test_relative_hrw_dir_is_written_next_to_remap_out(self) -> None:
        with tempfile.TemporaryDirectory() as config_dir, tempfile.TemporaryDirectory() as cwd:
            parent = os.path.join(config_dir, 'parent.config')
            remap = os.path.join(config_dir, 'remap.config')
            with open(parent, 'w', encoding='utf-8') as f:
                f.write('url_regex=news parent=a:80\n')
            with open(remap, 'w', encoding='utf-8') as f:
                f.write('map http://a/ http://b/\n')
            old_cwd = os.getcwd()
            os.chdir(cwd)
            try:
                p2s.main(
                    [
                        parent,
                        '-o',
                        os.path.join(config_dir, 'strategies.yaml'),
                        '--remap',
                        remap,
                        '--remap-out',
                        os.path.join(config_dir, 'remap.out'),
                        '--hrw-dir',
                        'hrw',
                        '--report',
                        os.path.join(config_dir, 'report.txt'),
                    ]
                )
            finally:
                os.chdir(old_cwd)
            self.assertTrue(os.path.isfile(os.path.join(config_dir, 'hrw', 'parent-remap-L1.conf')))
            self.assertEqual(os.listdir(cwd), [])


if __name__ == '__main__':
    unittest.main()
