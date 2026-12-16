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

include_directories(${CMAKE_SOURCE_DIR}/lib)

add_library(jsonrpc_protocol STATIC jsonrpc/error/RPCError.cc jsonrpc/JsonRPCManager.cc jsonrpc/Context.cc)
add_library(ts::jsonrpc_protocol ALIAS jsonrpc_protocol)

# Some plugins link against ts::jsonrpc_protocol and therefore need it to be compiled as
# position independent.
set_target_properties(jsonrpc_protocol PROPERTIES POSITION_INDEPENDENT_CODE TRUE)

target_link_libraries(jsonrpc_protocol PUBLIC ts::tscore PRIVATE ts::tsutil)

add_library(
  jsonrpc_server STATIC server/RPCServer.cc server/CommBase.cc server/IPCSocketServer.cc config/JsonRPCConfig.cc
)
add_library(ts::jsonrpc_server ALIAS jsonrpc_server)

target_link_libraries(jsonrpc_server PUBLIC ts::jsonrpc_protocol)

add_library(
  rpcpublichandlers
  STATIC
    handlers/cache/Cache.cc
    handlers/common/ErrorUtils.cc
    handlers/common/RecordsUtils.cc
    handlers/config/Configuration.cc
    handlers/hostdb/HostDB.cc
    handlers/records/Records.cc
    handlers/storage/Storage.cc
    handlers/server/Server.cc
    handlers/plugins/Plugins.cc
)
add_library(ts::rpcpublichandlers ALIAS rpcpublichandlers)

target_link_libraries(
  rpcpublichandlers
  PUBLIC ts::overridable_txn_vars ts::tscore
  PRIVATE ts::inkcache ts::proxy ts::tsutil ts::tsapibackend
)

if(BUILD_TESTING)
  file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/tests/var)
  file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/tests/config)
  add_executable(test_jsonrpc jsonrpc/unit_tests/test_basic_protocol.cc jsonrpc/unit_tests/test_response_budget.cc)
  target_link_libraries(test_jsonrpc ts::tsutil Catch2::Catch2WithMain ts::rpcpublichandlers ts::jsonrpc_protocol
                        libswoc::libswoc
  )
  add_catch2_test(NAME test_jsonrpc COMMAND test_jsonrpc)

  add_executable(test_jsonrpcserver server/unit_tests/test_rpcserver.cc
                 ${CMAKE_SOURCE_DIR}/src/shared/rpc/IPCSocketClient.cc
  )
  target_link_libraries(test_jsonrpcserver Catch2::Catch2WithMain ts::jsonrpc_server ts::inkevent libswoc::libswoc
                        configmanager
  )
  add_catch2_test(NAME test_jsonrpcserver COMMAND test_jsonrpcserver)
  # ~ScopedMethodHandler must survive its CHECK throwing under --abort. "fatal error condition" means
  # std::terminate ended the binary; a missing summary means it died without Catch2's signal handler.
  add_test(NAME test_jsonrpcserver.guard_abort COMMAND test_jsonrpcserver "[guard_abort]" --abort)
  set_tests_properties(
    test_jsonrpcserver.guard_abort PROPERTIES ENVIRONMENT RPC_TEST_GUARD_ABORT=1 PASS_REGULAR_EXPRESSION
                                              "handler: guard_abort_handler.*test cases: " FAIL_REGULAR_EXPRESSION
                                              "fatal error condition"
  )

  add_executable(test_record_yaml handlers/common/unit_tests/test_record_yaml.cc)
  target_link_libraries(
    test_record_yaml PRIVATE Catch2::Catch2WithMain ts::rpcpublichandlers ts::tscore yaml-cpp::yaml-cpp
  )
  add_catch2_test(NAME test_record_yaml COMMAND test_record_yaml)
endif()

clang_tidy_check(jsonrpc_protocol)
