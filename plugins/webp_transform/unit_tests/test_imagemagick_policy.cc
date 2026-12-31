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

#ifndef ATS_WEBP_HAVE_MODULE_POLICY_DOMAIN
#if defined(MagickLibVersion) && MagickLibVersion >= 0x69B
#define ATS_WEBP_HAVE_MODULE_POLICY_DOMAIN 1
#else
#define ATS_WEBP_HAVE_MODULE_POLICY_DOMAIN 0
#endif
#endif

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

bool
is_webp_blob(const Magick::Blob &blob)
{
  const auto *data = static_cast<const unsigned char *>(blob.data());
  return blob.length() >= 12 && data[0] == 'R' && data[1] == 'I' && data[2] == 'F' && data[3] == 'F' && data[8] == 'W' &&
         data[9] == 'E' && data[10] == 'B' && data[11] == 'P';
}

bool
is_jpeg_blob(const Magick::Blob &blob)
{
  const auto *data = static_cast<const unsigned char *>(blob.data());
  return blob.length() >= 3 && data[0] == 0xff && data[1] == 0xd8 && data[2] == 0xff;
}

void
make_sample_blobs(Magick::Blob &jpg_blob, Magick::Blob &png_blob, Magick::Blob &rgba_png_blob, Magick::Blob &webp_blob,
                  Magick::Blob &anim_webp_blob)
{
  Magick::Image img(Magick::Geometry(16, 16), Magick::Color("red"));
  img.magick("JPEG");
  img.write(&jpg_blob);
  img.magick("PNG");
  img.write(&png_blob);
  img.magick("WEBP");
  img.write(&webp_blob);

  Magick::Image rgba(Magick::Geometry(16, 16), Magick::Color(0, 0, 0, 32768));
#if defined(MagickLibVersion) && MagickLibVersion >= 0x700
  rgba.alpha(true);
#else
  rgba.matte(true);
#endif
  rgba.depth(8);
  rgba.magick("PNG32");
  rgba.write(&rgba_png_blob);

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
#if ATS_WEBP_HAVE_MODULE_POLICY_DOMAIN
  REQUIRE(xml.find("<policy domain=\"module\" rights=\"none\" pattern=\"*\" />") != std::string::npos);
  REQUIRE(xml.find("<policy domain=\"module\" rights=\"read|write\" pattern=\"JPEG\" />") != std::string::npos);
  REQUIRE(xml.find("<policy domain=\"module\" rights=\"read|write\" pattern=\"PNG\" />") != std::string::npos);
  REQUIRE(xml.find("<policy domain=\"module\" rights=\"read|write\" pattern=\"WEBP\" />") != std::string::npos);
#else
  REQUIRE(xml.find("domain=\"module\"") == std::string::npos);
#endif
  REQUIRE(xml.find("<policy domain=\"delegate\" rights=\"none\" pattern=\"*\" />") != std::string::npos);
  REQUIRE(xml.find("<policy domain=\"filter\" rights=\"none\" pattern=\"*\" />") != std::string::npos);
  REQUIRE(xml.find("<policy domain=\"path\" rights=\"none\" pattern=\"*\" />") != std::string::npos);
  REQUIRE(xml.find("name=\"list-length\" value=\"2\"") != std::string::npos);

  std::string xml_no_ll = webp_transform::build_security_policy_xml(rights, 0);
  REQUIRE(xml_no_ll.find("list-length") == std::string::npos);
}

TEST_CASE("default policy enforces single-frame conversions and blocks disallowed coders", "[policy-default]")
{
  ensure_magick_initialized();

  // Prepare sample image blobs before restricting xc: coder.
  Magick::Blob jpg_blob;
  Magick::Blob png_blob;
  Magick::Blob rgba_png_blob;
  Magick::Blob webp_blob;
  Magick::Blob anim_webp_blob;
  make_sample_blobs(jpg_blob, png_blob, rgba_png_blob, webp_blob, anim_webp_blob);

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
    REQUIRE(is_webp_blob(out));
  }
  {
    Magick::Image im;
    im.read(rgba_png_blob);
    Magick::Blob out;
    im.magick("webp");
    im.write(&out);
    REQUIRE(is_webp_blob(out));
  }
  {
    Magick::Image im;
    im.read(webp_blob);
    Magick::Blob out;
    im.magick("jpeg");
    im.write(&out);
    REQUIRE(is_jpeg_blob(out));
  }
  {
    Magick::Image im;
    im.read(png_blob);
    Magick::Blob out;
    im.magick("WEBP");
    im.write(&out);
    REQUIRE(is_webp_blob(out));
  }
  {
    Magick::Image im;
    im.read(webp_blob);
    Magick::Blob out;
    im.magick("JPEG");
    im.write(&out);
    REQUIRE(is_jpeg_blob(out));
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
  Magick::Blob jpg_blob, png_blob, rgba_png_blob, webp_blob, anim_webp_blob;
  make_sample_blobs(jpg_blob, png_blob, rgba_png_blob, webp_blob, anim_webp_blob);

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

  // convert_to_webp conversions succeed while WEBP read remains denied.
  {
    Magick::Image im;
    im.read(jpg_blob);
    Magick::Blob out;
    im.magick("WEBP");
    im.write(&out);
    REQUIRE(is_webp_blob(out));
  }
  {
    Magick::Image im;
    im.read(png_blob);
    Magick::Blob out;
    im.magick("WEBP");
    im.write(&out);
    REQUIRE(is_webp_blob(out));
  }
  {
    Magick::Image im;
    REQUIRE_THROWS_AS(im.read(webp_blob), Magick::ErrorPolicy);
  }
}

