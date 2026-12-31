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

#include "imagemagick_policy.h"

#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <sstream>
#include <string_view>

#if defined(__GNUC__)
#pragma GCC diagnostic push
#if !defined(__clang__)
#pragma GCC diagnostic ignored "-Wsuggest-override"
#endif
#pragma GCC diagnostic ignored "-Wtype-limits"
#endif
#include <Magick++.h>
#if defined(MagickLibVersion) && MagickLibVersion >= 0x700
#include <MagickCore/MagickCore.h>
#else
#include <magick/MagickCore.h>
#endif
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#ifndef ATS_WEBP_HAVE_MODULE_POLICY_DOMAIN
#if defined(MagickLibVersion) && MagickLibVersion >= 0x69B
#define ATS_WEBP_HAVE_MODULE_POLICY_DOMAIN 1
#else
#define ATS_WEBP_HAVE_MODULE_POLICY_DOMAIN 0
#endif
#endif

namespace webp_transform
{
namespace
{

  bool
  is_authorized(MagickCore::PolicyDomain domain, MagickCore::PolicyRights rights, const char *pattern)
  {
    return MagickCore::IsRightsAuthorized(domain, rights, pattern) == MagickCore::MagickTrue;
  }

  bool
  is_module_authorized(const char *format)
  {
#if ATS_WEBP_HAVE_MODULE_POLICY_DOMAIN
    // RegisterStaticModule() and OpenModule() check ReadPolicyRights | WritePolicyRights,
    // and IM6/older IsRightsAuthorized() overwrites its result across sequential bit checks.
    return is_authorized(MagickCore::ModulePolicyDomain, MagickCore::ReadPolicyRights, format) &&
           is_authorized(MagickCore::ModulePolicyDomain, MagickCore::WritePolicyRights, format);
#else
    (void)format;
    return true;
#endif
  }

  bool
  is_coder_and_module_authorized(MagickCore::PolicyRights rights, const char *format)
  {
    return is_authorized(MagickCore::CoderPolicyDomain, rights, format) && is_module_authorized(format);
  }

  void
  append_format_policy(std::ostringstream &xml, const char *domain, const char *format, bool allow_read, bool allow_write)
  {
    if (!allow_read && !allow_write) {
      return;
    }
    const char *rights = (allow_read && allow_write) ? "read|write" : (allow_read ? "read" : "write");
    xml << "  <policy domain=\"" << domain << "\" rights=\"" << rights << "\" pattern=\"" << format << "\" />\n";
  }

  bool
  iequals(std::string_view a, std::string_view b)
  {
    if (a.size() != b.size()) {
      return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
      if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
        return false;
      }
    }
    return true;
  }

  std::string_view
  trim_ascii(std::string_view s)
  {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
      s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
      s.remove_suffix(1);
    }
    return s;
  }

  std::string
  take_policy_value(const char *name)
  {
    char *raw = MagickCore::GetPolicyValue(name);
    if (raw == nullptr) {
      return {};
    }
    std::string out(raw);
    MagickCore::DestroyString(raw);
    return out;
  }

  bool
  check_required_rights(const PolicyInstallOptions &opts, const PolicyRightsSnapshot &allowed, std::string &error)
  {
    std::vector<const char *> missing;
    if (opts.convert_to_webp) {
      if (!allowed.jpeg_read) {
        missing.push_back("read JPEG");
      }
      if (!allowed.png_read) {
        missing.push_back("read PNG");
      }
      if (!allowed.webp_write) {
        missing.push_back("write WEBP");
      }
    }
    if (opts.convert_to_jpeg) {
      if (!allowed.webp_read) {
        missing.push_back("read WEBP");
      }
      if (!allowed.jpeg_write) {
        missing.push_back("write JPEG");
      }
    }
    if (missing.empty()) {
      return true;
    }
    std::ostringstream msg;
    msg << "host ImageMagick policy denies required rights: ";
    for (size_t i = 0; i < missing.size(); ++i) {
      if (i > 0) {
        msg << ", ";
      }
      msg << missing[i];
    }
    error = msg.str();
    return false;
  }

} // namespace

