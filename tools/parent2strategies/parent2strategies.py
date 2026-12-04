#!/usr/bin/env python3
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
"""Best effort conversion of parent.config to strategies.yaml.

parent.config rules are chosen per request by matching the remapped request
against every line (first matching line wins), while a strategy is attached to
a remap rule with @strategy=.  This tool therefore does two things:

1. Translates every parent.config line that names parents into a strategy.
2. Optionally reads remap.config and, for each forward mapping, works out from
   the mapping's target URL which parent.config line its requests would match.
   When that is decidable without seeing the request, the rule is given
   @strategy=<name>; otherwise the rule is left alone and the report says why.

Anything that cannot be carried over exactly is listed in the report.
"""

import argparse
import enum
import ipaddress
import os
import re
import sys
from typing import Dict, List, Optional, Set, Tuple, Union
from urllib.parse import urlsplit

# Primary specifiers (http_dest_tags in MatcherUtils.cc).
DEST_TAGS = ('dest_host', 'dest_domain', 'dest_ip', 'url_regex', 'url', 'host_regex')

# Secondary specifiers (ControlBase::ProcessModifiers).
MODIFIER_TAGS = ('port', 'iport', 'scheme', 'method', 'prefix', 'suffix', 'src_ip', 'time', 'tag', 'internal')

# Labels ParentRecord::Init() consumes; any other label reaches
# ProcessModifiers(), which rejects the line as an unknown modifier.
DIRECTIVES = frozenset(
    {
        'parent',
        'secondary_parent',
        'round_robin',
        'go_direct',
        'qstring',
        'parent_is_proxy',
        'parent_retry',
        'simple_server_retry_responses',
        'unavailable_server_retry_responses',
        'max_simple_retries',
        'max_unavailable_server_retries',
        'secondary_mode',
        'ignore_self_detect',
        'host_override',
        'hash_algorithm',
        'hash_seed0',
        'hash_seed1',
        'hash_replicas',
    }
)

# Directives ATS rejects when repeated: a second parent list is an error, and a
# second response list is not consumed and so fails as an unknown modifier.
# Any other repeated directive is applied in order, so the last value wins.
SINGLE_DIRECTIVES = frozenset({'parent', 'secondary_parent', 'simple_server_retry_responses', 'unavailable_server_retry_responses'})

# Modifiers whose outcome depends on the individual request or the time of day
# rather than on the remap target, so they can never be decided statically.
RUNTIME_MODIFIERS = ('iport', 'method', 'src_ip', 'time', 'tag', 'internal')

ROUND_ROBIN_TO_POLICY = {
    'false': 'first_live',
    'true': 'rr_ip',
    'strict': 'rr_strict',
    'latched': 'latched',
    'consistent_hash': 'consistent_hash',
}

# Policies whose choice of parent depends on earlier requests.
STATEFUL_POLICIES = ('rr_strict', 'latched')

DEFAULT_SIMPLE_RETRY_CODES = [404]
DEFAULT_UNAVAILABLE_RETRY_CODES = [503]

# Exclusive upper bound of max_simple_retries and max_unavailable_server_retries
# (MAX_SIMPLE_RETRIES in ParentSelection.cc).
MAX_RETRIES = 5

ULLONG_MAX = 2**64 - 1

# Longest parent hostname or hash string ProcessParents() accepts.
MAXDNAME = 1025

# Exclusive upper bound of the retry codes NextHopSelectionStrategy accepts.
STRATEGY_MAX_CODE = 599

# Strategy names with a special meaning to @strategy= or set-next-hop-strategy.
RESERVED_STRATEGY_NAMES = frozenset({'null'})

FORWARD_MAP_DIRECTIVES = (
    'map',
    'map_with_referer',
    'map_with_recv_port',
    'regex_map',
    'regex_map_with_referer',
    'regex_map_with_recv_port',
)

DEFAULT_PORTS = {'http': 80, 'https': 443, 'ws': 80, 'wss': 443}


class ConfigError(Exception):
    """A parent.config line that ATS itself would reject."""


class Record:
    """Value equality and a readable repr over the attributes named in FIELDS."""

    FIELDS: Tuple[str, ...] = ()

    __hash__ = None  # mutable, so not hashable

    def __eq__(self, other: object) -> bool:
        if type(other) is not type(self):
            return NotImplemented
        return all(getattr(self, f) == getattr(other, f) for f in self.FIELDS)

    def __repr__(self) -> str:
        return '{}({})'.format(type(self).__name__, ', '.join('{}={!r}'.format(f, getattr(self, f)) for f in self.FIELDS))


class Parent(Record):
    """One parent entry, host:port[|weight][&hash_string]."""

    FIELDS = ('host', 'port', 'weight', 'hash_string')

    def __init__(self, host: str, port: int, weight: float = 1.0, hash_string: Optional[str] = None) -> None:
        self.host = host
        self.port = port
        self.weight = weight
        self.hash_string = hash_string


class ParentLine(Record):
    """A parsed parent.config rule.

    dest_type/dest_value are the primary specifier; modifiers are the
    secondary specifiers in file order; directives are the remaining
    label=value pairs that configure parent selection, keyed by lower-cased
    label.
    """

    FIELDS = (
        'lineno',
        'text',
        'dest_type',
        'dest_value',
        'modifiers',
        'directives',
        'parents',
        'secondary_parents',
        'warnings',
        'strategy',
    )

    def __init__(
        self,
        lineno: int,
        text: str,
        dest_type: str,
        dest_value: str,
        modifiers: List[Tuple[str, str]],
        directives: Dict[str, str],
    ) -> None:
        self.lineno = lineno
        self.text = text
        self.dest_type = dest_type
        self.dest_value = dest_value
        self.modifiers = modifiers
        self.directives = directives
        self.parents: List[Parent] = []
        self.secondary_parents: List[Parent] = []
        self.warnings: List[str] = []
        self.strategy: Optional['Strategy'] = None
        # Why remap rules that can reach this line are left for manual
        # review, or None when the line converts.
        self.unbindable: Optional[str] = None

    @property
    def goes_direct_only(self) -> bool:
        """True when the line sends matching requests to the origin without any parent."""
        return not self.parents

    def describe(self) -> str:
        mods = ' '.join(f'{k}={v}' for k, v in self.modifiers)
        return f'{self.dest_type}={self.dest_value}' + (f' {mods}' if mods else '')


class Strategy(Record):
    """A strategy to emit.

    fields holds the scalar strategy keys in output order, groups the host
    groups (primary first), and failover the failover map, empty when no
    failover behaviour was configured.
    """

    FIELDS = ('name', 'fields', 'groups', 'failover', 'source_lines')

    def __init__(self, name: str, fields: Dict[str, object], groups: List[List[Parent]], failover: Dict[str, object]) -> None:
        self.name = name
        self.fields = fields
        self.groups = groups
        self.failover = failover
        self.source_lines: List[int] = []

    def identity(self) -> tuple:
        """Everything that determines behaviour; lines with equal identities share a strategy."""
        return (
            tuple(self.fields.items()),
            tuple(tuple((p.host, p.port, p.weight, p.hash_string) for p in g) for g in self.groups),
            tuple((k, tuple(v) if isinstance(v, list) else v) for k, v in self.failover.items()),
        )


# ---------------------------------------------------------------------------
# parent.config parsing
# ---------------------------------------------------------------------------


