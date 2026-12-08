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

# This executable generates the parse rules that are included in ParseRules.cc
# Add custom commands and dependencies to make sure this gets build and run before compiling libtscore
add_executable(CompileParseRules CompileParseRules.cc)

add_custom_command(
  OUTPUT ParseRulesCType ParseRulesCTypeToUpper ParseRulesCTypeToLower
  COMMAND ${CMAKE_COMMAND} -E env ASAN_OPTIONS=detect_leaks=0 $<TARGET_FILE:CompileParseRules>
  COMMENT "Generating compile parse rules"
)

add_custom_target(ParseRules ALL DEPENDS ParseRulesCType ParseRulesCTypeToUpper ParseRulesCTypeToLower)

add_library(
  tscore
  Arena.cc
  ArgParser.cc
  BaseLogFile.cc
  ConsistentHash.cc
  ContFlags.cc
  CryptoHash.cc
  Demangle.cc
  Diags.cc
  Encoding.cc
  EventNotify.cc
  FrequencyCounter.cc
  Hash.cc
  HashFNV.cc
  HostLookup.cc
  InkErrno.cc
  JeMiAllocator.cc
  Layout.cc
  LogMessage.cc
  MMH.cc
  MatcherUtils.cc
  ParseRules.cc
  Regression.cc
  SnowflakeID.cc
  TextBuffer.cc
  Throttler.cc
  Tokenizer.cc
  Version.cc
  X509HostnameValidator.cc
  hugepages.cc
  ink_args.cc
  ink_assert.cc
  ink_base64.cc
  ink_cap.cc
  ink_defs.cc
  ink_error.cc
  ink_file.cc
  ink_hrtime.cc
  ink_hw.cc
  ink_inet.cc
  ink_memory.cc
  ink_mutex.cc
  ink_queue.cc
  ink_queue_utils.cc
  ink_rand.cc
  ink_res_init.cc
  ink_res_mkquery.cc
  ink_resource.cc
  ink_rwlock.cc
  ink_sock.cc
  ink_sprintf.cc
  ink_stack_trace.cc
  ink_string++.cc
  ink_string.cc
  ink_sys_control.cc
  ink_syslog.cc
  ink_thread.cc
  ink_time.cc
  ink_uuid.cc
  llqueue.cc
  lockfile.cc
  runroot.cc
  signals.cc
)
add_library(ts::tscore ALIAS tscore)

# Some plugins link against ts::tscore and therefore need it to be compiled as
# position independent.
set_target_properties(tscore PROPERTIES POSITION_INDEPENDENT_CODE TRUE)

if(SSLLIB_IS_BORINGSSL OR SSLLIB_IS_AWSLC)
  target_sources(tscore PRIVATE HKDF_boringssl.cc)
elseif(SSLLIB_IS_AT_LEAST_OPENSSL3)
  target_sources(tscore PRIVATE HKDF_openssl3.cc)
else()
  target_sources(tscore PRIVATE HKDF_openssl.cc)
endif()

