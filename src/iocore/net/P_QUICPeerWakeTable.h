/** @file

  Which connections of an OpenSSL QUIC listener to wake for the datagrams it took in.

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

#include "tscore/ink_inet.h"

#include <cstddef>
#include <unordered_map>
#include <vector>

/** Maps the peer address of each connection of one listener to the connection, and remembers the peers that datagrams
 * came from since the listener last woke connections, so that the listener wakes only the connections that have
 * something to read. The connections are opaque to it. All calls come from the listener's thread.
 */
class QUICPeerWakeTable
{
public:
  /// A connection, as the table sees it.
  using Member = void *;

  QUICPeerWakeTable();

  /// Adds @a member, whose datagrams come from @a peer. Several members can share a peer.
  void add(IpEndpoint const &peer, Member member);
  /// Removes @a member, which must not be woken after this.
  void remove(Member member);
  /** Remembers that a datagram came from @a peer. It is called while OpenSSL reads, and allocates only when more peers
   * came between two wakes than ever before.
   */
  void record(IpEndpoint const &peer);
  /// Puts in @a woken each member whose peer was recorded since the last call, once, and forgets the recorded peers.
  void take_woken(std::vector<Member> &woken);

private:
  /// Hashes the family, the port and the address, all of which tell connections apart.
  struct PeerHash {
    size_t operator()(IpEndpoint const &peer) const;
  };
  struct PeerEqual {
    bool
    operator()(IpEndpoint const &lhs, IpEndpoint const &rhs) const
    {
      return ats_ip_addr_port_eq(&lhs.sa, &rhs.sa);
    }
  };

  std::unordered_multimap<IpEndpoint, Member, PeerHash, PeerEqual> _members_by_peer;
  /// The peer each member was added with, which is what removes it.
  std::unordered_map<Member, IpEndpoint> _peer_of_member;

  /// The peers recorded since the last wake; its storage is kept between wakes.
  std::vector<IpEndpoint> _recorded;
};
