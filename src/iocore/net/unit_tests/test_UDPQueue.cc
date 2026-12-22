/** @file

  Unit tests for UDPQueue: what it sends, and that it releases every packet it takes off its queue.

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

#include "../P_UDPNet.h"
#include "../P_UnixUDPConnection.h"
#include "iocore/eventsystem/IOBuffer.h"
#include "tscore/ink_inet.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace
{
// A non-blocking UDP socket bound to an ephemeral port on IPv4 loopback.
struct BoundSocket {
  int        fd = -1;
  IpEndpoint addr;

  BoundSocket()
  {
    fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    REQUIRE(fd >= 0);
    sockaddr_in sin{};
    sin.sin_family      = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(fd, reinterpret_cast<sockaddr *>(&sin), sizeof(sin)) == 0);
    socklen_t len = sizeof(sin);
    REQUIRE(::getsockname(fd, reinterpret_cast<sockaddr *>(&sin), &len) == 0);
    ats_ip_copy(&addr.sa, reinterpret_cast<sockaddr *>(&sin));
    REQUIRE(::fcntl(fd, F_SETFL, O_NONBLOCK) == 0);
  }
};

// A socket the test receives on, closed with it.
struct Receiver : BoundSocket {
  ~Receiver() { ::close(fd); }
};

// A datagram as the receiver got it: its bytes and the port it came from.
struct Datagram {
  std::string bytes;
  in_port_t   from_port;
};

// The datagrams waiting at @a fd, reading until @a expected have arrived or no more arrive for 200 ms.
std::vector<Datagram>
receive(int fd, size_t expected)
{
  std::vector<Datagram> got;
  char                  buf[65536];

  for (;;) {
    sockaddr_in from{};
    socklen_t   from_len = sizeof(from);
    ssize_t     n        = ::recvfrom(fd, buf, sizeof(buf), 0, reinterpret_cast<sockaddr *>(&from), &from_len);
    if (n >= 0) {
      got.push_back({std::string(buf, n), ntohs(from.sin_port)});
      continue;
    }
    REQUIRE((errno == EAGAIN || errno == EWOULDBLOCK));
    // Wait for more, briefly once the expected count is in, so that an unexpected extra datagram still shows.
    pollfd pfd{fd, POLLIN, 0};
    if (::poll(&pfd, 1, got.size() >= expected ? 50 : 200) <= 0) {
      return got;
    }
  }
}

// A UDP connection on its own bound socket. The test holds one reference, so the count shows how many packets still
// hold the connection; the last release closes the socket.
struct TestConnection {
  BoundSocket        socket;
  UnixUDPConnection *conn;

  TestConnection() : conn(new UnixUDPConnection(socket.fd)) { conn->AddRef(); }
  ~TestConnection() { conn->Release(); }
};

// Queues on @a queue a packet from @a from to @a to carrying @a bytes, sent as datagrams of @a segment_size bytes if
// that is not 0, or carrying @a parts in a chain of a block each, to be sent at @a when (0 for now). Like
// UDPConnection::send(), it attaches the packet to the connection; a new packet's send generation already matches the
// connection's. Returns the packet's payload block, which the
// test keeps: once the queue releases the packet, the test holds the block's only reference.
Ptr<IOBufferBlock>
queue_packet(UDPQueue &queue, TestConnection &from, IpEndpoint const &to, std::vector<std::string> const &parts,
             uint16_t segment_size = 0, ink_hrtime when = 0)
{
  Ptr<IOBufferBlock> head;
  IOBufferBlock     *tail = nullptr;

  for (auto const &bytes : parts) {
    Ptr<IOBufferBlock> block = make_ptr(new_IOBufferBlock());
    block->alloc(iobuffer_size_to_index(bytes.size(), BUFFER_SIZE_INDEX_32K));
    memcpy(block->end(), bytes.data(), bytes.size());
    block->fill(bytes.size());
    if (tail == nullptr) {
      head = block;
    } else {
      tail->next = block;
    }
    tail = block.get();
  }

  UDPPacket *p = UDPPacket::new_UDPPacket(&to.sa, when, head, segment_size);

  p->setConnection(from.conn);
  queue.send(p);
  return head;
}

Ptr<IOBufferBlock>
queue_packet(UDPQueue &queue, TestConnection &from, IpEndpoint const &to, std::string const &bytes, uint16_t segment_size = 0,
             ink_hrtime when = 0)
{
  return queue_packet(queue, from, to, std::vector<std::string>{bytes}, segment_size, when);
}

// Whether the queue released the packet whose payload is @a block.
bool
released(Ptr<IOBufferBlock> const &block)
{
  return block->refcount() == 1;
}

// An IPv6 destination, which a send on an IPv4 socket rejects.
IpEndpoint
ipv6_destination()
{
  IpEndpoint addr;

  ats_ip_pton("[::1]:9", &addr.sa);
  return addr;
}

#ifdef SOL_UDP
#define GSO_SETTINGS true, false
#else
#define GSO_SETTINGS false
#endif

} // namespace

TEST_CASE("UDPQueue sends the packets it takes and releases each of them", "[udp]")
{
  bool const     gso = GENERATE(GSO_SETTINGS);
  UDPQueue       queue(gso);
  TestConnection from;
  Receiver       to;

  SECTION("packets of one datagram each")
  {
    auto a = queue_packet(queue, from, to.addr, "first");
    auto b = queue_packet(queue, from, to.addr, "second");
    auto c = queue_packet(queue, from, to.addr, "third");

    queue.service(nullptr);

    auto got = receive(to.fd, 3);
    REQUIRE(got.size() == 3);
    CHECK(got[0].bytes == "first");
    CHECK(got[1].bytes == "second");
    CHECK(got[2].bytes == "third");
    CHECK((released(a) && released(b) && released(c)));
    CHECK(from.conn->GetRefCount() == 1);
  }

  SECTION("a packet cut into datagrams of its segment size")
  {
    auto a = queue_packet(queue, from, to.addr, std::string(100, 'a') + std::string(100, 'b') + std::string(50, 'c'), 100);

    queue.service(nullptr);

    auto got = receive(to.fd, 3);
    REQUIRE(got.size() == 3);
    CHECK(got[0].bytes == std::string(100, 'a'));
    CHECK(got[1].bytes == std::string(100, 'b'));
    CHECK(got[2].bytes == std::string(50, 'c'));
    CHECK(released(a));
    CHECK(from.conn->GetRefCount() == 1);
  }

  SECTION("a packet whose payload spans blocks, and the packet after it")
  {
    auto a = queue_packet(queue, from, to.addr, std::vector<std::string>{"first-", "block-", "chain"});
    auto b = queue_packet(queue, from, to.addr, "next");

    queue.service(nullptr);

    auto got = receive(to.fd, 2);
    REQUIRE(got.size() == 2);
    CHECK(got[0].bytes == "first-block-chain");
    CHECK(got[1].bytes == "next");
    CHECK((released(a) && released(b)));
    CHECK(from.conn->GetRefCount() == 1);
  }

  SECTION("packets queued for later are released unsent if their connection goes away before they are due")
  {
    // Due after the first service, so it is still queued when the connection goes away.
    ink_hrtime const due = ink_get_hrtime() + HRTIME_MSECONDS(60);
    auto             a   = queue_packet(queue, from, to.addr, "later", 0, due);

    queue.service(nullptr);
    REQUIRE(from.conn->GetRefCount() == 2);

    from.conn->destroy();
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    queue.service(nullptr);

    CHECK(receive(to.fd, 0).empty());
    CHECK(released(a));
    CHECK(from.conn->GetRefCount() == 1);
  }

  SECTION("a packet whose destination fails is dropped and the rest are sent")
  {
    auto a = queue_packet(queue, from, to.addr, "before");
    auto b = queue_packet(queue, from, ipv6_destination(), "rejected");
    auto c = queue_packet(queue, from, to.addr, "after");

    queue.service(nullptr);

    auto got = receive(to.fd, 2);
    REQUIRE(got.size() == 2);
    CHECK(got[0].bytes == "before");
    CHECK(got[1].bytes == "after");
    CHECK((released(a) && released(b) && released(c)));
    CHECK(from.conn->GetRefCount() == 1);
  }
}

TEST_CASE("UDPQueue sends each packet on its own connection's socket", "[udp]")
{
  bool const     gso = GENERATE(GSO_SETTINGS);
  UDPQueue       queue(gso);
  TestConnection one;
  TestConnection two;
  Receiver       to;

  auto a = queue_packet(queue, one, to.addr, "one-1");
  auto b = queue_packet(queue, two, to.addr, "two-1");
  auto c = queue_packet(queue, one, to.addr, "one-2");
  auto d = queue_packet(queue, two, to.addr, "two-2");

  queue.service(nullptr);

  auto got = receive(to.fd, 4);
  REQUIRE(got.size() == 4);
  for (auto const &g : got) {
    in_port_t const port =
      g.bytes.rfind("one", 0) == 0 ? ats_ip_port_host_order(&one.socket.addr.sa) : ats_ip_port_host_order(&two.socket.addr.sa);
    CHECK(g.from_port == port);
  }
  CHECK((released(a) && released(b) && released(c) && released(d)));
  CHECK(one.conn->GetRefCount() == 1);
  CHECK(two.conn->GetRefCount() == 1);
}

#ifdef HAVE_SENDMMSG
namespace
{
// A queue whose sendmmsg() calls the test scripts, for results loopback cannot produce on demand. Each script entry is
// the number of the messages offered that go out, or -1 with the errno to report; once the script is used up, every
// message offered goes out. Records how many messages each call offered.
class ScriptedQueue : public UDPQueue
{
public:
  struct Result {
    int sent;
    int err;
  };

  explicit ScriptedQueue(bool gso) : UDPQueue(gso) {}

  std::vector<Result>       script;
  std::vector<unsigned int> offered;

protected:
  int
  send_messages(int /* fd ATS_UNUSED */, struct mmsghdr * /* msgvec ATS_UNUSED */, unsigned int vlen) override
  {
    offered.push_back(vlen);
    if (offered.size() > script.size()) {
      return static_cast<int>(vlen);
    }
    Result const r = script[offered.size() - 1];
    if (r.sent < 0) {
      errno = r.err;
      return -1;
    }
    return std::min(r.sent, static_cast<int>(vlen));
  }
};