std::string
build_security_policy_xml(const PolicyRightsSnapshot &allowed, size_t max_list_length)
{
  std::ostringstream xml;
  xml << "<policymap>\n";
  xml << "  <policy domain=\"coder\" rights=\"none\" pattern=\"*\" />\n";
  append_format_policy(xml, "coder", "JPEG", allowed.jpeg_read, allowed.jpeg_write);
  append_format_policy(xml, "coder", "PNG", allowed.png_read, false);
  append_format_policy(xml, "coder", "WEBP", allowed.webp_read, allowed.webp_write);
#if ATS_WEBP_HAVE_MODULE_POLICY_DOMAIN
  const bool allow_jpeg_module = allowed.jpeg_read || allowed.jpeg_write;
  const bool allow_png_module  = allowed.png_read;
  const bool allow_webp_module = allowed.webp_read || allowed.webp_write;
  // ImageMagick requires read|write on domain="module" to load a module;
  // coder rules above enforce per-direction read/write restrictions.
  xml << "  <policy domain=\"module\" rights=\"none\" pattern=\"*\" />\n";
  append_format_policy(xml, "module", "JPEG", allow_jpeg_module, allow_jpeg_module);
  append_format_policy(xml, "module", "PNG", allow_png_module, allow_png_module);
  append_format_policy(xml, "module", "WEBP", allow_webp_module, allow_webp_module);
#endif
  xml << "  <policy domain=\"delegate\" rights=\"none\" pattern=\"*\" />\n";
  xml << "  <policy domain=\"filter\" rights=\"none\" pattern=\"*\" />\n";
  xml << "  <policy domain=\"path\" rights=\"none\" pattern=\"*\" />\n";
  if (max_list_length > 0) {
    xml << "  <policy domain=\"resource\" name=\"list-length\" value=\"" << max_list_length << "\" />\n";
  }
  xml << "</policymap>\n";
  return xml.str();
}

bool
parse_memory_policy_value(const char *value, size_t &bytes_out)
{
  if (value == nullptr) {
    return false;
  }
  std::string_view sv = trim_ascii(value);
  if (sv.empty() || sv.front() == '-' || sv.front() == '+') {
    return false;
  }
  std::string copy(sv);
  errno     = 0;
  char *end = nullptr;
  auto  num = std::strtoull(copy.c_str(), &end, 10);
  if (errno != 0 || end == copy.c_str()) {
    return false;
  }

  std::string_view   unit = trim_ascii(end);
  unsigned long long mult = 1;
  if (unit.empty() || iequals(unit, "b")) {
    mult = 1;
  } else if (iequals(unit, "k") || iequals(unit, "ki") || iequals(unit, "kib")) {
    mult = 1024ULL;
  } else if (iequals(unit, "kb")) {
    mult = 1000ULL;
  } else if (iequals(unit, "m") || iequals(unit, "mi") || iequals(unit, "mib")) {
    mult = 1024ULL * 1024ULL;
  } else if (iequals(unit, "mb")) {
    mult = 1000ULL * 1000ULL;
  } else if (iequals(unit, "g") || iequals(unit, "gi") || iequals(unit, "gib")) {
    mult = 1024ULL * 1024ULL * 1024ULL;
  } else if (iequals(unit, "gb")) {
    mult = 1000ULL * 1000ULL * 1000ULL;
  } else if (iequals(unit, "t") || iequals(unit, "ti") || iequals(unit, "tib")) {
    mult = 1024ULL * 1024ULL * 1024ULL * 1024ULL;
  } else if (iequals(unit, "tb")) {
    mult = 1000ULL * 1000ULL * 1000ULL * 1000ULL;
  } else {
    return false;
  }

  if (num > std::numeric_limits<size_t>::max() / mult) {
    return false;
  }
  bytes_out = static_cast<size_t>(num) * mult;
  return true;
}