def tokenize_config_line(line: str) -> List[Tuple[str, str]]:
    """Split a matcher config line into (label, value) pairs.

    Follows parseConfigLine() in MatcherUtils.cc: values are whitespace
    terminated unless double quoted, and inside quotes a backslash escapes the
    next character.
    """
    pairs: List[Tuple[str, str]] = []
    i = 0
    n = len(line)
    while i < n:
        while i < n and line[i].isspace():
            i += 1
        if i >= n:
            break
        eq = line.find('=', i)
        if eq < 0:
            raise ConfigError(f'expected label=value near "{line[i:]}"')
        label = line[i:eq]
        if not label or any(c.isspace() for c in label):
            raise ConfigError(f'malformed label "{line[i:eq]}"')
        i = eq + 1
        if i < n and line[i] == '"':
            i += 1
            value_chars: List[str] = []
            while i < n and line[i] != '"':
                if line[i] == '\\' and i + 1 < n:
                    i += 1
                value_chars.append(line[i])
                i += 1
            if i >= n:
                raise ConfigError(f'unterminated quote in value of "{label}"')
            i += 1
            value = ''.join(value_chars)
        else:
            # parseConfigLine() drops a leading backslash and rejects the line
            # when a later character is a backslash before a digit or non-ASCII.
            first = i
            start = i + 1 if i < n and line[i] == '\\' else i
            while i < n and not line[i].isspace():
                if i > first and ((line[i] == '\\' and i + 1 < n and line[i + 1].isdigit()) or ord(line[i]) > 127):
                    raise ConfigError(f'unrecognized encoding scheme in value of "{label}"')
                i += 1
            value = line[start:i]
        pairs.append((label, value))
    return pairs


def sscanf_int(text: str) -> Optional[int]:
    """sscanf("%d"): the leading integer of text, or None when there is none."""
    m = re.match(r'\s*([+-]?\d+)', text)
    return int(m.group(1)) if m else None


def sscanf_float(text: str) -> Optional[float]:
    """sscanf("%f"): the leading decimal float of text, or None when there is none."""
    m = re.match(r'\s*([+-]?(?:(?:\d+\.?\d*|\.\d+)(?:[eE][+-]?\d+)?|inf(?:inity)?|nan))', text, re.IGNORECASE)
    return float(m.group(1)) if m else None


def parse_parent_list(value: str) -> List[Parent]:
    """Parse a parent= / secondary_parent= value as ParentRecord::ProcessParents() does.

    Each entry is host:port[|weight][&hash_string].  The port and weight are
    read with sscanf(), and only entries without a hash string are checked for
    trailing characters, after the weight when there is one, else after the
    port; ATS accepts or rejects the same entries.
    """
    parents: List[Parent] = []
    for token in re.split(r'[;,\s]+', value.strip()):
        if not token:
            continue
        colon = token.find(':')
        if colon < 0:
            raise ConfigError(f'no parent port specified for "{token}"')
        port = sscanf_int(token[colon + 1 :])
        if port is None:
            raise ConfigError(f'malformed parent port in "{token}"')
        bar = token.find('|')
        weight = 1.0
        if bar >= 0:
            parsed = sscanf_float(token[bar + 1 :])
            if parsed is None:
                raise ConfigError(f'malformed parent weight in "{token}"')
            weight = parsed
        amp = token.find('&')
        if amp < 0:
            rest = token[(bar if bar >= 0 else colon) + 1 :]
            if rest.lstrip('0123456789.').strip():
                raise ConfigError(f'garbage trailing entry or invalid separator in "{token}"')
        host = token[:colon]
        if not host:
            raise ConfigError('parent string is empty')
        if len(host) > MAXDNAME:
            raise ConfigError(f'parent hostname is too long in "{token}"')
        hash_string = token[amp + 1 :] if amp >= 0 else None
        if hash_string is not None and len(hash_string) > MAXDNAME:
            raise ConfigError(f'parent hash string is too long in "{token}"')
        parents.append(Parent(host=host, port=port, weight=weight, hash_string=hash_string))
    if not parents:
        raise ConfigError('no parents specified')
    return parents


def parse_parent_config(text: str) -> Tuple[List[ParentLine], List[str]]:
    """Parse parent.config text into rules plus a list of errors for rejected lines."""
    rules: List[ParentLine] = []
    errors: List[str] = []
    for lineno, raw in enumerate(text.splitlines(), start=1):
        line = raw.strip()
        if not line or line.startswith('#'):
            continue
        try:
            rules.append(parse_parent_line(lineno, line))
        except ConfigError as e:
            errors.append(f'parent.config line {lineno}: skipped, {e}: {line}')
    return rules, errors


def check_directive(key: str, value: str) -> None:
    """Reject a directive value ParentRecord::Init() rejects.

    Every occurrence is checked, since ATS fails the line on an invalid value
    even when a later occurrence of the directive would be valid.
    """
    lowered = value.lower()
    if key == 'round_robin' and lowered not in ROUND_ROBIN_TO_POLICY:
        raise ConfigError(f'invalid argument to round_robin: "{value}"')
    if key in ('go_direct', 'parent_is_proxy') and lowered not in ('true', 'false'):
        raise ConfigError(f'invalid argument to {key}: "{value}"')
    if key == 'parent_retry' and lowered not in ('simple_retry', 'unavailable_server_retry', 'both'):
        raise ConfigError(f'invalid argument to parent_retry: "{value}"')
    if key in ('max_simple_retries', 'max_unavailable_server_retries') and not 1 <= atoi(value) < MAX_RETRIES:
        raise ConfigError(f'invalid argument to {key}, must be between 1 and {MAX_RETRIES - 1}: "{value}"')
    if key == 'hash_replicas' and atoi(value) <= 0:
        raise ConfigError(f'invalid argument to hash_replicas, must be greater than 0: "{value}"')


def port_range(value: str) -> Tuple[int, int]:
    """The (start, end) of a port modifier, parsed and validated as PortMod::make() does."""
    parts = [x for x in value.split('-') if x]
    if not parts or len(parts) > 2 or not all(re.match(r'\s*[+-]?\d', x) for x in parts):
        raise ConfigError(f'invalid port modifier "{value}"')
    start, end = atoi(parts[0]), atoi(parts[-1])
    if end < start:
        raise ConfigError(f'invalid port modifier "{value}", end port < start port')
    return start, end


def check_modifier(key: str, value: str) -> None:
    """Reject a modifier value ControlBase::ProcessModifiers() rejects; scheme and time are not checked."""
    if key == 'internal' and value.lower() not in ('true', 'false'):
        raise ConfigError(f'invalid internal modifier "{value}", must be true or false')
    if key == 'port':
        port_range(value)
    if key == 'iport' and not re.match(r'\s*[+-]?\d', value):
        raise ConfigError(f'invalid iport modifier "{value}"')
    if key == 'src_ip':
        try:
            extract_ip_range(value)
        except ConfigError as e:
            raise ConfigError(f'invalid src_ip modifier "{value}": {e}') from e


IpAddress = Union[ipaddress.IPv4Address, ipaddress.IPv6Address]


def ip_order(addr: IpAddress) -> Tuple[int, int]:
    """Sort key that puts every IPv4 address before every IPv6 one, as ats_ip_addr_cmp() does."""
    return (addr.version, int(addr))


def extract_ip_range(spec: str) -> Tuple[IpAddress, IpAddress]:
    """The first and last address of a src_ip value: an address, a-b range or IPv4 CIDR.

    Follows ExtractIpRange() in MatcherUtils.cc, and raises ConfigError for the
    values it rejects, which make ATS skip the line.
    """
    toks = [x for x in re.split(r'[-/]', spec) if x]
    if not toks:
        raise ConfigError('no IP address given')
    if len(toks) > 2:
        raise ConfigError('malformed IP range')
    try:
        lo = ipaddress.ip_address(toks[0])
    except ValueError as e:
        raise ConfigError('malformed IP address') from e
    if len(toks) == 1:
        return lo, lo
    if '/' in spec:
        if lo.version != 4:
            raise ConfigError('Masks supported only for IPv4')
        bits = sscanf_int(toks[1])
        if bits is None:
            raise ConfigError('bad mask specification')
        if not 0 <= bits <= 32:
            raise ConfigError('invalid mask specification')
        net = ipaddress.ip_network(f'{lo}/{bits}', strict=False)
        return net[0], net[-1]
    try:
        hi = ipaddress.ip_address(toks[1])
    except ValueError as e:
        raise ConfigError('malformed ip address at range end') from e
    if ip_order(lo) > ip_order(hi):
        raise ConfigError('range start greater than range end')
    return lo, hi


