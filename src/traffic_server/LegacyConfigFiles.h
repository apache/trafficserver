/** @file
 *
 *  Startup check for configuration files that ATS 11 no longer reads.
 *
 *
 *  @par License
 *
 *  Licensed to the Apache Software Foundation (ASF) under one
 *  or more contributor license agreements.  See the NOTICE file
 *  distributed with this work for additional information
 *  regarding copyright ownership.  The ASF licenses this file
 *  to you under the Apache License, Version 2.0 (the
 *  "License"); you may not use this file except in compliance
 *  with the License.  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 */

#pragma once

/**
 * Refuse to start if a configuration file in a format ATS no longer reads is present.
 *
 * An upgrade installs the stock YAML file next to an operator's old file, so without
 * this check a box that skipped conversion would run on defaults, for example with no
 * TLS certificates or a 256M cache. Each legacy file found is logged with the
 * traffic_ctl command that converts it, then traffic_server stops with an Emergency.
 *
 * Call after records are loaded so the configuration directory and filename records
 * are known.
 */
void check_legacy_config_files();