bool
is_dynamic_throttle_enabled(const char *value)
{
  if (value == nullptr) {
    return false;
  }
  std::string_view sv = trim_ascii(value);
  // Match ImageMagick's IsStringTrue() allowlist.
  return iequals(sv, "1") || iequals(sv, "true") || iequals(sv, "yes") || iequals(sv, "on");
}

PolicyRightsSnapshot
query_effective_host_rights()
{
  PolicyRightsSnapshot rights;
  rights.jpeg_read  = is_coder_and_module_authorized(MagickCore::ReadPolicyRights, "JPEG");
  rights.jpeg_write = is_coder_and_module_authorized(MagickCore::WritePolicyRights, "JPEG");
  rights.png_read   = is_coder_and_module_authorized(MagickCore::ReadPolicyRights, "PNG");
  rights.webp_read  = is_coder_and_module_authorized(MagickCore::ReadPolicyRights, "WEBP");
  rights.webp_write = is_coder_and_module_authorized(MagickCore::WritePolicyRights, "WEBP");
  return rights;
}

std::vector<std::string>
collect_host_policy_warnings(const PolicyInstallOptions &opts)
{
  std::vector<std::string> warnings;

  auto check_min = [&](const char *name, MagickCore::ResourceType res, size_t expected) {
    MagickCore::MagickSizeType actual = MagickCore::GetMagickResourceLimit(res);
    if (actual < expected) {
      std::ostringstream msg;
      msg << "host ImageMagick " << name << " limit (" << static_cast<unsigned long long>(actual)
          << ") is lower than plugin target (" << expected << "); conversions may silently pass through";
      warnings.push_back(msg.str());
    }
  };

  check_min("width", MagickCore::WidthResource, opts.max_image_dimension);
  check_min("height", MagickCore::HeightResource, opts.max_image_dimension);
  check_min("area", MagickCore::AreaResource, opts.max_image_area);
  check_min("memory", MagickCore::MemoryResource, opts.max_pixel_cache_bytes);
  check_min("map", MagickCore::MapResource, opts.max_pixel_cache_bytes);
  check_min("list-length", MagickCore::ListLengthResource, opts.max_list_length);

  using MagickCore::MagickSizeType;
  MagickSizeType time_limit = MagickCore::GetMagickResourceLimit(MagickCore::TimeResource);
  if (time_limit < MagickResourceInfinity) {
    std::ostringstream msg;
    msg << "host ImageMagick time limit (" << static_cast<unsigned long long>(time_limit)
        << "s) is set; slow conversions may fail and pass through";
    warnings.push_back(msg.str());
  }

  MagickCore::MagickSizeType throttle = MagickCore::GetMagickResourceLimit(MagickCore::ThrottleResource);
  if (throttle > 0) {
    std::ostringstream msg;
    msg << "host ImageMagick throttle limit (" << static_cast<unsigned long long>(throttle)
        << "ms) is set; image processing may stall event threads";
    warnings.push_back(msg.str());
  }

  std::string dynamic_throttle = take_policy_value("dynamic-throttle");
  if (is_dynamic_throttle_enabled(dynamic_throttle.c_str())) {
    std::ostringstream msg;
    msg << "host ImageMagick dynamic-throttle policy (" << dynamic_throttle
        << ") is enabled; image processing may sleep on event threads";
    warnings.push_back(msg.str());
  }

  std::string max_mem_req = take_policy_value("max-memory-request");
  if (!max_mem_req.empty()) {
    size_t parsed_bytes = 0;
    if (parse_memory_policy_value(max_mem_req.c_str(), parsed_bytes)) {
      if (parsed_bytes < opts.max_pixel_cache_bytes) {
        std::ostringstream msg;
        msg << "host ImageMagick max-memory-request (" << max_mem_req << " = " << parsed_bytes
            << " bytes) is lower than plugin pixel-cache budget (" << opts.max_pixel_cache_bytes
            << " bytes); conversions may silently pass through";
        warnings.push_back(msg.str());
      }
    }
  }

  return warnings;
}

