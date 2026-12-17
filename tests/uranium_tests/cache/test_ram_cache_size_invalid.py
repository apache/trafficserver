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

from tools.uranium.services import ATSFactory


def test_ram_cache_size_invalid(ats_factory: ATSFactory) -> None:
    """A negative proxy.config.cache.ram_cache.size other than -1 stops startup and names the setting.

    -1 sizes the RAM cache automatically and 0 disables it, so -2 is a typo. It
    must fail on the setting itself, not on the per-volume allocation check it
    used to reach.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    ats = ats_factory.create("ts")
    ats.records.update({"proxy.config.cache.ram_cache.size": -2})
    ats.expect_start_failure(r"proxy\.config\.cache\.ram_cache\.size is -2: use -1 for automatic sizing", (33, 70))
    ats.start()
