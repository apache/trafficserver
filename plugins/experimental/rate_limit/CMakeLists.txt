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

project(rate_limit)

add_atsplugin(
  rate_limit
  limiter.cc
  ip_reputation.cc
  rate_limit.cc
  sni_limiter.cc
  sni_selector.cc
  txn_limiter.cc
  utilities.cc
  lists.cc
)

target_link_libraries(rate_limit PRIVATE libswoc::libswoc yaml-cpp::yaml-cpp OpenSSL::SSL)
verify_global_plugin(rate_limit)
verify_remap_plugin(rate_limit)

if(BUILD_TESTING)
  add_executable(test_rate_limit unit_tests/test_limiter.cc limiter.cc)
  target_include_directories(test_rate_limit PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  target_link_libraries(test_rate_limit PRIVATE Catch2::Catch2WithMain ts::tsutil libswoc::libswoc yaml-cpp::yaml-cpp)
  add_catch2_test(NAME test_rate_limit COMMAND test_rate_limit)
endif()