int
total(std::vector<unsigned int> const &offered)
{
  int sum = 0;

  for (unsigned int n : offered) {
    sum += static_cast<int>(n);
  }
  return sum;
}
} // namespace

TEST_CASE("UDPQueue after a send that comes up short or fails", "[udp]")
{
  ScriptedQueue  queue(false);
  TestConnection from;
  Receiver       to;

  SECTION("a short send without GSO counts a packet partly sent as sent and goes on from the next")
  {
    auto a = queue_packet(queue, from, to.addr, std::string(200, 'a'), 100);
    auto b = queue_packet(queue, from, to.addr, std::string(300, 'b'), 100);
    auto c = queue_packet(queue, from, to.addr, "c");

    // Two of b's three datagrams do not go out.
    queue.script = {
      {3, 0}
    };
    queue.service(nullptr);

    CHECK(queue.offered == std::vector<unsigned int>{6, 1});
    CHECK((released(a) && released(b) && released(c)));
    CHECK(from.conn->GetRefCount() == 1);
  }

  SECTION("an error for one destination drops that packet and the rest are sent")
  {
    auto a = queue_packet(queue, from, to.addr, "a");
    auto b = queue_packet(queue, from, to.addr, "b");
    auto c = queue_packet(queue, from, to.addr, "c");

    queue.script = {
      {-1, EHOSTUNREACH}
    };
    queue.service(nullptr);

    CHECK(queue.offered == std::vector<unsigned int>{3, 2});
    CHECK((released(a) && released(b) && released(c)));
    CHECK(from.conn->GetRefCount() == 1);
  }

  SECTION("a full socket drops the batch and leaves the packets after it queued until the next service")
  {
    // The errors a socket without room reports: no room in its buffer, and none in the device's queue.
    int const full = GENERATE(EAGAIN, ENOBUFS);
    CAPTURE(full);

    // Six more packets than one batch takes.
    std::vector<Ptr<IOBufferBlock>> blocks;
    for (int i = 0; i < UDPQueue::MAX_MESSAGES_PER_SEND + 6; ++i) {
      blocks.push_back(queue_packet(queue, from, to.addr, "x"));
    }

    queue.script = {
      {-1, full}
    };
    queue.service(nullptr);

    CHECK(queue.offered == std::vector<unsigned int>{UDPQueue::MAX_MESSAGES_PER_SEND});
    CHECK(std::count_if(blocks.begin(), blocks.end(), released) == UDPQueue::MAX_MESSAGES_PER_SEND);
    CHECK(from.conn->GetRefCount() == 1 + 6);

    queue.service(nullptr);

    CHECK(queue.offered == std::vector<unsigned int>{UDPQueue::MAX_MESSAGES_PER_SEND, 6});
    CHECK(std::all_of(blocks.begin(), blocks.end(), released));
    CHECK(from.conn->GetRefCount() == 1);
  }

  SECTION("a full socket drops its own packets and the other socket's packets in the batch still go out")
  {
    TestConnection other;
    auto           a1 = queue_packet(queue, from, to.addr, "a1");
    auto           b1 = queue_packet(queue, other, to.addr, "b1");
    auto           a2 = queue_packet(queue, from, to.addr, "a2");
    auto           b2 = queue_packet(queue, other, to.addr, "b2");

    // A run per socket in queue order: a1, b1, a2, b2. Only the first call reports a full socket.
    queue.script = {
      {-1, EAGAIN}
    };
    queue.service(nullptr);

    CHECK(queue.offered == std::vector<unsigned int>{1, 1, 1, 1});
    CHECK((released(a1) && released(b1) && released(a2) && released(b2)));
    CHECK(from.conn->GetRefCount() == 1);
    CHECK(other.conn->GetRefCount() == 1);
  }

  SECTION("packets left queued by a full socket are released unsent if their connection goes away before the next "
          "service")
  {
    std::vector<Ptr<IOBufferBlock>> blocks;
    for (int i = 0; i < UDPQueue::MAX_MESSAGES_PER_SEND + 6; ++i) {
      blocks.push_back(queue_packet(queue, from, to.addr, "x"));
    }

    queue.script = {
      {-1, EAGAIN}
    };
    queue.service(nullptr);
    REQUIRE(from.conn->GetRefCount() == 1 + 6);

    from.conn->destroy();
    queue.service(nullptr);

    CHECK(queue.offered == std::vector<unsigned int>{UDPQueue::MAX_MESSAGES_PER_SEND});
    CHECK(std::all_of(blocks.begin(), blocks.end(), released));
    CHECK(from.conn->GetRefCount() == 1);
  }

  SECTION("a call without GSO offers at most the messages one sendmmsg() takes")
  {
    std::vector<Ptr<IOBufferBlock>> blocks;
    for (int i = 0; i < 400; ++i) {
      blocks.push_back(queue_packet(queue, from, to.addr, std::string(300, 'x'), 100));
    }

    queue.service(nullptr);

    CHECK(std::all_of(queue.offered.begin(), queue.offered.end(),
                      [](unsigned int n) { return n <= static_cast<unsigned int>(UDPQueue::MAX_MESSAGES_PER_SEND); }));
    CHECK(total(queue.offered) == 1200);
    CHECK(std::all_of(blocks.begin(), blocks.end(), released));
    CHECK(from.conn->GetRefCount() == 1);
  }
}
#ifdef SOL_UDP
TEST_CASE("UDPQueue sends a packet without GSO after a GSO send fails with EIO", "[udp]")
{
  ScriptedQueue  queue(true);
  TestConnection from;
  Receiver       to;

  auto a = queue_packet(queue, from, to.addr, std::string(300, 'x'), 100);

  // With GSO the packet is one message; without it, a message per 100-byte segment.
  queue.script = {
    {-1, EIO}
  };
  queue.service(nullptr);

  CHECK(queue.offered == std::vector<unsigned int>{1, 3});
  CHECK(released(a));
  CHECK(from.conn->GetRefCount() == 1);
}
#endif
#endif