bool
verify_security_policy(const PolicyInstallOptions &opts, const PolicyRightsSnapshot &effective_allowed, std::string &error)
{
  auto check_state = [&](const char *label, MagickCore::PolicyDomain domain, MagickCore::PolicyRights rights, const char *pattern,
                         bool expected_allowed) {
    bool actual = is_authorized(domain, rights, pattern);
    if (actual != expected_allowed) {
      std::ostringstream msg;
      msg << "policy verification failed for " << label << " (" << pattern << "): expected "
          << (expected_allowed ? "allow" : "deny") << ", got " << (actual ? "allow" : "deny");
      error = msg.str();
      return false;
    }
    return true;
  };

  if (!check_required_rights(opts, effective_allowed, error)) {
    return false;
  }

  if (!check_state("coder", MagickCore::CoderPolicyDomain, MagickCore::ReadPolicyRights, "JPEG", effective_allowed.jpeg_read) ||
      !check_state("coder", MagickCore::CoderPolicyDomain, MagickCore::WritePolicyRights, "JPEG", effective_allowed.jpeg_write) ||
      !check_state("coder", MagickCore::CoderPolicyDomain, MagickCore::ReadPolicyRights, "PNG", effective_allowed.png_read) ||
      !check_state("coder", MagickCore::CoderPolicyDomain, MagickCore::WritePolicyRights, "PNG", false) ||
      !check_state("coder", MagickCore::CoderPolicyDomain, MagickCore::ReadPolicyRights, "WEBP", effective_allowed.webp_read) ||
      !check_state("coder", MagickCore::CoderPolicyDomain, MagickCore::WritePolicyRights, "WEBP", effective_allowed.webp_write)) {
    return false;
  }

#if ATS_WEBP_HAVE_MODULE_POLICY_DOMAIN
  const bool allow_jpeg_module = effective_allowed.jpeg_read || effective_allowed.jpeg_write;
  const bool allow_png_module  = effective_allowed.png_read;
  const bool allow_webp_module = effective_allowed.webp_read || effective_allowed.webp_write;
  if (!check_state("module", MagickCore::ModulePolicyDomain, MagickCore::ReadPolicyRights, "JPEG", allow_jpeg_module) ||
      !check_state("module", MagickCore::ModulePolicyDomain, MagickCore::WritePolicyRights, "JPEG", allow_jpeg_module) ||
      !check_state("module", MagickCore::ModulePolicyDomain, MagickCore::ReadPolicyRights, "PNG", allow_png_module) ||
      !check_state("module", MagickCore::ModulePolicyDomain, MagickCore::WritePolicyRights, "PNG", allow_png_module) ||
      !check_state("module", MagickCore::ModulePolicyDomain, MagickCore::ReadPolicyRights, "WEBP", allow_webp_module) ||
      !check_state("module", MagickCore::ModulePolicyDomain, MagickCore::WritePolicyRights, "WEBP", allow_webp_module)) {
    return false;
  }
#endif

  static constexpr const char *DENIED_CODERS[] = {
    "MNG", "JNG", "GIF",  "SVG",   "MSL", "TIFF", "BMP",   "EPHEMERAL", "XC",
    "PS",  "PDF", "HTTP", "HTTPS", "URL", "TEXT", "LABEL", "CAPTION",
  };
  for (const char *coder : DENIED_CODERS) {
    if (!check_state("coder read", MagickCore::CoderPolicyDomain, MagickCore::ReadPolicyRights, coder, false) ||
        !check_state("coder write", MagickCore::CoderPolicyDomain, MagickCore::WritePolicyRights, coder, false)) {
      return false;
    }
  }

#if ATS_WEBP_HAVE_MODULE_POLICY_DOMAIN
  static constexpr const char *DENIED_MODULES[] = {"GIF", "SVG", "TIFF"};
  for (const char *module : DENIED_MODULES) {
    if (!check_state("module read", MagickCore::ModulePolicyDomain, MagickCore::ReadPolicyRights, module, false) ||
        !check_state("module write", MagickCore::ModulePolicyDomain, MagickCore::WritePolicyRights, module, false)) {
      return false;
    }
  }
#endif

  if (!check_state("delegate execute", MagickCore::DelegatePolicyDomain, MagickCore::ExecutePolicyRights, "*", false) ||
      !check_state("delegate read", MagickCore::DelegatePolicyDomain, MagickCore::ReadPolicyRights, "*", false) ||
      !check_state("delegate write", MagickCore::DelegatePolicyDomain, MagickCore::WritePolicyRights, "*", false) ||
      !check_state("filter execute", MagickCore::FilterPolicyDomain, MagickCore::ExecutePolicyRights, "*", false) ||
      !check_state("path read", MagickCore::PathPolicyDomain, MagickCore::ReadPolicyRights, "/etc/passwd", false) ||
      !check_state("path write", MagickCore::PathPolicyDomain, MagickCore::WritePolicyRights, "/etc/passwd", false) ||
      !check_state("path read", MagickCore::PathPolicyDomain, MagickCore::ReadPolicyRights, "*", false)) {
    return false;
  }

  MagickCore::MagickSizeType list_length = MagickCore::GetMagickResourceLimit(MagickCore::ListLengthResource);
  if (list_length > opts.max_list_length) {
    std::ostringstream msg;
    msg << "policy verification failed for list-length: expected <= " << opts.max_list_length << ", got "
        << static_cast<unsigned long long>(list_length);
    error = msg.str();
    return false;
  }

  return true;
}

