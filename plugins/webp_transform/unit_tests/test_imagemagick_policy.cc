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

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <string>
#include <vector>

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

#include "imagemagick_policy.h"

namespace
{

void
ensure_magick_initialized()
{
  static bool initialized = false;
  if (!initialized) {
    Magick::InitializeMagick("");
    initialized = true;
  }
}

bool
contains_substring(const std::vector<std::string> &items, const std::string &needle)
{
  for (const std::string &item : items) {
    if (item.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

} // namespace

TEST_CASE("parse_memory_policy_value handles SI, IEC, and invalid inputs", "[policy-unit]")
{
  size_t bytes = 0;
  REQUIRE(webp_transform::parse_memory_policy_value("0", bytes));
  REQUIRE(bytes == 0);
  REQUIRE(webp_transform::parse_memory_policy_value("512", bytes));
  REQUIRE(bytes == 512);
  REQUIRE(webp_transform::parse_memory_policy_value("1KiB", bytes));
  REQUIRE(bytes == 1024);
  REQUIRE(webp_transform::parse_memory_policy_value("2MB", bytes));
  REQUIRE(bytes == 2000000);
  REQUIRE(webp_transform::parse_memory_policy_value("3MiB", bytes));
  REQUIRE(bytes == 3ULL * 1024ULL * 1024ULL);
  REQUIRE(webp_transform::parse_memory_policy_value("1GiB", bytes));
  REQUIRE(bytes == 1024ULL * 1024ULL * 1024ULL);

  REQUIRE_FALSE(webp_transform::parse_memory_policy_value(nullptr, bytes));
  REQUIRE_FALSE(webp_transform::parse_memory_policy_value("", bytes));
  REQUIRE_FALSE(webp_transform::parse_memory_policy_value("-1MiB", bytes));
  REQUIRE_FALSE(webp_transform::parse_memory_policy_value("+1MiB", bytes));
  REQUIRE_FALSE(webp_transform::parse_memory_policy_value("50%", bytes));
  REQUIRE_FALSE(webp_transform::parse_memory_policy_value("bogus", bytes));
  REQUIRE_FALSE(webp_transform::parse_memory_policy_value("99999999999999999999999999", bytes));
  REQUIRE_FALSE(webp_transform::parse_memory_policy_value("1000000000TiB", bytes));
  REQUIRE(webp_transform::parse_memory_policy_value("  4MiB  ", bytes));
  REQUIRE(bytes == 4ULL * 1024ULL * 1024ULL);
}

TEST_CASE("is_dynamic_throttle_enabled distinguishes disabled and enabled values", "[policy-unit]")
{
  REQUIRE_FALSE(webp_transform::is_dynamic_throttle_enabled(nullptr));
  REQUIRE_FALSE(webp_transform::is_dynamic_throttle_enabled(""));
  REQUIRE_FALSE(webp_transform::is_dynamic_throttle_enabled("0"));
  REQUIRE_FALSE(webp_transform::is_dynamic_throttle_enabled("false"));
  REQUIRE_FALSE(webp_transform::is_dynamic_throttle_enabled("NO"));
  REQUIRE_FALSE(webp_transform::is_dynamic_throttle_enabled("off"));

  REQUIRE_FALSE(webp_transform::is_dynamic_throttle_enabled("0ms"));
  REQUIRE_FALSE(webp_transform::is_dynamic_throttle_enabled("0s"));
  REQUIRE_FALSE(webp_transform::is_dynamic_throttle_enabled("0.0"));
  REQUIRE_FALSE(webp_transform::is_dynamic_throttle_enabled("none"));
  REQUIRE_FALSE(webp_transform::is_dynamic_throttle_enabled("disabled"));
  REQUIRE_FALSE(webp_transform::is_dynamic_throttle_enabled("2"));
  REQUIRE_FALSE(webp_transform::is_dynamic_throttle_enabled("5ms"));
  REQUIRE_FALSE(webp_transform::is_dynamic_throttle_enabled("01"));

  REQUIRE(webp_transform::is_dynamic_throttle_enabled("1"));
  REQUIRE(webp_transform::is_dynamic_throttle_enabled("true"));
  REQUIRE(webp_transform::is_dynamic_throttle_enabled("YES"));
  REQUIRE(webp_transform::is_dynamic_throttle_enabled("on"));
}

TEST_CASE("build_security_policy_xml denies by default and omits denied rights", "[policy-unit]")
{
  webp_transform::PolicyRightsSnapshot rights;
  rights.jpeg_read  = true;
  rights.jpeg_write = false;
  rights.png_read   = true;
  rights.webp_read  = false;
  rights.webp_write = true;

  std::string xml = webp_transform::build_security_policy_xml(rights, 2);
  REQUIRE(xml.find("<policy domain=\"coder\" rights=\"none\" pattern=\"*\" />") != std::string::npos);
  REQUIRE(xml.find("<policy domain=\"coder\" rights=\"read\" pattern=\"JPEG\" />") != std::string::npos);
  REQUIRE(xml.find("<policy domain=\"coder\" rights=\"read\" pattern=\"PNG\" />") != std::string::npos);
  REQUIRE(xml.find("<policy domain=\"coder\" rights=\"write\" pattern=\"WEBP\" />") != std::string::npos);
  REQUIRE(xml.find("<policy domain=\"delegate\" rights=\"none\" pattern=\"*\" />") != std::string::npos);
  REQUIRE(xml.find("<policy domain=\"filter\" rights=\"none\" pattern=\"*\" />") != std::string::npos);
  REQUIRE(xml.find("<policy domain=\"path\" rights=\"none\" pattern=\"*\" />") != std::string::npos);
  REQUIRE(xml.find("name=\"list-length\" value=\"2\"") != std::string::npos);
}

TEST_CASE("default policy enforces single-frame conversions and blocks disallowed coders", "[policy-default]")
{
  ensure_magick_initialized();

  // Prepare sample image blobs before restricting xc: coder.
  Magick::Blob jpg_blob;
  Magick::Blob png_blob;
  Magick::Blob webp_blob;
  Magick::Blob anim_webp_blob;
  {
    Magick::Image img(Magick::Geometry(16, 16), Magick::Color("red"));
    img.magick("JPEG");
    img.write(&jpg_blob);
    img.magick("PNG");
    img.write(&png_blob);
    img.magick("WEBP");
    img.write(&webp_blob);

    std::vector<Magick::Image> frames;
    Magick::Image              f1(Magick::Geometry(16, 16), Magick::Color("red"));
    f1.magick("WEBP");
    f1.animationDelay(10);
    Magick::Image f2(Magick::Geometry(16, 16), Magick::Color("blue"));
    f2.magick("WEBP");
    f2.animationDelay(10);
    frames.push_back(f1);
    frames.push_back(f2);
    Magick::writeImages(frames.begin(), frames.end(), &anim_webp_blob);
  }

  // Record baseline exposure before installing the policy.
  bool pre_gif_allowed =
    MagickCore::IsRightsAuthorized(MagickCore::CoderPolicyDomain, MagickCore::ReadPolicyRights, "GIF") == MagickCore::MagickTrue;
  bool pre_svg_allowed =
    MagickCore::IsRightsAuthorized(MagickCore::CoderPolicyDomain, MagickCore::ReadPolicyRights, "SVG") == MagickCore::MagickTrue;
  bool pre_mng_allowed =
    MagickCore::IsRightsAuthorized(MagickCore::CoderPolicyDomain, MagickCore::ReadPolicyRights, "MNG") == MagickCore::MagickTrue;
  bool pre_jng_allowed =
    MagickCore::IsRightsAuthorized(MagickCore::CoderPolicyDomain, MagickCore::ReadPolicyRights, "JNG") == MagickCore::MagickTrue;
  bool pre_path_allowed     = MagickCore::IsRightsAuthorized(MagickCore::PathPolicyDomain, MagickCore::ReadPolicyRights,
                                                             "/etc/passwd") == MagickCore::MagickTrue;
  bool pre_delegate_allowed = MagickCore::IsRightsAuthorized(MagickCore::DelegatePolicyDomain, MagickCore::ExecutePolicyRights,
                                                             "*") == MagickCore::MagickTrue;
  REQUIRE(pre_gif_allowed);
  REQUIRE(pre_svg_allowed);
  REQUIRE(pre_mng_allowed);
  REQUIRE(pre_jng_allowed);
  REQUIRE(pre_path_allowed);
  REQUIRE(pre_delegate_allowed);

  // Confirm animated WebP succeeds before list-length is capped.
  {
    Magick::Image anim_before;
    REQUIRE_NOTHROW(anim_before.read(anim_webp_blob));
  }

  // Create a 32-bit RGBA PNG blob before xc: is denied.
  Magick::Blob rgba_png_blob;
  {
    Magick::Image rgba(Magick::Geometry(16, 16), Magick::Color(0, 0, 0, 32768));
    rgba.alpha(true);
    rgba.depth(8);
    rgba.magick("PNG32");
    rgba.write(&rgba_png_blob);
  }

  webp_transform::PolicyInstallOptions opts;
  webp_transform::PolicyInstallResult  res = webp_transform::install_and_verify_security_policy(opts);
  REQUIRE(res.ok);
  REQUIRE(res.error.empty());

  // Allowed single-frame conversions succeed (including RGBA PNG and lowercase names).
  {
    Magick::Image im;
    im.read(jpg_blob);
    Magick::Blob out;
    im.magick("WEBP");
    im.write(&out);
    REQUIRE(out.length() > 0);
  }
  {
    Magick::Image im;
    im.read(rgba_png_blob);
    Magick::Blob out;
    im.magick("webp");
    im.write(&out);
    REQUIRE(out.length() > 0);
  }
  {
    Magick::Image im;
    im.read(webp_blob);
    Magick::Blob out;
    im.magick("jpeg");
    im.write(&out);
    REQUIRE(out.length() > 0);
  }
  {
    Magick::Image im;
    im.read(png_blob);
    Magick::Blob out;
    im.magick("WEBP");
    im.write(&out);
    REQUIRE(out.length() > 0);
  }
  {
    Magick::Image im;
    im.read(webp_blob);
    Magick::Blob out;
    im.magick("JPEG");
    im.write(&out);
    REQUIRE(out.length() > 0);
  }

  // PNG write must be denied.
  {
    Magick::Image im;
    im.read(png_blob);
    Magick::Blob out;
    im.magick("PNG");
    REQUIRE_THROWS_AS(im.write(&out), Magick::ErrorPolicy);
  }

  // Multi-frame animated WebP must be rejected by list-length.
  {
    Magick::Image im;
    REQUIRE_THROWS_AS(im.read(anim_webp_blob), Magick::Error);
  }

  // Disallowed coders and file paths must fail.
  {
    static constexpr unsigned char gif_bytes[] = "GIF89a\x01\x00\x01\x00\x80\x00\x00\x00\x00\x00\xff\xff\xff"
                                                 "!\xf9\x04\x01\x00\x00\x00\x00,\x00\x00\x00\x00\x01\x00"
                                                 "\x01\x00\x00\x02\x02D\x01\x00;";
    Magick::Blob                   gif_blob(gif_bytes, sizeof(gif_bytes) - 1);
    Magick::Image                  im;
    REQUIRE_THROWS_AS(im.read(gif_blob), Magick::Error);
  }
  {
    Magick::Image im;
    REQUIRE_THROWS_AS(im.read("/etc/passwd"), Magick::Error);
  }
}

TEST_CASE("host denial of required format disables plugin without re-allowing", "[.][host-deny-webp]")
{
  ensure_magick_initialized();
  REQUIRE(MagickCore::IsRightsAuthorized(MagickCore::CoderPolicyDomain, MagickCore::ReadPolicyRights, "WEBP") !=
          MagickCore::MagickTrue);

  webp_transform::PolicyInstallOptions opts;
  webp_transform::PolicyInstallResult  res = webp_transform::install_and_verify_security_policy(opts);
  REQUIRE_FALSE(res.ok);
  REQUIRE(res.error.find("WEBP") != std::string::npos);
  // Host denial must still be in effect.
  REQUIRE(MagickCore::IsRightsAuthorized(MagickCore::CoderPolicyDomain, MagickCore::ReadPolicyRights, "WEBP") !=
          MagickCore::MagickTrue);
}

TEST_CASE("optional host-denied right is never re-allowed when direction is disabled", "[.][host-deny-webp-read]")
{
  ensure_magick_initialized();
  REQUIRE(MagickCore::IsRightsAuthorized(MagickCore::CoderPolicyDomain, MagickCore::ReadPolicyRights, "WEBP") !=
          MagickCore::MagickTrue);

  webp_transform::PolicyInstallOptions opts;
  opts.convert_to_webp = true;
  opts.convert_to_jpeg = false;

  webp_transform::PolicyInstallResult res = webp_transform::install_and_verify_security_policy(opts);
  REQUIRE(res.ok);
  REQUIRE(MagickCore::IsRightsAuthorized(MagickCore::CoderPolicyDomain, MagickCore::ReadPolicyRights, "WEBP") !=
          MagickCore::MagickTrue);
  REQUIRE(MagickCore::IsRightsAuthorized(MagickCore::CoderPolicyDomain, MagickCore::WritePolicyRights, "WEBP") ==
          MagickCore::MagickTrue);
}

TEST_CASE("restrictive host limits emit startup warnings", "[.][host-limits]")
{
  ensure_magick_initialized();

  webp_transform::PolicyInstallOptions opts;
  webp_transform::PolicyInstallResult  res = webp_transform::install_and_verify_security_policy(opts);
  REQUIRE(res.ok);
  REQUIRE(contains_substring(res.warnings, "width"));
  REQUIRE(contains_substring(res.warnings, "height"));
  REQUIRE(contains_substring(res.warnings, "area"));
  REQUIRE(contains_substring(res.warnings, "memory"));
  REQUIRE(contains_substring(res.warnings, "map"));
  REQUIRE(contains_substring(res.warnings, "list-length"));
  REQUIRE(contains_substring(res.warnings, "time"));
  REQUIRE(contains_substring(res.warnings, "throttle"));
  REQUIRE(contains_substring(res.warnings, "dynamic-throttle"));
  REQUIRE(contains_substring(res.warnings, "max-memory-request"));
}

TEST_CASE("host denial of PNG module disables plugin without re-allowing", "[.][host-deny-module-png]")
{
  ensure_magick_initialized();
  REQUIRE(MagickCore::IsRightsAuthorized(MagickCore::ModulePolicyDomain, MagickCore::ReadPolicyRights, "PNG") !=
          MagickCore::MagickTrue);

  webp_transform::PolicyInstallOptions opts;
  webp_transform::PolicyInstallResult  res = webp_transform::install_and_verify_security_policy(opts);
  REQUIRE_FALSE(res.ok);
  REQUIRE(res.error.find("PNG") != std::string::npos);
  REQUIRE(MagickCore::IsRightsAuthorized(MagickCore::ModulePolicyDomain, MagickCore::ReadPolicyRights, "PNG") !=
          MagickCore::MagickTrue);
}

TEST_CASE("host denial of WEBP write disables convert_to_webp without re-allowing", "[.][host-deny-webp-write]")
{
  ensure_magick_initialized();
  REQUIRE(MagickCore::IsRightsAuthorized(MagickCore::CoderPolicyDomain, MagickCore::WritePolicyRights, "WEBP") !=
          MagickCore::MagickTrue);

  webp_transform::PolicyInstallOptions opts;
  opts.convert_to_webp = true;
  opts.convert_to_jpeg = false;

  webp_transform::PolicyInstallResult res = webp_transform::install_and_verify_security_policy(opts);
  REQUIRE_FALSE(res.ok);
  REQUIRE(res.error.find("write WEBP") != std::string::npos);
  REQUIRE(MagickCore::IsRightsAuthorized(MagickCore::CoderPolicyDomain, MagickCore::WritePolicyRights, "WEBP") !=
          MagickCore::MagickTrue);
}
