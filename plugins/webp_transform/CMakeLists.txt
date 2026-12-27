#######################
#
#  Licensed to the Apache Software Foundation (ASF) under one or more contributor license
#  agreements.  See the NOTICE file distributed with this work for additional information regarding
#  copyright ownership.  The ASF licenses this file to you under the Apache License, Version 2.0
#  (the "License"); you may not use this file except in compliance with the License.  You may obtain
#  a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
#  Unless required by applicable law or agreed to in writing, software distributed under the License
#  is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
#  or implied. See the License for the specific language governing permissions and limitations under
#  the License.
#
#######################

include(CheckCXXSourceCompiles)
include(CMakePushCheckState)

add_atsplugin(webp_transform ImageTransform.cc imagemagick_policy.cc)
if(NOT TARGET ImageMagick::MagickCore)
  find_package(ImageMagick COMPONENTS MagickCore REQUIRED)
endif()
include(magick_target)
target_link_libraries(webp_transform PRIVATE ImageMagick::Magick++ ImageMagick::MagickCore tscppapi)

cmake_push_check_state(RESET)
set(CMAKE_REQUIRED_LIBRARIES ImageMagick::Magick++ ImageMagick::MagickCore)
set(CMAKE_CXX_STANDARD 20)
check_cxx_source_compiles(
  "
  #include <Magick++.h>
  #if defined(MagickLibVersion) && MagickLibVersion >= 0x700
  #include <MagickCore/MagickCore.h>
  #else
  #include <magick/MagickCore.h>
  #endif
  int main() {
    (void)MagickCore::SetMagickSecurityPolicy(nullptr, nullptr);
    return 0;
  }
  "
  HAVE_IMAGEMAGICK_SECURITY_POLICY
)
if(NOT HAVE_IMAGEMAGICK_SECURITY_POLICY)
  message(
    FATAL_ERROR
      "webp_transform requires ImageMagick with SetMagickSecurityPolicy() (IM6 >= 6.9.10 or IM7 >= 7.0.10)"
  )
endif()

check_cxx_source_compiles(
  "
  #include <Magick++.h>
  #if defined(MagickLibVersion) && MagickLibVersion >= 0x700
  #include <MagickCore/MagickCore.h>
  #else
  #include <magick/MagickCore.h>
  #endif
  int main() {
    MagickCore::PolicyDomain d = MagickCore::ModulePolicyDomain;
    (void)d;
    return 0;
  }
  "
  HAVE_IMAGEMAGICK_MODULE_POLICY_DOMAIN
)
cmake_pop_check_state()

if(HAVE_IMAGEMAGICK_MODULE_POLICY_DOMAIN)
  target_compile_definitions(webp_transform PRIVATE ATS_WEBP_HAVE_MODULE_POLICY_DOMAIN=1)
else()
  target_compile_definitions(webp_transform PRIVATE ATS_WEBP_HAVE_MODULE_POLICY_DOMAIN=0)
endif()

if(BUILD_TESTING)
  add_subdirectory(unit_tests)
endif()

# There is a periodic issue with asan errors and imagemagick so disable this test for asan builds to reduce noise
if(NOT ENABLE_ASAN)
  verify_global_plugin(webp_transform ${CMAKE_CURRENT_SOURCE_DIR}/image_magic_dlopen_leak_suppression.txt)
endif()