def suffix_tokens(value: str) -> List[str]:
    """The suffixes of a suffix modifier; empty tokens are dropped, as MultiTextMod::set() does."""
    return [x for x in value.split(',') if x]


def parse_parent_line(lineno: int, line: str) -> ParentLine:
    dest_type = dest_value = None
    modifiers: List[Tuple[str, str]] = []
    directives: Dict[str, str] = {}
    for label, value in tokenize_config_line(line):
        key = label.lower()
        if key in DEST_TAGS:
            if dest_type is not None:
                raise ConfigError('multiple destinations specified')
            dest_type, dest_value = key, value
        elif key in MODIFIER_TAGS:
            check_modifier(key, value)
            modifiers.append((key, value))
        else:
            if key == 'primary_parent':
                key = 'parent'
            if key not in DIRECTIVES:
                raise ConfigError(f'unknown directive "{label}"')
            if key in directives and key in SINGLE_DIRECTIVES:
                raise ConfigError(f'"{label}" specified more than once')
            check_directive(key, value)
            directives[key] = value
    if dest_type is None:
        raise ConfigError('no destination specifier')

    rule = ParentLine(lineno, line, dest_type, dest_value, modifiers, directives)
    if 'parent' in directives:
        rule.parents = parse_parent_list(directives['parent'])
    if 'secondary_parent' in directives:
        rule.secondary_parents = parse_parent_list(directives['secondary_parent'])
    if not rule.parents and directives.get('go_direct', 'true').lower() == 'false':
        raise ConfigError('go_direct=false but no parent specified')
    return rule


# ---------------------------------------------------------------------------
# translation to strategies
# ---------------------------------------------------------------------------


def parse_bool(rule: ParentLine, key: str, default: bool) -> bool:
    value = rule.directives.get(key)
    if value is None:
        return default
    if value.lower() == 'true':
        return True
    if value.lower() == 'false':
        return False
    raise ConfigError(f'invalid argument to {key}: "{value}"')


def atoi(value: str) -> int:
    """C atoi(): the leading integer of value, or 0 when it does not start with one."""
    m = re.match(r'\s*([+-]?\d+)', value)
    return int(m.group(1)) if m else 0


def strtoull(value: str) -> int:
    """C strtoull() in base 10: the leading integer of value, negatives wrapped and overflow saturated as in C."""
    m = re.match(r'\s*([+-]?)(\d+)', value)
    if not m:
        return 0
    n = min(int(m.group(2)), ULLONG_MAX)
    return (ULLONG_MAX + 1 - n) % (ULLONG_MAX + 1) if m.group(1) == '-' else n


def strategy_codes(rule: ParentLine, key: str, codes: List[int]) -> List[int]:
    """codes without those the strategy loader ignores (it accepts 301-598)."""
    kept = [c for c in codes if c < STRATEGY_MAX_CODE]
    if len(kept) != len(codes):
        rule.warnings.append(f'{key}: strategies ignore code 599, so it is dropped')
    return kept


def parse_codes(rule: ParentLine, key: str, low: int, high: int) -> List[int]:
    """A retry response list as SimpleRetryResponseCodes / UnavailableServerResponseCodes parse it.

    Codes outside low..high are dropped with a warning, as ATS does, so an
    explicit list can end up empty.
    """
    codes: List[int] = []
    for item in re.split(r'[,\s]+', rule.directives[key]):
        if not item:
            continue
        code = atoi(item)
        if low <= code <= high:
            codes.append(code)
        else:
            rule.warnings.append(f'ignored response code "{item}" in {key}, not in {low}-{high}')
    return sorted(set(codes))


def strategy_base_name(rule: ParentLine) -> str:
    """Build a readable name from the short destination hostname or selector type."""
    if rule.dest_type in ('dest_domain', 'dest_host') and rule.dest_value not in ('.', ''):
        label = rule.dest_value.strip('.')
        try:
            ipaddress.ip_address(label)
        except ValueError:
            label = label.split('.', 1)[0]
    else:
        label = rule.dest_type
    label = re.sub(r'[^A-Za-z0-9._-]+', '_', label).strip('_') or rule.dest_type
    return label


def invalid_ports(parents: List[Parent]) -> List[int]:
    """The ports of parents outside 1-65535, which parent.config accepts but strategies.yaml does not."""
    return sorted({p.port for p in parents if not 1 <= p.port <= 65535})


