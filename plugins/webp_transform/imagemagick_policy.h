/**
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
 */

#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace webp_transform
{

// ImageMagick evaluates list-length such that a value of 1 rejects even
// single-frame conversions in OpenPixelCache, while 2 permits single-frame
// JPEG/PNG/WebP transforms and rejects multi-frame animated WebP inputs.
constexpr size_t REQUIRED_IMAGE_LIST_LENGTH = 2;

struct PolicyRightsSnapshot {
  bool jpeg_read  = false;
  bool jpeg_write = false;
  bool png_read   = false;
  bool webp_read  = false;
  bool webp_write = false;
};

struct PolicyInstallOptions {
  bool   convert_to_webp       = true;
  bool   convert_to_jpeg       = true;
  size_t max_image_dimension   = 16000;
  size_t max_image_area        = 64ULL * 1024 * 1024;
  size_t max_pixel_cache_bytes = 512ULL * 1024 * 1024;
  size_t max_list_length       = REQUIRED_IMAGE_LIST_LENGTH;
};

struct PolicyInstallResult {
  bool                     ok = false;
  std::string              error;
  std::vector<std::string> warnings;
};

// Build the XML policy string denying coders, modules (when supported),
// delegates, filters, and file paths by default and re-allowing only the
// intersection of what the plugin uses and what the host policy already permits.
// If max_list_length is 0, the list-length policy element is omitted so an
// already-stricter host limit is never raised.
std::string build_security_policy_xml(const PolicyRightsSnapshot &allowed, size_t max_list_length);

// Parse a byte-limit string such as "1MiB", "512MB", or "65536".
// Returns false for empty, negative, overflowing, or unrecognized values.
bool parse_memory_policy_value(const char *value, size_t &bytes_out);

// Return true if a dynamic-throttle policy value enables throttling.
bool is_dynamic_throttle_enabled(const char *value);

// Query the current host rights for the coders and modules used by this plugin.
PolicyRightsSnapshot query_effective_host_rights();

// Collect startup warnings for host limits or policy values that can quietly
// turn conversions into pass-throughs or stall event threads.
std::vector<std::string> collect_host_policy_warnings(const PolicyInstallOptions &opts);

// Verify that the installed security policy permits required rights, preserves
// host denials, denies unexpected coders/modules/delegates/filters/paths, and
// enforces the configured list-length limit.
bool verify_security_policy(const PolicyInstallOptions &opts, const PolicyRightsSnapshot &effective_allowed, std::string &error);

// Inspect host policy, install the plugin's restrictive ImageMagick security
// policy without re-allowing host-denied rights, verify the active policy, and
// gather warnings about restrictive host limits. Caller must have already
// initialized ImageMagick.
//
// Note: SetMagickSecurityPolicy() is process-wide and also restricts other
// ImageMagick users in the same process (such as the experimental magick
// plugin).
PolicyInstallResult install_and_verify_security_policy(const PolicyInstallOptions &opts);

} // namespace webp_transform
