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

add_executable(test_imagemagick_policy test_imagemagick_policy.cc ${CMAKE_CURRENT_SOURCE_DIR}/../imagemagick_policy.cc)
target_include_directories(test_imagemagick_policy PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_link_libraries(test_imagemagick_policy PRIVATE ImageMagick::Magick++ ImageMagick::MagickCore Catch2::Catch2WithMain)
if(HAVE_IMAGEMAGICK_MODULE_POLICY_DOMAIN)
  target_compile_definitions(test_imagemagick_policy PRIVATE ATS_WEBP_HAVE_MODULE_POLICY_DOMAIN=1)
else()
  target_compile_definitions(test_imagemagick_policy PRIVATE ATS_WEBP_HAVE_MODULE_POLICY_DOMAIN=0)
endif()

add_test(
  NAME test_imagemagick_policy_default
  COMMAND test_imagemagick_policy "[policy-unit],[policy-default]"
)
set_tests_properties(
  test_imagemagick_policy_default
  PROPERTIES ENVIRONMENT "MAGICK_CONFIGURE_PATH=${CMAKE_CURRENT_SOURCE_DIR}/policies/permissive"
)

add_test(
  NAME test_webp_transform_policy_host_denies_webp
  COMMAND test_imagemagick_policy "[host-deny-webp]"
)
set_tests_properties(
  test_webp_transform_policy_host_denies_webp
  PROPERTIES ENVIRONMENT "MAGICK_CONFIGURE_PATH=${CMAKE_CURRENT_SOURCE_DIR}/policies/deny_webp"
)

add_test(
  NAME test_webp_transform_policy_host_limits
  COMMAND test_imagemagick_policy "[host-limits]"
)
set_tests_properties(
  test_webp_transform_policy_host_limits
  PROPERTIES ENVIRONMENT "MAGICK_CONFIGURE_PATH=${CMAKE_CURRENT_SOURCE_DIR}/policies/low_limits"
)

add_test(
  NAME test_webp_transform_policy_host_denies_webp_read_only
  COMMAND test_imagemagick_policy "[host-deny-webp-read]"
)
set_tests_properties(
  test_webp_transform_policy_host_denies_webp_read_only
  PROPERTIES ENVIRONMENT "MAGICK_CONFIGURE_PATH=${CMAKE_CURRENT_SOURCE_DIR}/policies/deny_webp_read"
)

if(HAVE_IMAGEMAGICK_MODULE_POLICY_DOMAIN)
  add_test(
    NAME test_webp_transform_policy_host_denies_module_png
    COMMAND test_imagemagick_policy "[host-deny-module-png]"
  )
  set_tests_properties(
    test_webp_transform_policy_host_denies_module_png
    PROPERTIES ENVIRONMENT "MAGICK_CONFIGURE_PATH=${CMAKE_CURRENT_SOURCE_DIR}/policies/deny_module_png"
  )
endif()

add_test(
  NAME test_webp_transform_policy_host_denies_webp_write
  COMMAND test_imagemagick_policy "[host-deny-webp-write]"
)
set_tests_properties(
  test_webp_transform_policy_host_denies_webp_write
  PROPERTIES ENVIRONMENT "MAGICK_CONFIGURE_PATH=${CMAKE_CURRENT_SOURCE_DIR}/policies/deny_webp_write"
)

add_test(
  NAME test_webp_transform_policy_host_denies_webp_write_jpeg_only
  COMMAND test_imagemagick_policy "[host-deny-webp-write-jpeg-only]"
)
set_tests_properties(
  test_webp_transform_policy_host_denies_webp_write_jpeg_only
  PROPERTIES ENVIRONMENT "MAGICK_CONFIGURE_PATH=${CMAKE_CURRENT_SOURCE_DIR}/policies/deny_webp_write"
)