def translate_rule(rule: ParentLine) -> Optional[Strategy]:
    """Build the strategy for a parent.config line.

    Returns None when the line names no parents, which means matching requests
    go direct and no strategy is needed.  Behaviour that strategies cannot
    express exactly is recorded in rule.warnings.
    """
    d = rule.directives

    if rule.dest_type in ('url_regex', 'host_regex') and not python_regex_compiles(rule.dest_value):
        rule.warnings.append(
            f'{rule.dest_type} "{rule.dest_value}" does not compile with Python re; ATS rejects the line if PCRE '
            'cannot compile it either, so check it'
        )

    # Values were validated by check_directive() while parsing.
    policy = ROUND_ROBIN_TO_POLICY[d.get('round_robin', 'false').lower()]
    go_direct = parse_bool(rule, 'go_direct', True)
    parent_is_proxy = parse_bool(rule, 'parent_is_proxy', True)
    retry = d.get('parent_retry', '').lower()
    max_simple_retries = atoi(d.get('max_simple_retries', '1'))
    max_unavailable_retries = atoi(d.get('max_unavailable_server_retries', '1'))

    if rule.goes_direct_only:
        if not parent_is_proxy:
            rule.unbindable = 'has parent_is_proxy=false and no parents, so ATS fails those requests'
            rule.warnings.append(
                'parent_is_proxy=false without parents makes ATS fail matching requests; remap rules it applies to '
                'are left for manual review'
            )
        return None

    # parent.config takes any integer port, but the strategy loader drops a
    # strategy with a host port outside 1-65535 and remap then rejects the
    # rule naming it.
    bad_ports = invalid_ports(rule.parents + rule.secondary_parents)
    if bad_ports:
        ports = ', '.join(str(p) for p in bad_ports)
        rule.unbindable = f'has parent port {ports}, which strategies.yaml does not accept'
        rule.warnings.append(
            f'parent port {ports} is outside 1-65535, which strategies.yaml rejects; no strategy is written and '
            'remap rules it applies to are left for manual review'
        )
        return None

    fields: Dict[str, object] = {'policy': policy}

    if policy == 'consistent_hash':
        # parent.config hashes path+query unless qstring=ignore; the strategies
        # default is path only, so the key is always written out.
        fields['hash_key'] = 'path' if d.get('qstring', 'consider').lower() == 'ignore' else 'path+query'
        # parent.config always prefers a URL set via TSHttpTxnParentSelectionUrlSet()
        # and falls back to the request URL, which is what hash_url: parent does.
        fields['hash_url'] = 'parent'
        for key in ('hash_algorithm', 'hash_seed0', 'hash_seed1', 'hash_replicas'):
            if key in d:
                if key == 'hash_algorithm':
                    fields[key] = d[key]
                elif key == 'hash_replicas':
                    fields[key] = atoi(d[key])
                else:
                    fields[key] = strtoull(d[key])
        missing = [key for key in ('hash_algorithm', 'hash_seed0', 'hash_seed1', 'hash_replicas') if key not in d]
        if missing:
            rule.warnings.append(
                f'parent.config takes {", ".join(missing)} from the proxy.config.http.parent_proxy.consistent_hash_* '
                'records, which strategies ignore (siphash24, seeds 0, 1024 replicas); add them to the line if those '
                'records are set'
            )
    else:
        if 'qstring' in d:
            rule.warnings.append('qstring only affects consistent_hash; ignored')
        for key in ('hash_algorithm', 'hash_seed0', 'hash_seed1', 'hash_replicas'):
            if key in d:
                rule.warnings.append(f'{key} only applies to consistent_hash; ignored')

    # parent.config only falls back to the origin when the parents are proxies;
    # with parent_is_proxy=false an exhausted parent list fails the request.
    # Strategies go direct regardless, so go_direct has to be turned off.
    if go_direct and not parent_is_proxy:
        rule.warnings.append('go_direct=true has no effect with parent_is_proxy=false; strategy uses go_direct: false')
    fields['go_direct'] = go_direct and parent_is_proxy
    fields['parent_is_proxy'] = parent_is_proxy
    if 'ignore_self_detect' in d:
        fields['ignore_self_detect'] = d['ignore_self_detect'].lower() == 'true'
    if 'host_override' in d:
        fields['host_override'] = d['host_override'].lower() == 'true'

    groups = [rule.parents]
    failover: Dict[str, object] = {}

    if rule.secondary_parents:
        if policy != 'consistent_hash':
            rule.warnings.append('secondary_parent is only used with round_robin=consistent_hash; dropped')
        else:
            groups.append(rule.secondary_parents)
            # ATS reads the mode with atoi() and treats anything but 2 or 3 as 1.
            mode = atoi(d.get('secondary_mode', '1'))
            if mode == 2:
                failover['ring_mode'] = 'exhaust_ring'
            else:
                failover['ring_mode'] = 'alternate_ring'
                if mode == 3:
                    rule.warnings.append(
                        'secondary_mode=3 (use the secondary ring only when the first choice is marked down) has no '
                        'strategy equivalent; using alternate_ring'
                    )
                else:
                    rule.warnings.append(
                        f'secondary_mode={mode} retries on the secondary ring until it is exhausted; alternate_ring '
                        'also starts retries on the secondary ring but then alternates between rings'
                    )
    elif 'secondary_mode' in d:
        rule.warnings.append('secondary_mode without secondary_parent has no effect; ignored')

    simple = retry in ('simple_retry', 'both')
    unavailable = retry in ('unavailable_server_retry', 'both')
    for key, enabled in (
        ('simple_server_retry_responses', simple),
        ('max_simple_retries', simple),
        ('unavailable_server_retry_responses', unavailable),
        ('max_unavailable_server_retries', unavailable),
    ):
        if key in d and not enabled:
            rule.warnings.append(f'{key} ignored because parent_retry does not enable it (same as parent.config)')
    # ATS uses the default code only when the list is absent; an explicit list
    # with no valid code disables that kind of retry, which a strategy without
    # the codes key does too.
    if simple:
        failover['max_simple_retries'] = max_simple_retries
        key = 'simple_server_retry_responses'
        codes = strategy_codes(rule, key, parse_codes(rule, key, 400, 599)) if key in d else list(DEFAULT_SIMPLE_RETRY_CODES)
        if codes:
            failover['response_codes'] = codes
        else:
            rule.warnings.append(f'{key} has no valid code, so simple retry never triggers')
    if unavailable:
        failover['max_unavailable_retries'] = max_unavailable_retries
        key = 'unavailable_server_retry_responses'
        codes = strategy_codes(rule, key, parse_codes(rule, key, 500, 599)) if key in d else list(DEFAULT_UNAVAILABLE_RETRY_CODES)
        if codes:
            failover['markdown_codes'] = codes
        else:
            rule.warnings.append(f'{key} has no valid code, so unavailable server retry never triggers')
    if failover:
        failover['health_check'] = ['passive']

    return Strategy(name=strategy_base_name(rule), fields=fields, groups=groups, failover=failover)


def default_parent_strategy(value: str, strategies: List[Strategy]) -> Strategy:
    """Strategy equivalent of proxy.config.http.parent_proxies (ParentRecord::DefaultInit).

    Its name is chosen not to collide with any of strategies.
    """
    parents = parse_parent_list(value)
    bad_ports = invalid_ports(parents)
    if bad_ports:
        raise ConfigError(f'parent port {", ".join(str(p) for p in bad_ports)} is outside 1-65535, which strategies.yaml rejects')
    used_names = RESERVED_STRATEGY_NAMES | {s.name for s in strategies}
    return Strategy(
        name=unique_strategy_name('parent-default', used_names),
        fields={'policy': 'first_live', 'go_direct': True, 'parent_is_proxy': True},
        groups=[parents],
        failover={},
    )


def unique_strategy_name(base_name: str, used_names: Set[str]) -> str:
    """Return a strategy name that does not collide with an existing name."""
    name = base_name
    suffix = 2
    while name in used_names:
        name = f'{base_name}-{suffix}'
        suffix += 1
    return name


def build_strategies(rules: List[ParentLine], errors: List[str]) -> List[Strategy]:
    """Translate every rule, sharing one strategy between lines that behave identically."""
    by_identity: Dict[tuple, Strategy] = {}
    used_names: Set[str] = set(RESERVED_STRATEGY_NAMES)
    strategies: List[Strategy] = []
    kept: List[ParentLine] = []
    for rule in rules:
        try:
            strategy = translate_rule(rule)
        except (ConfigError, ValueError) as e:
            errors.append(f'parent.config line {rule.lineno}: skipped, {e}: {rule.text}')
            continue
        kept.append(rule)
        if strategy is None:
            continue
        identity = strategy.identity()
        # strict and latched rotate through the parents with state kept per
        # parent.config line, but per strategy once converted, so lines sharing
        # a strategy would share the rotation.
        if strategy.fields['policy'] in STATEFUL_POLICIES:
            identity += (rule.lineno,)
        existing = by_identity.get(identity)
        if existing is not None:
            existing.source_lines.append(rule.lineno)
            rule.strategy = existing
            continue
        strategy.name = unique_strategy_name(strategy.name, used_names)
        used_names.add(strategy.name)
        strategy.source_lines.append(rule.lineno)
        by_identity[identity] = strategy
        strategies.append(strategy)
        rule.strategy = strategy
    rules[:] = kept
    return strategies


# ---------------------------------------------------------------------------
# strategies.yaml output
# ---------------------------------------------------------------------------


# Plain scalars YAML 1.1 reads as booleans or null.
YAML_WORDS = ('true', 'false', 'yes', 'no', 'on', 'off', 'null', '~')


def yaml_scalar(value: object) -> str:
    if isinstance(value, bool):
        return 'true' if value else 'false'
    if isinstance(value, (int, float)):
        return str(value)
    s = str(value)
    if re.fullmatch(r'[A-Za-z0-9._+][A-Za-z0-9._+-]*', s) and s.lower() not in YAML_WORDS:
        return s
    return '"' + s.replace('\\', '\\\\').replace('"', '\\"') + '"'


