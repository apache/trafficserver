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

#include "P_QUICPeerWakeTable.h"

#include <algorithm>
#include <cstdint>

QUICPeerWakeTable::QUICPeerWakeTable()
{
  // As many datagrams as OpenSSL asks for in one read, which is about what one listener service takes in.
  this->_recorded.reserve(32);
}

size_t
QUICPeerWakeTable::PeerHash::operator()(IpEndpoint const &peer) const
{
  // FNV-1a over the family, the port and the address bytes.
  uint64_t hash = 14695981039346656037ULL;
  auto     mix  = [&hash](void const *data, size_t len) {
    for (auto const *p = static_cast<unsigned char const *>(data); len > 0; ++p, --len) {
      hash = (hash ^ *p) * 1099511628211ULL;
    }
  };

  sa_family_t const family = peer.sa.sa_family;
  mix(&family, sizeof(family));
  mix(&ats_ip_port_cast(&peer.sa), sizeof(in_port_t));
  if (family == AF_INET) {
    mix(&peer.sin.sin_addr, sizeof(peer.sin.sin_addr));
  } else if (family == AF_INET6) {
    mix(&peer.sin6.sin6_addr, sizeof(peer.sin6.sin6_addr));
  }
  return static_cast<size_t>(hash);
}

void
QUICPeerWakeTable::add(IpEndpoint const &peer, Member member)
{
  if (this->_peer_of_member.emplace(member, peer).second) {
    this->_members_by_peer.emplace(peer, member);
  }
}

void
QUICPeerWakeTable::remove(Member member)
{
  auto const found = this->_peer_of_member.find(member);
  if (found == this->_peer_of_member.end()) {
    return;
  }

  auto [first, last] = this->_members_by_peer.equal_range(found->second);
  for (auto it = first; it != last; ++it) {
    if (it->second == member) {
      this->_members_by_peer.erase(it);
      break;
    }
  }
  this->_peer_of_member.erase(found);
}

void
QUICPeerWakeTable::record(IpEndpoint const &peer)
{
  // Datagrams of one connection tend to arrive together, so the last peer is checked to keep them in one entry.
  if (!this->_recorded.empty() && PeerEqual{}(this->_recorded.back(), peer)) {
    return;
  }
  this->_recorded.push_back(peer);
}

void
QUICPeerWakeTable::take_woken(std::vector<Member> &woken)
{
  woken.clear();
  for (IpEndpoint const &peer : this->_recorded) {
    auto [first, last] = this->_members_by_peer.equal_range(peer);
    for (auto it = first; it != last; ++it) {
      woken.push_back(it->second);
    }
  }
  // A peer can be recorded more than once when other peers' datagrams came in between.
  std::sort(woken.begin(), woken.end());
  woken.erase(std::unique(woken.begin(), woken.end()), woken.end());

  this->_recorded.clear();
}
