'''
Validate the cache freshness fields produced by test_cache_freshness_fields.py.
'''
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

import pathlib
import sys


def load_log_entries(log_path: pathlib.Path) -> dict[str, tuple[int, int, str, str]]:
    """Parse each transaction once, requiring all five log fields.

    :param log_path: Path to the completed cache freshness access log.
    """
    entries: dict[str, tuple[int, int, str, str]] = {}

    for line_number, line in enumerate(log_path.read_text(encoding='utf-8').splitlines(), start=1):
        fields = line.split()
        if len(fields) != 5:
            raise ValueError(f'{log_path}:{line_number}: expected 5 fields, got {len(fields)}: {line!r}')

        uuid, freshness_limit, current_age, cache_result, cache_write_result = fields
        if uuid in entries:
            raise ValueError(f'{log_path}:{line_number}: duplicate UUID {uuid!r}')

        entries[uuid] = (int(freshness_limit), int(current_age), cache_result, cache_write_result)

    return entries


def main() -> int:
    """Validate the thirteen cache outcomes and report any mismatched field."""
    try:
        entries = load_log_entries(pathlib.Path(sys.argv[1]))
    except ValueError as error:
        print(error, file=sys.stderr)
        return 1

    expected_uuids = {
        'cache-write',
        'cache-hit',
        'cache-hit-range-tunnel',
        'ttl-in-cache-write',
        'ttl-in-cache-hit',
        'negative-revalidation-write',
        'negative-revalidation',
        'serve-and-delete-write',
        'serve-and-delete',
        'stale-fallback-write',
        'stale-fallback',
        'failed-cache-write',
        'uncacheable',
    }

    if entries.keys() != expected_uuids:
        print(f'Expected entries for {sorted(expected_uuids)}, got {sorted(entries)}', file=sys.stderr)
        return 1

    write_freshness, write_age, write_result, _ = entries['cache-write']
    if write_freshness != 60 or write_age != -1 or 'MISS' not in write_result:
        print(f'Unexpected cache-write entry: {entries["cache-write"]}', file=sys.stderr)
        return 1

    hit_freshness, hit_age, hit_result, _ = entries['cache-hit']
    if hit_freshness != 60 or hit_age < 7 or 'HIT' not in hit_result or 'MISS' in hit_result:
        print(f'Unexpected cache-hit entry: {entries["cache-hit"]}', file=sys.stderr)
        return 1

    if entries['cache-hit-range-tunnel'][:2] != (-1, -1):
        print(f'Unexpected cache-hit-range-tunnel entry: {entries["cache-hit-range-tunnel"]}', file=sys.stderr)
        return 1

    ttl_write_freshness, _, ttl_write_result, _ = entries['ttl-in-cache-write']
    if ttl_write_freshness != 30 or 'MISS' not in ttl_write_result:
        print(f'Unexpected ttl-in-cache-write entry: {entries["ttl-in-cache-write"]}', file=sys.stderr)
        return 1

    ttl_hit_freshness, ttl_hit_age, ttl_hit_result, _ = entries['ttl-in-cache-hit']
    if ttl_hit_freshness != 30 or ttl_hit_age < 0 or 'HIT' not in ttl_hit_result or 'MISS' in ttl_hit_result:
        print(f'Unexpected ttl-in-cache-hit entry: {entries["ttl-in-cache-hit"]}', file=sys.stderr)
        return 1

    negative_write_freshness, negative_write_age, negative_write_result, _ = entries['negative-revalidation-write']
    if negative_write_freshness != 1 or negative_write_age != -1 or 'MISS' not in negative_write_result:
        print(f'Unexpected negative-revalidation-write entry: {entries["negative-revalidation-write"]}', file=sys.stderr)
        return 1

    negative_freshness, negative_age, negative_result, _ = entries['negative-revalidation']
    if negative_freshness != 1 or negative_age < 1 or 'REFRESH_FAIL_HIT' not in negative_result:
        print(f'Unexpected negative-revalidation entry: {entries["negative-revalidation"]}', file=sys.stderr)
        return 1

    serve_delete_write_freshness, serve_delete_write_age, serve_delete_write_result, _ = entries['serve-and-delete-write']
    if serve_delete_write_freshness != 1 or serve_delete_write_age != -1 or 'MISS' not in serve_delete_write_result:
        print(f'Unexpected serve-and-delete-write entry: {entries["serve-and-delete-write"]}', file=sys.stderr)
        return 1

    serve_delete_freshness, serve_delete_age, _, _ = entries['serve-and-delete']
    if serve_delete_freshness != 1 or serve_delete_age < 1:
        print(f'Unexpected serve-and-delete entry: {entries["serve-and-delete"]}', file=sys.stderr)
        return 1

    stale_write_freshness, stale_write_age, stale_write_result, _ = entries['stale-fallback-write']
    if stale_write_freshness != 1 or stale_write_age != -1 or 'MISS' not in stale_write_result:
        print(f'Unexpected stale-fallback-write entry: {entries["stale-fallback-write"]}', file=sys.stderr)
        return 1

    # The object arrived with Age: 7 and the stale client waits 3s before requesting it again. Timing the object by the failed
    # connection attempt instead of its own stored times would drop that residence time and log only about 7.
    stale_freshness, stale_age, stale_result, _ = entries['stale-fallback']
    if stale_freshness != 1 or stale_age < 10 or 'HIT' not in stale_result:
        print(f'Unexpected stale-fallback entry: {entries["stale-fallback"]}', file=sys.stderr)
        return 1

    if entries['failed-cache-write'][:2] != (-1, -1) or entries['failed-cache-write'][3] != 'ERR':
        print(f'Unexpected failed-cache-write entry: {entries["failed-cache-write"]}', file=sys.stderr)
        return 1

    if entries['uncacheable'][:2] != (-1, -1):
        print(f'Unexpected uncacheable entry: {entries["uncacheable"]}', file=sys.stderr)
        return 1

    return 0


if __name__ == '__main__':
    sys.exit(main())