def render_strategies(strategies: List[Strategy], rules: List[ParentLine]) -> str:
    out = [
        '# Generated by tools/parent2strategies/parent2strategies.py from parent.config.',
        '# Review the conversion report before deploying.',
        'strategies:',
    ]
    if not strategies:
        out[-1] = 'strategies: []'
    group_counts: Dict[tuple, int] = {}
    for strategy in strategies:
        for group in strategy.groups:
            group_key = tuple((p.host, p.port, p.weight, p.hash_string) for p in group)
            group_counts[group_key] = group_counts.get(group_key, 0) + 1
    group_anchors: Dict[tuple, str] = {}
    for group_key, count in group_counts.items():
        if 1 < count:
            group_anchors[group_key] = f'parent-group-{len(group_anchors) + 1}'
    emitted_anchors: Set[tuple] = set()
    for s in strategies:
        out.append('')
        for lineno in s.source_lines:
            out.append(f'  # parent.config line {lineno}' if lineno > 0 else '  # proxy.config.http.parent_proxies')
        out.append(f'  - strategy: {yaml_scalar(s.name)}')
        for key, value in s.fields.items():
            out.append(f'    {key}: {yaml_scalar(value)}')
        out.append('    groups:')
        for group in s.groups:
            group_key = tuple((p.host, p.port, p.weight, p.hash_string) for p in group)
            anchor = group_anchors.get(group_key)
            if anchor is not None:
                if group_key in emitted_anchors:
                    out.append(f'      - *{anchor}')
                    continue
                out.append(f'      - &{anchor}')
                emitted_anchors.add(group_key)
            first = True
            for p in group:
                if anchor is not None:
                    lead = '        - '
                else:
                    lead = '      - - ' if first else '        - '
                first = False
                out.append(f'{lead}host: {yaml_scalar(p.host)}')
                # No scheme on the host or the strategy: they then always
                # pair up, and parent.config ports are scheme independent.
                out.append('          protocol:')
                out.append(f'            - port: {p.port}')
                out.append(f'          weight: {p.weight}')
                if p.hash_string is not None:
                    out.append(f'          hash_string: {yaml_scalar(p.hash_string)}')
        if s.failover:
            out.append('    failover:')
            for key, value in s.failover.items():
                if isinstance(value, list):
                    out.append(f'      {key}:')
                    out.extend(f'        - {yaml_scalar(v)}' for v in value)
                else:
                    out.append(f'      {key}: {yaml_scalar(value)}')
    return '\n'.join(out) + '\n'


# ---------------------------------------------------------------------------
# binding remap rules to strategies
# ---------------------------------------------------------------------------


class Match(enum.Enum):
    """Whether a parent.config condition holds for every request of a remap rule."""

    NEVER = 0
    MAYBE = 1
    ALWAYS = 2


def combine(results: List[Match]) -> Match:
    if any(r is Match.NEVER for r in results):
        return Match.NEVER
    if all(r is Match.ALWAYS for r in results):
        return Match.ALWAYS
    return Match.MAYBE


class Target(Record):
    """The fixed part of every request URL a remap rule produces.

    host is None when it is not known statically (a regex_map substitution),
    raw_host is host in the case remap.config spells it, which is what
    host_regex sees, and path is the target path without its leading slash, or
    None when it contains a substitution.
    """

    FIELDS = ('url', 'scheme', 'host', 'port', 'path', 'raw_host')

    def __init__(
        self, url: str, scheme: str, host: Optional[str], port: int, path: Optional[str], raw_host: Optional[str] = None
    ) -> None:
        self.url = url
        self.scheme = scheme
        self.host = host
        self.raw_host = raw_host if raw_host is not None else host
        self.port = port
        self.path = path


def parse_target(url: str) -> Optional[Target]:
    try:
        parts = urlsplit(url)
        port = parts.port
    except ValueError:
        return None
    scheme = parts.scheme.lower()
    if not scheme or not parts.netloc:
        return None
    host = parts.hostname
    raw_host = None
    if host is None or '$' in parts.netloc:
        host = None
    else:
        hostinfo = parts.netloc.rpartition('@')[2]
        raw_host = hostinfo[1 : hostinfo.find(']')] if hostinfo.startswith('[') else hostinfo.partition(':')[0]
    if port is None:
        port = DEFAULT_PORTS.get(scheme, 80)
    path = parts.path.lstrip('/')
    # Remapping copies the target's scheme, host, port and path but keeps the
    # client's query, so a query in the target never reaches parent selection.
    known = f'{parts.scheme}://{parts.netloc}{parts.path}'
    return Target(url=known, scheme=scheme, host=host, port=port, path=None if '$' in path else path, raw_host=raw_host)


# PCRE syntax Python's re reads differently or rejects: POSIX classes, {,n}
# quantifiers, \h, \K and \Q.
PCRE_ONLY = re.compile(r'\[\[:|\{,|\\[hKQ]')


def match_dest(rule: ParentLine, t: Target) -> Match:
    v = rule.dest_value
    if rule.dest_type in ('url_regex', 'url'):
        return match_url(rule, t)
    if rule.dest_type == 'dest_domain' and not v.strip('.'):
        return Match.ALWAYS
    if t.host is None:
        return Match.MAYBE
    host = t.host.lower()
    if rule.dest_type == 'dest_host':
        return Match.ALWAYS if host == v.lower() else Match.NEVER
    if rule.dest_type == 'dest_domain':
        domain = v.lower().strip('.')
        if not domain or host == domain or host.endswith('.' + domain):
            return Match.ALWAYS
        return Match.NEVER
    if rule.dest_type == 'host_regex':
        if PCRE_ONLY.search(v):
            return Match.MAYBE
        try:
            # The target host keeps its remap.config case and ATS does not fold it for host_regex.
            return Match.ALWAYS if re.search(v, t.raw_host) else Match.NEVER
        except re.error:
            return Match.MAYBE
    if rule.dest_type == 'dest_ip':
        # A dest_ip line makes ATS resolve the origin before parent selection
        # and match the resolved address, which is only known statically for
        # an IP literal target.
        try:
            addr = ipaddress.ip_address(host)
        except ValueError:
            return Match.MAYBE
        return Match.ALWAYS if ip_in_range(addr, v) else Match.NEVER
    return Match.MAYBE


def match_url(rule: ParentLine, t: Target) -> Match:
    """url_regex and url see the whole request URL, of which only the target prefix is known."""
    if t.host is None or t.path is None:
        return Match.MAYBE
    # ATS matches the URL after unescapifyStr() decoded %XX and turned '+' into
    # a space, so such targets are left to the generated header_rewrite
    # condition. Its [NORM] decodes %XX but not '+', which stays approximate.
    if '%' in t.url or '+' in t.url:
        return Match.MAYBE
    # A regex_map substitution anywhere in the target, query included, is
    # only known per request.
    if '$' in t.url:
        return Match.MAYBE
    if rule.dest_type == 'url':
        return Match.MAYBE if (rule.dest_value.startswith(t.url) or t.url.startswith(rule.dest_value)) else Match.NEVER
    if PCRE_ONLY.search(rule.dest_value):
        return Match.MAYBE
    try:
        m = re.search(rule.dest_value, t.url)
    except re.error:
        return Match.MAYBE
    # A match that ends inside the known prefix still holds once a path is
    # appended, unless the pattern constrains what follows it: an end anchor,
    # a lookahead, or a word boundary, which depends on the next character.
    if m and not re.search(r'\$|\\[bBzZ]|\(\?[=!]', rule.dest_value):
        return Match.ALWAYS
    return Match.MAYBE


def ip_in_range(addr: IpAddress, spec: str) -> bool:
    """Whether addr is in a dest_ip value, which swoc::IPRange::load() reads: unlike src_ip, it takes IPv6 CIDR."""
    try:
        if '/' in spec:
            return addr in ipaddress.ip_network(spec, strict=False)
        if '-' in spec:
            lo, hi = (ipaddress.ip_address(x.strip()) for x in spec.split('-', 1))
            return lo.version == addr.version and lo <= addr <= hi
        return addr == ipaddress.ip_address(spec)
    except ValueError:
        return False


