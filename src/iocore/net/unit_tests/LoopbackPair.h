/** @file

  Loopback TCP pair for the Linux socket tests

  @section license License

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

#pragma once

#if defined(__linux__)

#include <catch2/catch_test_macros.hpp>

// TCP_NODELAY via ink_platform.h, whose <linux/tcp.h> clashes with <netinet/tcp.h>.
#include "tscore/ink_platform.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

// A loopback TCP listener and a connected, accepted no-delay client, as ATS sockets are.
struct LoopbackPair {
  int         listener = -1;
  int         client   = -1;
  int         server   = -1;
  sockaddr_in addr{};

  LoopbackPair()
  {
    try {
      setup();
    } catch (...) {
      close_all();
      throw;
    }
  }

  ~LoopbackPair() { close_all(); }

  LoopbackPair(const LoopbackPair &)            = delete;
  LoopbackPair &operator=(const LoopbackPair &) = delete;

private:
  void
  setup()
  {
    listener             = socket(AF_INET, SOCK_STREAM, 0);
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len        = sizeof(addr);
    REQUIRE(listener >= 0);
    REQUIRE(bind(listener, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
    REQUIRE(listen(listener, 1) == 0);
    REQUIRE(getsockname(listener, reinterpret_cast<sockaddr *>(&addr), &len) == 0);
    client  = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    REQUIRE(client >= 0);
    REQUIRE(setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) == 0);
    REQUIRE(connect(client, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
    server = accept(listener, nullptr, nullptr);
    REQUIRE(server >= 0);
  }

  void
  close_all()
  {
    for (int *fd : {&client, &server, &listener}) {
      if (*fd >= 0) {
        close(*fd);
        *fd = -1;
      }
    }
  }
};

#endif
