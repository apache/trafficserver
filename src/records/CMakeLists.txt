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

add_library(
  records
  STATIC
    P_RecCore.cc
    RecConfigParse.cc
    RecCore.cc
    RecDebug.cc
    RecFile.cc
    RecHttp.cc
    RecMessage.cc
    RecMutex.cc
    RecUtils.cc
    RecYAMLDecoder.cc
    RecordsConfig.cc
    RecordsConfigUtils.cc
    RecRawStats.cc
    LegacyConfigFiles.cc
    # Reload infrastructure
    ${CMAKE_SOURCE_DIR}/src/mgmt/config/ReloadCoordinator.cc
    ${CMAKE_SOURCE_DIR}/src/mgmt/config/ConfigReloadTrace.cc
    ${CMAKE_SOURCE_DIR}/src/mgmt/config/ConfigContext.cc
)
add_library(ts::records ALIAS records)

target_link_libraries(records PUBLIC ts::tscore yaml-cpp::yaml-cpp ts::inkevent PRIVATE ts::tsutil)

if(BUILD_TESTING)
  add_executable(
    test_records
    unit_tests/unit_test_main.cc
    unit_tests/test_RecHttp.cc
    unit_tests/test_RecUtils.cc
    unit_tests/test_RecRegister.cc
    unit_tests/test_ConfigReloadTask.cc
    unit_tests/test_ConfigRegistry.cc
    unit_tests/test_ReloadDirectives.cc
    unit_tests/test_RecDumpRecords.cc
    unit_tests/test_RecHiddenMetricLookup.cc
    unit_tests/test_RecFile.cc
    unit_tests/test_RecLookupMatchingRecords.cc
    unit_tests/test_RecMessage.cc
  )
  target_link_libraries(test_records PRIVATE records configmanager inkevent Catch2::Catch2 ts::tscore libswoc::libswoc)
  add_catch2_test(NAME test_records COMMAND test_records)

  add_executable(test_ConfigReloadProgress unit_tests/test_ConfigReloadProgress.cc)
  target_include_directories(test_ConfigReloadProgress PRIVATE ${CMAKE_SOURCE_DIR}/src/iocore/eventsystem/unit_tests)
  target_link_libraries(
    test_ConfigReloadProgress PRIVATE records configmanager inkevent Catch2::Catch2WithMain ts::tscore
  )
  add_catch2_test(NAME test_ConfigReloadProgress COMMAND test_ConfigReloadProgress)
endif()

clang_tidy_check(records)
