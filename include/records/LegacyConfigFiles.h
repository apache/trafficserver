/** @file
 *
 *  Selection between legacy-format configuration files and their YAML replacements.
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

#include <string>
#include <string_view>

/**
 * Check the configuration files that moved to YAML before anything loads them.
 *
 * A legacy-format file is still read when it is the only one present, with a
 * deprecation warning naming the traffic_ctl command that converts it. When both
 * the legacy file and its YAML replacement exist, traffic_server cannot tell which
 * one the operator means, so it stops with an Emergency that names each pair and
 * its convert command.
 *
 * Call after records are loaded so the configuration directory and filename records
 * are known.
 */
void check_legacy_config_files();

/**
 * The configuration file to read for @a replacement.
 *
 * This is the YAML file, or the legacy-format file it replaces when only the legacy
 * file exists or the filename record names a legacy-format file. Loaders call this
 * on every load so a reload sees the same choice that startup checked.
 *
 * @param[in] replacement The YAML file name, for example @c ts::filename::SSL_MULTICERT.
 * @return The absolute path of the file to read. It need not exist.
 */
std::string resolve_legacy_config_path(std::string_view replacement);

/**
 * Why the configuration file for @a replacement cannot be chosen, if it cannot.
 *
 * The choice is ambiguous when a legacy-format file and its YAML replacement both
 * exist. Every legacy file that @a replacement replaces counts, including one, such as
 * volume.config, that is read only alongside another. Startup refuses to run then, but either file can appear afterwards, so a
 * reload calls this to refuse the reload and keep the active configuration rather
 * than switch to whichever file @ref resolve_legacy_config_path names.
 *
 * @param[in] replacement The YAML file name, for example @c ts::filename::SSL_MULTICERT.
 * @return A description of the conflict naming both files and the command that
 *   converts the legacy file, or an empty string when the choice is unambiguous.
 */
std::string legacy_config_conflict(std::string_view replacement);

/**
 * The name, in the configuration directory, of the legacy-format file that
 * @a replacement replaces.
 *
 * Reload tracking watches this file too, so an edit to a legacy file that is read
 * in place of its YAML replacement, or its appearance beside the YAML file, triggers
 * a reload.
 *
 * @param[in] replacement The YAML file name, for example @c ts::filename::SSL_MULTICERT.
 * @return The legacy file name, for example @c ssl_multicert.config.
 */
std::string_view legacy_config_name(std::string_view replacement);
