/** @file

  An in-process TLS server for unit tests of origin certificate verification.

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

#include <tscore/ink_memory.h>

#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

extern "C" {
#include <netinet/in.h>
#include <sys/socket.h>
}

#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

namespace inknet_test
{
using X509Ptr   = std::unique_ptr<X509, decltype(&X509_free)>;
using PKEYPtr   = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using SSLCtxPtr = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;

// The server bounds each of its waits, so that its thread exits and the test can join it even if the client never
// connects or never closes the connection.
inline constexpr auto server_wait_timeout = std::chrono::seconds{10};

// A TLS server on 127.0.0.1 that accepts one connection and completes the handshake if the client allows it. Its
// certificate is self-signed and has common name cn and, unless ip_san_octets is empty, a single iPAddress
// subjectAltName holding ip_san_octets.
class TLSTestServer
{
public:
  TLSTestServer(char const *cn, std::string_view ip_san_octets);
  ~TLSTestServer();

  sockaddr const *get_addr() const;

  // Writes the server's certificate as PEM to a file the server removes when it is destroyed, and returns the file's
  // absolute path. A client that trusts this file accepts the server's signature.
  char const *create_cert_file();

  // Waits for the server to finish, then reports whether it took a client connection and began a TLS handshake on it,
  // so that a failed connect is the client's rejection rather than a server that never served.
  bool wait_for_handshake_attempt();

private:
  void listen_on_loopback();
  void serve_one();
  void wait_for_exit();

  PKEYPtr       _key{nullptr, EVP_PKEY_free};
  X509Ptr       _cert{nullptr, X509_free};
  SSLCtxPtr     _ctx{nullptr, SSL_CTX_free};
  ats_scoped_fd _listen_fd;
  sockaddr_in   _addr{};
  bool          _accepted{false};
  std::thread   _thread;
  std::string   _cert_file;
};
} // namespace inknet_test
