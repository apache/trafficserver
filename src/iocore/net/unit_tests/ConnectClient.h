/** @file

  A TLS client for unit tests of origin certificate verification, which
  connects through sslNetProcessor.connect_re().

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

#include "iocore/net/NetVCOptions.h"

extern "C" {
#include <sys/socket.h>
}

#include <chrono>
#include <functional>
#include <iosfwd>

class NetVConnection;

namespace inknet_test
{
// An active rather than an inactivity timeout, because the handshake replaces the connection's inactivity timeout
// with the configured handshake timeout.
inline constexpr auto handshake_active_timeout = std::chrono::seconds{5};

// Bounds the whole attempt on the client's event thread, including a connect that never answers. When it expires the
// client cancels the connect or closes the connection there.
inline constexpr auto connect_deadline = std::chrono::seconds{10};
static_assert(handshake_active_timeout < connect_deadline);

// The test stops waiting for a result only if the client's event thread fails to report within its own deadline.
inline constexpr auto result_wait_timeout = std::chrono::seconds{15};
static_assert(connect_deadline < result_wait_timeout);

enum class ConnectResult { handshake_completed, handshake_failed, timed_out };

std::ostream &operator<<(std::ostream &os, ConnectResult result);

// Connects to destination with sslNetProcessor.connect_re() from an ET_NET thread, under opts, and reports whether the
// TLS handshake completed. Nothing of the attempt is left on the event thread when this returns a result other than
// timed_out. If the handshake completes, on_handshake_complete runs on the event thread while the connection is still
// open.
ConnectResult connect_tls(sockaddr const *destination, NetVCOptions const &opts,
                          std::function<void(NetVConnection &)> on_handshake_complete = {});
} // namespace inknet_test