PolicyInstallResult
install_and_verify_security_policy(const PolicyInstallOptions &opts)
{
  PolicyInstallResult result;

  if (opts.max_list_length == 0) {
    result.error = "max_list_length must be greater than zero";
    return result;
  }

  PolicyRightsSnapshot host_rights = query_effective_host_rights();
  if (!check_required_rights(opts, host_rights, result.error)) {
    return result;
  }

  // Inspect host resource limits before applying plugin limits or policy.
  result.warnings = collect_host_policy_warnings(opts);

  // Never raise an already-stricter host list-length limit.
  MagickCore::MagickSizeType host_list_length = MagickCore::GetMagickResourceLimit(MagickCore::ListLengthResource);
  size_t                     xml_list_length  = (host_list_length > opts.max_list_length) ? opts.max_list_length : 0;
  PolicyInstallOptions       verify_opts      = opts;
  verify_opts.max_list_length =
    (host_list_length < opts.max_list_length) ? static_cast<size_t>(host_list_length) : opts.max_list_length;

  std::string                xml       = build_security_policy_xml(host_rights, xml_list_length);
  MagickCore::ExceptionInfo *exception = MagickCore::AcquireExceptionInfo();
  if (exception == nullptr) {
    result.error = "failed to allocate ImageMagick ExceptionInfo";
    return result;
  }

  MagickCore::MagickBooleanType installed = MagickCore::SetMagickSecurityPolicy(xml.c_str(), exception);
  bool        had_error = (installed != MagickCore::MagickTrue) || (exception->severity >= MagickCore::ErrorException);
  std::string reason    = (exception->reason != nullptr) ? exception->reason : "";
  MagickCore::DestroyExceptionInfo(exception);

  if (had_error) {
    result.error = reason.empty() ? "SetMagickSecurityPolicy() failed (ImageMagick < 6.9.13-0 / < 7.1.1-21 rejects runtime "
                                    "policies when a host policy.xml already defines rules)" :
                                    ("SetMagickSecurityPolicy() failed: " + reason);
    return result;
  }

  if (!verify_security_policy(verify_opts, host_rights, result.error)) {
    return result;
  }

  result.ok = true;
  return result;
}

} // namespace webp_transform