# Highway runtime-dispatched SIMD kernels (ASCII tolower, base64). Only
# compiled when ENABLE_HIGHWAY_DISPATCH=ON; otherwise ink_ascii_tolower.h and
# ink_base64.cc use their scalar paths. The source dir is added to the include
# path so Highway's foreach_target.h self-include of each *_dispatch.cc
# resolves.
if(TS_HAS_HIGHWAY_DISPATCH)
  target_sources(tscore PRIVATE ink_ascii_tolower_dispatch.cc ink_base64_dispatch.cc)
  target_link_libraries(tscore PRIVATE hwy::hwy)
  target_include_directories(tscore PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
endif()

target_link_libraries(
  tscore PUBLIC OpenSSL::Crypto libswoc::libswoc yaml-cpp::yaml-cpp systemtap::systemtap resolv::resolv ts::tsutil
)

if(TS_USE_POSIX_CAP)
  target_link_libraries(tscore PUBLIC cap::cap)
endif()
if(TS_USE_HWLOC)
  target_link_libraries(tscore PUBLIC hwloc::hwloc)
endif()

if(Backtrace_LIBRARIES)
  target_link_libraries(tscore PRIVATE ${Backtrace_LIBRARIES})
endif()

add_dependencies(tscore ParseRules)
target_include_directories(tscore PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
if((TS_HAS_128BIT_CAS
    AND TS_HAS_128BIT_ATOMIC
    AND (TS_NEEDS_MCX16_FOR_CAS OR TS_NEEDS_MCX16_FOR_128BIT_ATOMIC))
)
  target_compile_options(tscore PUBLIC "-mcx16")
endif()

if(TS_NEEDS_LIBATOMIC_FOR_CAS)
  target_link_libraries(tscore PUBLIC atomic)
endif()

if(TS_HAS_128BIT_CAS_LIBATOMIC AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  target_compile_options(tscore PUBLIC "-Wno-error=atomic-alignment")
endif()

if(BUILD_SHARED_LIBS)
  install(TARGETS tscore LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR} ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
endif()

if(BUILD_TESTING)
  add_executable(
    test_tscore
    unit_tests/test_ArgParser.cc
    unit_tests/test_CryptoHash.cc
    unit_tests/test_Demangle.cc
    unit_tests/test_Diags.cc
    unit_tests/test_Encoding.cc
    unit_tests/test_FrequencyCounter.cc
    unit_tests/test_HashAlgorithms.cc
    unit_tests/test_HKDF.cc
    unit_tests/test_Histogram.cc
    unit_tests/test_History.cc
    unit_tests/test_InkAtomicList.cc
    unit_tests/test_InkFreelist.cc
    unit_tests/test_IntrusivePtr.cc
    unit_tests/test_List.cc
    unit_tests/test_MMH.cc
    unit_tests/test_ParseRules.cc
    unit_tests/test_PendingAction.cc
    unit_tests/test_PluginUserArgs.cc
    unit_tests/test_PriorityQueue.cc
    unit_tests/test_Ptr.cc
    unit_tests/test_Random.cc
    unit_tests/test_SimpleTokenizer.cc
    unit_tests/test_SnowflakeID.cc
    unit_tests/test_Throttler.cc
    unit_tests/test_TimerWheel.cc
    unit_tests/test_Tokenizer.cc
    unit_tests/test_arena.cc
    unit_tests/test_ink_base64.cc
    unit_tests/test_ink_ascii_tolower.cc
    unit_tests/test_ink_file.cc
    unit_tests/test_ink_inet.cc
    unit_tests/test_ink_memory.cc
    unit_tests/test_ink_queue.cc
    unit_tests/test_ink_string.cc
    unit_tests/test_ink_sys_control.cc
    unit_tests/test_layout.cc
    unit_tests/test_scoped_resource.cc
    unit_tests/test_Version.cc
    unit_tests/test_ArgParser_MutexGroup.cc
    unit_tests/test_ArgParser_OptionDependencies.cc
    unit_tests/test_Allocator.cc
    unit_tests/test_X509IpSan.cc
  )
  target_link_libraries(
    test_tscore
    PRIVATE
      libswoc::libswoc
      ts::tscore
      ts::tsutil
      yaml-cpp::yaml-cpp
      resolv::resolv
      OpenSSL::Crypto
      OpenSSL::SSL
      Catch2::Catch2WithMain
      inkevent
  )
  if(TS_USE_HWLOC)
    target_link_libraries(test_tscore PRIVATE hwloc::hwloc)
  endif()

  add_catch2_test(NAME test_tscore COMMAND $<TARGET_FILE:test_tscore>)

  # Separate from test_tscore because it supplies its own main() to set up
  # Diags and OpenSSL and to dump freelist usage after the run.
  add_executable(test_X509HostnameValidator unit_tests/test_X509HostnameValidator.cc)
  target_link_libraries(
    test_X509HostnameValidator PRIVATE ts::tscore ts::tsutil libswoc::libswoc OpenSSL::Crypto OpenSSL::SSL
                                       Catch2::Catch2
  )
  add_catch2_test(NAME test_X509HostnameValidator COMMAND $<TARGET_FILE:test_X509HostnameValidator>)
endif()

clang_tidy_check(tscore)