def match_modifier(key: str, value: str, t: Target) -> Match:
    if key in RUNTIME_MODIFIERS:
        return Match.MAYBE
    if key == 'scheme':
        return Match.ALWAYS if value.lower() == t.scheme else Match.NEVER
    if key == 'port':
        lo, hi = port_range(value)
        return Match.ALWAYS if lo <= t.port <= hi else Match.NEVER
    if key == 'prefix':
        prefix = value.lstrip('/')
        if not prefix:
            return Match.ALWAYS
        if t.path is None:
            return Match.MAYBE
        if t.path.startswith(prefix):
            return Match.ALWAYS
        if prefix.startswith(t.path):
            return Match.MAYBE
        return Match.NEVER
    if key == 'suffix':
        tokens = suffix_tokens(value)
        if not tokens:
            return Match.NEVER
        return Match.ALWAYS if tokens == ['*'] else Match.MAYBE
    return Match.MAYBE


def evaluate(rule: ParentLine, t: Target) -> Match:
    return combine([match_dest(rule, t)] + [match_modifier(k, v, t) for k, v in rule.modifiers])


class Binding(Record):
    """The parent.config outcome for every request of one remap rule.

    final_strategy is what requests get when none of the maybe_lines match:
    the strategy of the first line that always matches, else the default
    parent strategy, else None for direct to origin.  maybe_lines are the
    earlier lines that match only some requests, in file order; when they all
    lead to final_strategy anyway they are dropped and the binding is static.
    unbindable names a line some requests may reach that cannot be converted,
    such as one ATS fails rather than sends anywhere, with the reason; it is
    None when every reachable line converts.
    """

    FIELDS = ('final_strategy', 'final_line', 'maybe_lines', 'unbindable')

    def __init__(
        self,
        final_strategy: Optional[Strategy],
        final_line: Optional[int],
        maybe_lines: Optional[List[ParentLine]] = None,
        unbindable: Optional[str] = None,
    ) -> None:
        self.final_strategy = final_strategy
        self.final_line = final_line
        self.maybe_lines = maybe_lines if maybe_lines is not None else []
        self.unbindable = unbindable

    @property
    def is_static(self) -> bool:
        return not self.maybe_lines


def bind(rules: List[ParentLine], t: Target, default: Optional[Strategy]) -> Binding:
    """Find the parent.config outcome for every request of a remap rule.

    Lines are tried in file order and the first match wins, so the outcome is
    decided once a line that always matches is reached.
    """
    maybes: List[ParentLine] = []
    final: Optional[ParentLine] = None
    for rule in rules:
        m = evaluate(rule, t)
        if m is Match.NEVER:
            continue
        if m is Match.MAYBE:
            maybes.append(rule)
            continue
        final = rule
        break

    final_strategy = final.strategy if final else default
    unbindable = next(
        (f'parent.config line {r.lineno} {r.unbindable}' for r in maybes + [final] if r is not None and r.unbindable),
        None,
    )
    if all(r.strategy is final_strategy for r in maybes):
        maybes = []
    return Binding(final_strategy, final.lineno if final else None, maybes, unbindable)


# ---------------------------------------------------------------------------
# header_rewrite generation for conditions only known per request
# ---------------------------------------------------------------------------


class Unsupported(Exception):
    """A parent.config condition header_rewrite cannot express."""


# The characters re.escape() escapes since Python 3.7; older versions escape
# every non-alphanumeric character, which would make the output depend on the
# Python version.
REGEX_SPECIAL = frozenset('()[]{}?*+-|^$\\.&~# \t\n\r\v\f')


def regex_escape(value: str) -> str:
    """Escape value for use as a literal in a header_rewrite (PCRE) regex."""
    return ''.join('\\' + c if c in REGEX_SPECIAL else c for c in value)


def hrw_operand(value: str) -> str:
    if any(c.isspace() for c in value) or '"' in value:
        raise Unsupported(f'value "{value}" contains whitespace or quotes')
    return value


def python_regex_compiles(pattern: str) -> bool:
    """Whether Python's re accepts pattern; PCRE, which ATS uses, mostly agrees."""
    try:
        re.compile(pattern)
    except re.error:
        return False
    return True


def hrw_literal(value: str) -> str:
    """A plain (non-regex) header_rewrite operand.

    Outside a regex the header_rewrite parser ends a token at '=', consumes a
    backslash as an escape and starts a %{...}, {...} or (...) token at '{'
    or '(', so values containing those cannot be passed through unchanged.
    """
    if any(c in value for c in '=\\{('):
        raise Unsupported(f'value "{value}" contains "=", a backslash, "{{" or "("')
    return hrw_operand(value)


def hrw_regex(pattern: str) -> str:
    """The /pattern/ operand of a header_rewrite condition.

    The header_rewrite parser ends a regex at the first '/' not preceded by a
    backslash, so unescaped slashes are escaped, and a pattern ending in a
    backslash cannot be expressed.
    """
    out: List[str] = []
    escaped = False
    for c in pattern:
        if escaped:
            escaped = False
        elif c == '\\':
            escaped = True
        elif c == '/':
            out.append('\\')
        out.append(c)
    body = ''.join(out)
    if body.endswith('\\'):
        raise Unsupported(f'regex "{pattern}" ends with a backslash')
    return f'/{hrw_operand(body)}/'


def ip_ranges_to_cidrs(spec: str) -> List[str]:
    """Convert a parent.config src_ip value (address, a-b range or IPv4 CIDR) to CIDR blocks."""
    lo, hi = extract_ip_range(spec)
    if lo.version != hi.version:
        # The range runs from lo to the end of IPv4 and on from the start of IPv6 to hi.
        pieces = [(lo, ipaddress.IPv4Address(2**32 - 1)), (ipaddress.IPv6Address(0), hi)]
    else:
        pieces = [(lo, hi)]
    return [str(n) for a, b in pieces for n in ipaddress.summarize_address_range(a, b)]


def hrw_conditions(rule: ParentLine, t: Target) -> List[str]:
    """header_rewrite conditions equivalent to the parts of rule that are not already decided by t.

    They run in the remap rule's own header_rewrite instance, where %{URL} is
    the request URL after the mapping was applied, the same URL parent.config
    matches against.
    """
    conds: List[str] = []
    if match_dest(rule, t) is not Match.ALWAYS:
        v = rule.dest_value
        if rule.dest_type in ('url_regex', 'host_regex') and not python_regex_compiles(v):
            raise Unsupported(f'regex "{v}" does not compile with Python re, so it is not copied into header_rewrite')
        if rule.dest_type == 'url_regex':
            # parent.config matches the percent-decoded URL; [NORM] decodes %XX
            # but, unlike unescapifyStr(), leaves '+' alone.
            conds.append(f'cond %{{URL:URL}} {hrw_regex(v)} [NORM]')
        elif rule.dest_type == 'url':
            # UrlMatcher compares the percent-decoded URL.
            conds.append(f'cond %{{URL:URL}} ={hrw_literal(v)} [NORM]')
        elif rule.dest_type == 'dest_host':
            conds.append(f'cond %{{URL:HOST}} ={hrw_literal(v)} [NOCASE]')
        elif rule.dest_type == 'dest_domain':
            domain = v.strip('.')
            host_pattern = '(?i)(^|\\.)' + regex_escape(domain) + '$'
            conds.append(f'cond %{{URL:HOST}} {hrw_regex(host_pattern)}')
        elif rule.dest_type == 'host_regex':
            conds.append(f'cond %{{URL:HOST}} {hrw_regex(v)}')
        else:
            raise Unsupported(f'{rule.dest_type} cannot be tested by header_rewrite')
    for key, value in rule.modifiers:
        if match_modifier(key, value, t) is Match.ALWAYS:
            continue
        if key == 'method':
            conds.append(f'cond %{{METHOD}} ={hrw_literal(value)} [NOCASE]')
        elif key == 'prefix':
            conds.append(f'cond %{{URL:PATH}} ={hrw_literal(value.lstrip("/"))} [PRE]')
        elif key == 'suffix':
            alternatives = '|'.join(regex_escape(x) for x in suffix_tokens(value))
            conds.append(f'cond %{{URL:PATH}} {hrw_regex("(?i)(" + alternatives + ")$")}')
        elif key == 'src_ip':
            conds.append(f'cond %{{IP:CLIENT}} {{{",".join(ip_ranges_to_cidrs(value))}}}')
        elif key == 'internal':
            flag = '' if value.lower() == 'true' else ' [NOT]'
            conds.append(f'cond %{{INTERNAL-TRANSACTION}}{flag}')
        elif key == 'scheme':
            conds.append(f'cond %{{URL:SCHEME}} ={hrw_literal(value)} [NOCASE]')
        else:
            raise Unsupported(f'{key}={value} cannot be tested by header_rewrite')
    return conds