TEST_CASE("restrictive host limits emit startup warnings and are never increased", "[.][host-limits]")
{
  ensure_magick_initialized();

  // Capture effective pre-install host limits.
  auto pre_width       = MagickCore::GetMagickResourceLimit(MagickCore::WidthResource);
  auto pre_height      = MagickCore::GetMagickResourceLimit(MagickCore::HeightResource);
  auto pre_area        = MagickCore::GetMagickResourceLimit(MagickCore::AreaResource);
  auto pre_memory      = MagickCore::GetMagickResourceLimit(MagickCore::MemoryResource);
  auto pre_map         = MagickCore::GetMagickResourceLimit(MagickCore::MapResource);
  auto pre_list_length = MagickCore::GetMagickResourceLimit(MagickCore::ListLengthResource);
  auto pre_time        = MagickCore::GetMagickResourceLimit(MagickCore::TimeResource);
  auto pre_throttle    = MagickCore::GetMagickResourceLimit(MagickCore::ThrottleResource);

  REQUIRE(pre_width == 64);
  REQUIRE(pre_height == 64);
  REQUIRE(pre_area == 4096);
  REQUIRE(pre_memory == 1024ULL * 1024ULL);
  REQUIRE(pre_map == 1024ULL * 1024ULL);
  REQUIRE(pre_list_length == 1);
  REQUIRE(pre_time == 10);
  REQUIRE(pre_throttle == 5);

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

  // Exercise the same Magick::ResourceLimits calls TSPluginInit performs.
  Magick::ResourceLimits::width(opts.max_image_dimension);
  Magick::ResourceLimits::height(opts.max_image_dimension);
  Magick::ResourceLimits::area(opts.max_image_area);
  Magick::ResourceLimits::memory(opts.max_pixel_cache_bytes);
  Magick::ResourceLimits::map(opts.max_pixel_cache_bytes);
  Magick::ResourceLimits::disk(0);

  // Post-install effective limits must never exceed pre-install host limits.
  REQUIRE(MagickCore::GetMagickResourceLimit(MagickCore::WidthResource) == pre_width);
  REQUIRE(MagickCore::GetMagickResourceLimit(MagickCore::HeightResource) == pre_height);
  REQUIRE(MagickCore::GetMagickResourceLimit(MagickCore::AreaResource) == pre_area);
  REQUIRE(MagickCore::GetMagickResourceLimit(MagickCore::MemoryResource) == pre_memory);
  REQUIRE(MagickCore::GetMagickResourceLimit(MagickCore::MapResource) == pre_map);
  REQUIRE(MagickCore::GetMagickResourceLimit(MagickCore::ListLengthResource) == pre_list_length);
  REQUIRE(MagickCore::GetMagickResourceLimit(MagickCore::TimeResource) == pre_time);
  REQUIRE(MagickCore::GetMagickResourceLimit(MagickCore::ThrottleResource) == pre_throttle);
  REQUIRE(MagickCore::GetMagickResourceLimit(MagickCore::DiskResource) == 0);

  char *raw_max_mem = MagickCore::GetPolicyValue("max-memory-request");
  REQUIRE(raw_max_mem != nullptr);
  size_t parsed_max_mem = 0;
  REQUIRE(webp_transform::parse_memory_policy_value(raw_max_mem, parsed_max_mem));
  MagickCore::DestroyString(raw_max_mem);
  REQUIRE(parsed_max_mem == 1024ULL * 1024ULL);

  char *raw_dyn = MagickCore::GetPolicyValue("dynamic-throttle");
  REQUIRE(raw_dyn != nullptr);
  REQUIRE(webp_transform::is_dynamic_throttle_enabled(raw_dyn));
  MagickCore::DestroyString(raw_dyn);
}

#if ATS_WEBP_HAVE_MODULE_POLICY_DOMAIN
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
#endif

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

