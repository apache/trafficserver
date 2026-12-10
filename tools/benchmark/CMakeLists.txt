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

add_executable(benchmark_EventSystem benchmark_EventSystem.cc)
target_link_libraries(benchmark_EventSystem PRIVATE Catch2::Catch2 ts::inkevent libswoc::libswoc)
if(TS_USE_HWLOC)
  target_link_libraries(benchmark_EventSystem PRIVATE hwloc::hwloc)
endif()

add_executable(benchmark_FreeList benchmark_FreeList.cc)
target_link_libraries(benchmark_FreeList PRIVATE Catch2::Catch2 ts::tscore libswoc::libswoc)
if(TS_USE_HWLOC)
  target_link_libraries(benchmark_FreeList PRIVATE hwloc::hwloc)
endif()

add_executable(benchmark_ProxyAllocator benchmark_ProxyAllocator.cc)
target_link_libraries(benchmark_ProxyAllocator PRIVATE Catch2::Catch2WithMain ts::tscore ts::inkevent libswoc::libswoc)

add_executable(benchmark_SharedMutex benchmark_SharedMutex.cc)
target_link_libraries(benchmark_SharedMutex PRIVATE Catch2::Catch2 ts::tscore libswoc::libswoc)

add_executable(benchmark_Metrics benchmark_Metrics.cc)
target_link_libraries(benchmark_Metrics PRIVATE Catch2::Catch2 ts::tsutil libswoc::libswoc)

add_executable(benchmark_Digest benchmark_Digest.cc)
target_link_libraries(benchmark_Digest PRIVATE Catch2::Catch2WithMain ts::tscore ts::tsutil OpenSSL::Crypto)

add_executable(benchmark_Random benchmark_Random.cc)
target_link_libraries(benchmark_Random PRIVATE Catch2::Catch2WithMain ts::tscore)

add_executable(benchmark_HostDB benchmark_HostDB.cc)
target_link_libraries(
  benchmark_HostDB
  PRIVATE
    ts::tscore
    ts::tsutil
    ts::inkevent
    ts::http
    ts::http_remap
    ts::inkcache
    ts::inkhostdb
)

add_executable(benchmark_HuffmanDecode benchmark_HuffmanDecode.cc)
target_link_libraries(benchmark_HuffmanDecode PRIVATE Catch2::Catch2WithMain lshpack)
target_include_directories(benchmark_HuffmanDecode PRIVATE ${CMAKE_SOURCE_DIR}/lib)

add_executable(benchmark_ascii_tolower benchmark_ascii_tolower.cc)
target_link_libraries(benchmark_ascii_tolower PRIVATE Catch2::Catch2WithMain ts::tscore)

add_executable(benchmark_HdrParse benchmark_HdrParse.cc)
target_link_libraries(
  benchmark_HdrParse PRIVATE Catch2::Catch2 ts::hdrs ts::inkevent libswoc::libswoc lshpack configmanager
)
target_include_directories(benchmark_HdrParse PRIVATE ${CMAKE_SOURCE_DIR}/lib)

# Timing. No allocator interposition is compiled in, so a timed case measures the regex
# path alone; a wrapper call costs about 1.5 ns, which would be a fifth of an operation as
# short as copying a compiled pattern.
add_executable(benchmark_Regex benchmark_Regex.cc)
target_link_libraries(benchmark_Regex PRIVATE Catch2::Catch2WithMain ts::tsutil)

# Allocation counting, from the same source. Nothing here is timed, so the interposer's
# own cost does not matter.
add_executable(benchmark_Regex_alloc benchmark_Regex.cc)
target_link_libraries(benchmark_Regex_alloc PRIVATE Catch2::Catch2WithMain ts::tsutil)
target_compile_definitions(benchmark_Regex_alloc PRIVATE BENCHMARK_REGEX_ALLOC)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # The counters interpose the system allocator, which needs the real symbols from the next
  # object in the search order. RTLD_NEXT is a GNU extension; g++ and clang++ already define
  # _GNU_SOURCE for C++ on Linux, but say so rather than relying on it.
  target_link_libraries(benchmark_Regex_alloc PRIVATE ${CMAKE_DL_LIBS})
  target_compile_definitions(benchmark_Regex_alloc PRIVATE _GNU_SOURCE)
endif()