def render_hrw(remap_lineno: int, summary: str, b: Binding, t: Target) -> str:
    """header_rewrite rules choosing the strategy for the lines that match only some requests.

    The rule's @strategy (or none, for direct) already covers requests none of
    these lines match.  A line without parents maps to "null", which clears
    the strategy; parent.config then sends the request direct as before.
    """
    out = [
        f'# Generated by tools/parent2strategies/parent2strategies.py for remap.config line {remap_lineno}:',
        f'#   {summary}',
        '# It picks the strategy for the parent.config lines that match only some requests of',
        '# this rule; requests that match none of them keep the rule\'s own @strategy.',
    ]
    for i, rule in enumerate(b.maybe_lines):
        conds = hrw_conditions(rule, t)
        out.append('')
        out.append(f'# parent.config line {rule.lineno}: {rule.text}')
        if i > 0:
            out.append('elif')
        indent = '  ' if i > 0 else ''
        out.extend(indent + c for c in conds)
        target = rule.strategy.name if rule.strategy else 'null'
        out.append(f'{indent}  set-next-hop-strategy {target}')
    return '\n'.join(out) + '\n'


def split_remap_logical_lines(text: str) -> List[Tuple[int, str]]:
    """Join backslash continued physical lines; returns (first line number, raw text with newlines)."""
    result: List[Tuple[int, str]] = []
    lines = text.split('\n')
    i = 0
    while i < len(lines):
        start = i
        chunk = lines[i]
        while chunk.rstrip('\r').endswith('\\') and i + 1 < len(lines):
            i += 1
            chunk += '\n' + lines[i]
        result.append((start + 1, chunk))
        i += 1
    return result


TOKEN_RE = re.compile(r'(?:\\(?!\r?\n)|[^\s\\])+')


class RemapResult(Record):
    """What happened to one forward mapping; changed is True when the rule was rewritten."""

    FIELDS = ('lineno', 'summary', 'message', 'changed', 'notes')

    def __init__(self, lineno: int, summary: str, message: str, changed: bool, notes: Optional[List[str]] = None) -> None:
        self.lineno = lineno
        self.summary = summary
        self.message = message
        self.changed = changed
        self.notes = notes if notes is not None else []


def hrw_file_stem(remap_name: str) -> str:
    """The part of generated header_rewrite file names that identifies the remap file.

    It keeps the files generated for an .include'd remap file apart from those
    of remap.config when both are written to the same directory.
    """
    stem = os.path.basename(remap_name)
    if stem.endswith('.config'):
        stem = stem[: -len('.config')]
    return re.sub(r'[^A-Za-z0-9._-]+', '_', stem) or 'remap'


def bind_remap(
    text: str,
    rules: List[ParentLine],
    default: Optional[Strategy],
    hrw_dir: Optional[str] = None,
    remap_name: str = 'remap.config',
) -> Tuple[str, List[RemapResult], Set[str], Dict[str, str]]:
    """Give remap.config forward mappings the strategy parent.config would have picked.

    Mappings whose outcome is fixed get @strategy=.  When hrw_dir is set,
    mappings whose outcome depends on the request also get a header_rewrite
    instance that picks the strategy per request.  Returns the new
    remap.config text, a result per forward mapping, the names of strategies
    referenced, and the header_rewrite files to write keyed by path.
    """
    out_chunks: List[str] = []
    results: List[RemapResult] = []
    used: Set[str] = set()
    hrw_files: Dict[str, str] = {}
    for lineno, chunk in split_remap_logical_lines(text):
        tokens = list(TOKEN_RE.finditer(chunk))
        if not tokens or tokens[0].group().startswith('#') or tokens[0].group().lower() not in FORWARD_MAP_DIRECTIVES:
            if tokens and tokens[0].group().lower() == '.include':
                results.append(RemapResult(lineno, chunk.strip(), 'not followed; run the tool on the included file too', False))
            out_chunks.append(chunk)
            continue
        summary = ' '.join(t.group() for t in tokens[:3])
        if len(tokens) < 3:
            out_chunks.append(chunk)
            continue
        if any(t.group().lower().startswith('@strategy=') for t in tokens):
            results.append(RemapResult(lineno, summary, 'already has @strategy, left unchanged', False))
            out_chunks.append(chunk)
            continue
        target = parse_target(tokens[2].group())
        if target is None:
            results.append(RemapResult(lineno, summary, 'target URL could not be parsed, left unchanged', False))
            out_chunks.append(chunk)
            continue

        b = bind(rules, target, default)
        if b.unbindable:
            results.append(RemapResult(lineno, summary, f'NOT BOUND: matching {b.unbindable}', False))
            out_chunks.append(chunk)
            continue
        notes: List[str] = []
        if any(t.group().lower().startswith('@plugin=') for t in tokens):
            notes.append('has remap plugins; the binding assumes they do not change the destination host or path')

        hrw_text = None
        if not b.is_static:
            candidates = ', '.join(f'{r.lineno} ({r.describe()})' for r in b.maybe_lines)
            if hrw_dir is None:
                results.append(
                    RemapResult(
                        lineno, summary, f'NOT BOUND: depends on the request; parent.config lines {candidates}', False, notes
                    )
                )
                out_chunks.append(chunk)
                continue
            try:
                hrw_text = render_hrw(lineno, summary, b, target)
            except Unsupported as e:
                results.append(
                    RemapResult(lineno, summary, f'NOT BOUND: depends on the request and {e}; lines {candidates}', False, notes)
                )
                out_chunks.append(chunk)
                continue

        if b.final_strategy is None and hrw_text is None:
            where = f'parent.config line {b.final_line}' if b.final_line else 'no parent.config line matches'
            results.append(RemapResult(lineno, summary, f'goes direct ({where}), left unchanged', False, notes))
            out_chunks.append(chunk)
            continue

        messages = []
        if b.final_strategy is not None:
            # RemapConfig.cc only honours @strategy when it is the first @ option.
            pos = tokens[2].end()
            chunk = chunk[:pos] + f' @strategy={b.final_strategy.name}' + chunk[pos:]
            where = f'parent.config line {b.final_line}' if b.final_line else 'proxy.config.http.parent_proxies'
            messages.append(f'@strategy={b.final_strategy.name} ({where})')
            used.add(b.final_strategy.name)
        if hrw_text is not None:
            path = f'{hrw_dir.rstrip("/")}/parent-{hrw_file_stem(remap_name)}-L{lineno}.conf'
            hrw_files[path] = hrw_text
            # Last in the plugin chain so it sees the URL after other plugins changed it.
            # After the last token rather than at the end of the text, which can be a dangling continuation.
            end = list(TOKEN_RE.finditer(chunk))[-1].end()
            chunk = chunk[:end] + f' @plugin=header_rewrite.so @pparam={path}' + chunk[end:]
            used.update(r.strategy.name for r in b.maybe_lines if r.strategy)
            lines = ', '.join(str(r.lineno) for r in b.maybe_lines)
            messages.append(f'header_rewrite {path} for parent.config lines {lines}')
            notes.append('a remap plugin earlier in the chain that stops the chain would skip the header_rewrite rules')
        results.append(RemapResult(lineno, summary, '; '.join(messages), True, notes))
        out_chunks.append(chunk)
    return '\n'.join(out_chunks), results, used, hrw_files


