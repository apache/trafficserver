'''Measure and verify how ATS groups a trickled body into flushes.'''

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

import argparse
import logging
import statistics
import time
from typing import List, Optional

from h2.events import DataReceived, Event, RequestReceived, ResponseReceived, SettingsAcknowledged, StreamEnded

# The time between the single byte DATA frames that the client and the origin send.
TRICKLE_DELAY_SECONDS = 0.003


class FlushRecorder:
    """Record the reads that deliver DATA before the end of the stream.

    ATS writes each flush as its own TLS record and a read returns at most one
    record. So a receiver that is slow to run still sees every flush as a
    separate read, and the number of reads does not depend on how promptly it
    is scheduled.
    """

    def __init__(self) -> None:
        self._last_ns: Optional[int] = None
        self._delays_ms: List[float] = []
        self._sizes: List[int] = []

    def record(self, read_size: int, events: List[Event]) -> None:
        """Account for a single socket read.

        The read with the headers starts the clock. Some reads are not counted
        because ATS flushes them whatever the thresholds are: those which end
        the stream and those which acknowledge our SETTINGS.

        :param read_size: The number of framed bytes read from the socket.
        :param events: The HTTP/2 events which the read generated.
        """
        now = time.perf_counter_ns()
        if any(isinstance(event, (RequestReceived, ResponseReceived)) for event in events):
            self._last_ns = now
            return
        if self._last_ns is None or not any(isinstance(event, DataReceived) for event in events):
            return
        if not any(isinstance(event, (SettingsAcknowledged, StreamEnded)) for event in events):
            self._delays_ms.append((now - self._last_ns) / 1_000_000)
            self._sizes.append(read_size)
            logging.debug(f'Flush of {read_size} bytes after {self._delays_ms[-1]} ms')
        self._last_ns = now

    def verify(self, trigger: str, threshold: int) -> bool:
        """Verify that the flushes were caused by the configured threshold.

        :param trigger: The threshold under test, either "time" or "size".
        :param threshold: The threshold in milliseconds or in bytes, respectively.
        :return: Whether the flushes match the threshold.
        """
        count = len(self._sizes)
        if count < 2:
            logging.error(f'Expected DATA to be flushed repeatedly before the end of the stream, but saw {count} flushes')
            return False

        if trigger == 'time':
            # Load can only delay a flush, so the lower bound is the strict one.
            average = statistics.mean(self._delays_ms)
            passed = 0.8 * threshold <= average <= 2 * threshold
        else:
            average = statistics.mean(self._sizes)
            passed = average >= 0.8 * threshold
        unit = 'ms' if trigger == 'time' else 'bytes'
        logging.log(
            logging.INFO if passed else logging.ERROR,
            f'Average over {count} flushes: {average:.1f} {unit}, {"as" if passed else "not as"} expected '
            f'for a {trigger} threshold of {threshold} {unit}',
        )
        return passed


def add_threshold_arguments(parser: argparse.ArgumentParser) -> None:
    """Add the arguments which describe the expected flushes.

    :param parser: The parser to add the arguments to.
    """
    parser.add_argument('trigger', choices=('time', 'size'), help='The threshold that is expected to cause the flushes.')
    parser.add_argument('threshold', type=int, help='The value of that threshold, in milliseconds or bytes.')