TEST_CASE("convert_to_jpeg succeeds when host denies WEBP write without re-allowing", "[.][host-deny-webp-write-jpeg-only]")
{
  ensure_magick_initialized();
  // Use pre-encoded WebP fixtures because the host policy denies WEBP writes.
  static constexpr unsigned char static_webp_bytes[] = {
    0x52, 0x49, 0x46, 0x46, 0x3c, 0x00, 0x00, 0x00, 0x57, 0x45, 0x42, 0x50, 0x56, 0x50, 0x38, 0x20, 0x30,
    0x00, 0x00, 0x00, 0xd0, 0x01, 0x00, 0x9d, 0x01, 0x2a, 0x01, 0x00, 0x01, 0x00, 0x02, 0x00, 0x34, 0x25,
    0xa0, 0x02, 0x74, 0xba, 0x01, 0xf8, 0x00, 0x03, 0xb0, 0x00, 0xfe, 0xf0, 0xc4, 0x0b, 0xff, 0x20, 0xb9,
    0x61, 0x75, 0xc8, 0xd7, 0xff, 0x20, 0x3f, 0xe4, 0x07, 0xfc, 0x80, 0xff, 0xf8, 0xf2, 0x00, 0x00, 0x00,
  };
  static constexpr unsigned char anim_webp_bytes[] = {
    0x52, 0x49, 0x46, 0x46, 0xc0, 0x00, 0x00, 0x00, 0x57, 0x45, 0x42, 0x50, 0x56, 0x50, 0x38, 0x58, 0x0a, 0x00, 0x00, 0x00,
    0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x41, 0x4e, 0x49, 0x4d, 0x06, 0x00, 0x00, 0x00, 0xff, 0xff,
    0xff, 0xff, 0x00, 0x00, 0x41, 0x4e, 0x4d, 0x46, 0x48, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x64, 0x00, 0x00, 0x02, 0x56, 0x50, 0x38, 0x20, 0x30, 0x00, 0x00, 0x00, 0xd0, 0x01, 0x00, 0x9d,
    0x01, 0x2a, 0x01, 0x00, 0x01, 0x00, 0x02, 0x00, 0x34, 0x25, 0xa0, 0x02, 0x74, 0xba, 0x01, 0xf8, 0x00, 0x03, 0xb0, 0x00,
    0xfe, 0xf0, 0xc4, 0x0b, 0xff, 0x20, 0xb9, 0x61, 0x75, 0xc8, 0xd7, 0xff, 0x20, 0x3f, 0xe4, 0x07, 0xfc, 0x80, 0xff, 0xf8,
    0xf2, 0x00, 0x00, 0x00, 0x41, 0x4e, 0x4d, 0x46, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x64, 0x00, 0x00, 0x00, 0x56, 0x50, 0x38, 0x20, 0x2c, 0x00, 0x00, 0x00, 0x94, 0x01, 0x00, 0x9d,
    0x01, 0x2a, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x34, 0x25, 0xa0, 0x02, 0x74, 0xba, 0x00, 0x03, 0x98, 0x00, 0xfe, 0xf9,
    0x93, 0x6f, 0xff, 0x90, 0x1f, 0xff, 0x90, 0x1f, 0xff, 0x90, 0x1f, 0xff, 0x20, 0x3f, 0xe2, 0x17, 0x7b, 0x20, 0x30, 0x00,
  };
  Magick::Blob webp_blob(static_webp_bytes, sizeof(static_webp_bytes));
  Magick::Blob anim_webp_blob(anim_webp_bytes, sizeof(anim_webp_bytes));
  Magick::Blob jpg_blob;
  {
    Magick::Image img(Magick::Geometry(16, 16), Magick::Color("red"));
    img.magick("JPEG");
    img.write(&jpg_blob);
  }

  REQUIRE(MagickCore::IsRightsAuthorized(MagickCore::CoderPolicyDomain, MagickCore::WritePolicyRights, "WEBP") !=
          MagickCore::MagickTrue);

  webp_transform::PolicyInstallOptions opts;
  opts.convert_to_webp = false;
  opts.convert_to_jpeg = true;

  webp_transform::PolicyInstallResult res = webp_transform::install_and_verify_security_policy(opts);
  REQUIRE(res.ok);
  REQUIRE(MagickCore::IsRightsAuthorized(MagickCore::CoderPolicyDomain, MagickCore::WritePolicyRights, "WEBP") !=
          MagickCore::MagickTrue);
  REQUIRE(MagickCore::IsRightsAuthorized(MagickCore::CoderPolicyDomain, MagickCore::ReadPolicyRights, "WEBP") ==
          MagickCore::MagickTrue);

  // Single-frame WebP -> JPEG succeeds.
  {
    Magick::Image im;
    im.read(webp_blob);
    Magick::Blob out;
    im.magick("JPEG");
    im.write(&out);
    REQUIRE(is_jpeg_blob(out));
  }
  // Animated WebP is still rejected by list-length.
  {
    Magick::Image im;
    REQUIRE_THROWS_AS(im.read(anim_webp_blob), Magick::Error);
  }
  // WEBP write remains denied.
  {
    Magick::Image im;
    im.read(jpg_blob);
    Magick::Blob out;
    im.magick("WEBP");
    REQUIRE_THROWS_AS(im.write(&out), Magick::ErrorPolicy);
  }
}