# ---------------------------------------------------------------------------
# report and command line
# ---------------------------------------------------------------------------


def render_report(
    rules: List[ParentLine],
    strategies: List[Strategy],
    errors: List[str],
    remap_results: Optional[List[RemapResult]],
    used: Optional[Set[str]],
) -> str:
    out: List[str] = ['parent.config -> strategies.yaml conversion report', '']
    if errors:
        out.append('Errors (lines not converted):')
        out.extend(f'  {e}' for e in errors)
        out.append('')

    out.append('parent.config lines:')
    for r in rules:
        if r.strategy:
            out.append(f'  line {r.lineno}: {r.describe()} -> strategy {r.strategy.name}')
        else:
            out.append(f'  line {r.lineno}: {r.describe()} -> go direct, no strategy needed')
        runtime = [k for k, _ in r.modifiers if k in RUNTIME_MODIFIERS + ('suffix',)]
        if runtime:
            out.append(
                f'      note: {", ".join(runtime)} can only be decided per request; '
                'remap rules it affects need header_rewrite (--hrw-dir) or manual review'
            )
        out.extend(f'      warning: {w}' for w in r.warnings)
    out.append('')

    if remap_results is not None:
        out.append('remap.config rules:')
        for res in remap_results:
            out.append(f'  line {res.lineno}: {res.summary}')
            out.append(f'      {res.message}')
            out.extend(f'      note: {n}' for n in res.notes)
        out.append('')
        bound = sum(1 for r in remap_results if r.changed)
        unbound = sum(1 for r in remap_results if r.message.startswith('NOT BOUND'))
        included = sum(1 for r in remap_results if r.message.startswith('not followed'))
        summary = f'Summary: {bound} remap rule(s) given a strategy, {unbound} left for manual review'
        if included:
            summary += f', {included} .include file(s) not converted'
        out.append(summary + '.')
        unused = [s.name for s in strategies if used is not None and s.name not in used]
        if unused:
            out.append(f'Strategies not attached to any remap rule: {", ".join(unused)}')
        out.append('')

    out.extend(
        [
            'General notes:',
            '  - A remap rule without @strategy still uses parent.config while parent.config is loaded.',
            '    Requests that match no remap rule (forward proxy) get no @strategy; only a global',
            '    header_rewrite set-next-hop-strategy rule could give them one.',
            '  - consistent_hash strategies use hash_url: parent. A URL set by a plugin through',
            '    TSHttpTxnParentSelectionUrlSet() is hashed on its path+query instead of the whole URL,',
            '    so those requests may land on a different parent than under parent.config.',
            '  - With proxy.config.http.parent_proxy.self_detect=1 parent.config drops this host from its',
            '    parent lists; strategies only mark it down, so consistent hash rings can differ.',
            '  - Clear proxy.config.http.parent_proxies once parent.config is retired. Remap rules that',
            '    go direct carry no @strategy, and set-next-hop-strategy null hands the request back to',
            '    parent.config, so both would otherwise use the default parents instead of the origin.',
            '    Where parent_proxies applied, the strategy from --default-parent is attached explicitly.',
            '  - parent.config decodes + to a space before url_regex/url matching; the generated',
            '    header_rewrite [NORM] conditions do not, so a regex looking for a space or + can',
            '    decide differently for URLs that contain +.',
            '  - Strategies mark this host down whenever it appears in a host group, whatever',
            '    proxy.config.http.parent_proxy.self_detect says; set ignore_self_detect: true where',
            '    parent.config ran with self_detect=0 and listed this host.',
            '  - The proxy.config.http.parent_proxy.consistent_hash_algorithm, _seed0, _seed1 and',
            '    _replicas records do not apply to strategies, which default to siphash24, seeds 0 and',
            '    1024 replicas; a consistent_hash line that does not set these hashes differently if',
            '    those records are set.',
            '  - With proxy.config.regex.anchor_policy_rules=1 ATS anchors url_regex and host_regex to',
            '    the whole URL or host. Neither the binding of remap rules nor the generated',
            '    header_rewrite regexes are anchored, so review every url_regex and host_regex line.',
            '  - The other proxy.config.http.parent_proxy.* records (retry_time, fail_threshold, ...)',
            '    apply to strategies too and need no conversion.',
        ]
    )
    return '\n'.join(out) + '\n'


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description='Best effort conversion of parent.config to strategies.yaml, optionally binding remap.config rules.'
    )
    parser.add_argument('parent_config', help='parent.config to convert')
    parser.add_argument('-o', '--output', help='strategies.yaml to write (default: stdout)')
    parser.add_argument('--remap', help='remap.config whose forward mappings should get @strategy=')
    parser.add_argument('--remap-out', help='where to write the updated remap.config (required with --remap)')
    parser.add_argument(
        '--default-parent',
        metavar='PARENTS',
        help='value of proxy.config.http.parent_proxies, used when no parent.config line matches',
    )
    parser.add_argument(
        '--hrw-dir',
        metavar='DIR',
        help='write header_rewrite rules here for remap rules whose parent.config outcome depends on the request; '
        'the path is used as given in @pparam, where ATS resolves a relative DIR against its config directory, so '
        'a relative DIR is written next to --remap-out, which should be in that config directory',
    )
    parser.add_argument('--report', help='write the conversion report here (default: stderr)')
    args = parser.parse_args(argv)

    if args.remap and not args.remap_out:
        parser.error('--remap requires --remap-out')
    if args.hrw_dir and not args.remap:
        parser.error('--hrw-dir requires --remap')

    with open(args.parent_config, encoding='utf-8') as f:
        rules, errors = parse_parent_config(f.read())
    strategies = build_strategies(rules, errors)

    default = None
    if args.default_parent:
        try:
            default = default_parent_strategy(args.default_parent, strategies)
        except ConfigError as e:
            parser.error(f'--default-parent: {e}')
        default.source_lines.append(0)
        strategies.append(default)

    remap_results = used = None
    if args.remap:
        with open(args.remap, encoding='utf-8') as f:
            new_remap, remap_results, used, hrw_files = bind_remap(f.read(), rules, default, args.hrw_dir, args.remap)
        with open(args.remap_out, 'w', encoding='utf-8') as f:
            f.write(new_remap)
        config_dir = os.path.dirname(os.path.abspath(args.remap_out))
        for path, content in hrw_files.items():
            fs_path = os.path.join(config_dir, path)
            os.makedirs(os.path.dirname(fs_path), exist_ok=True)
            with open(fs_path, 'w', encoding='utf-8') as f:
                f.write(content)

    yaml_text = render_strategies(strategies, rules)
    if args.output:
        with open(args.output, 'w', encoding='utf-8') as f:
            f.write(yaml_text)
    else:
        sys.stdout.write(yaml_text)

    report = render_report(rules, strategies, errors, remap_results, used)
    if args.report:
        with open(args.report, 'w', encoding='utf-8') as f:
            f.write(report)
    else:
        sys.stderr.write(report)
    return 0


if __name__ == '__main__':
    sys.exit(main())
