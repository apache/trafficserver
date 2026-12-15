/** @file

    Behavior and concurrency stress tests for InkFreeList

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

#include <catch2/catch_test_macros.hpp>

#include <tscore/hugepages.h>
#include <tscore/ink_memory.h>
#include <tscore/ink_queue.h>

#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fstream>
#include <limits>
#include <new>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <thread>

#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__SANITIZE_ADDRESS__)
#define TEST_HAVE_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define TEST_HAVE_ASAN 1
#endif
#endif

namespace
{

// Exit codes reported by the forked child of the hugepage fallback test.
constexpr int FALLBACK_OK          = 0;
constexpr int FALLBACK_SETUP_ERROR = 2;
constexpr int FALLBACK_MISALIGNED  = 3;
constexpr int FALLBACK_UNSUPPORTED = 77;

[[maybe_unused]] int       run_in_child(int (*body)());
[[maybe_unused]] int       check_hugepage_fallback();
std::optional<std::size_t> arrange_detectable_fallback();
void                       prepare_for_expected_abort();
void                       cap_address_space(std::size_t headroom);
std::size_t                get_mapped_bytes();
bool                       can_detect_overalignment(std::size_t hugepage_size);
bool                       can_memalign(std::size_t alignment, std::size_t size);
bool                       is_page_aligned(void const *p);

// Deterministic per-thread PRNG so failures are reproducible.
struct XorShift {
  uint64_t state;

  explicit XorShift(uint64_t seed) : state(seed | 1) {}

  uint32_t
  next()
  {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return static_cast<uint32_t>(state >> 32);
  }
};

constexpr int NUM_THREADS = 6;

} // end anonymous namespace

TEST_CASE("InkFreeList: concurrent new/free", "[libts][InkFreeList]")
{
  constexpr int      SLOTS    = 32;
  constexpr int      FL_OPS   = 50000;
  constexpr uint32_t OBJ_SIZE = 128;

  InkFreeList *f = ink_freelist_create("test_InkFreeList", OBJ_SIZE, 64, 8);

  auto worker = [&](int me) {
    XorShift rng(0xc2b2ae3d27d4eb4full * (me + 1));
    void    *slots[SLOTS] = {nullptr};

    for (int op = 0; op < FL_OPS; op++) {
      int i = rng.next() % SLOTS;
      if (slots[i] != nullptr) {
        ink_freelist_free(f, slots[i]);
        slots[i] = nullptr;
      } else {
        slots[i] = ink_freelist_new(f);
        memset(slots[i], me, OBJ_SIZE);
      }
    }
    for (auto &slot : slots) {
      if (slot != nullptr) {
        ink_freelist_free(f, slot);
      }
    }
  };

  std::vector<std::thread> threads;
  for (int t = 0; t < NUM_THREADS; t++) {
    threads.emplace_back(worker, t);
  }
  for (auto &t : threads) {
    t.join();
  }

  REQUIRE(f->used == 0);
}

TEST_CASE("Freelist", "[libts][InkFreeList]")
{
  // The alignment is deliberately larger than the cell size, so cells after
  // the first in a chunk are aligned only if the freelist rounds the cell
  // stride up to the alignment.
  constexpr std::uint32_t alignment{2 * sizeof(std::intptr_t)};

  // There is no error reporting for this routine. The allocation
  // is assumed to never fail. Free cells hold the freelist's next pointer,
  // so the cell type must be at least pointer-sized.
  InkFreeList *f{ink_freelist_create("test#1", sizeof(std::intptr_t), 1, alignment)};

  SECTION("Freelist allocates aligned pointers")
  {
    // A chunk's first cell is page-aligned regardless of the stride. Two
    // consecutive allocations from a fresh chunk are neighboring cells, so at
    // least one of them is at an odd index and would be misaligned by an
    // unrounded stride.
    void *a{ink_freelist_new(f)};
    void *b{ink_freelist_new(f)};

    CHECK(!(reinterpret_cast<std::uintptr_t>(a) & (alignment - 1)));
    CHECK(!(reinterpret_cast<std::uintptr_t>(b) & (alignment - 1)));

    ink_freelist_free(f, a);
    ink_freelist_free(f, b);
  }

  SECTION("Two new freelist allocations")
  {
    std::intptr_t *a{new (ink_freelist_new(f)) std::intptr_t{1}};
    std::intptr_t *b{new (ink_freelist_new(f)) std::intptr_t{2}};

    CHECK(((*a == 1) && (*b == 2)));

    ink_freelist_free(f, a);
    ink_freelist_free(f, b);
  }

  SECTION("Freelist stack behavior")
  {
    void *a{ink_freelist_new(f)};
    void *b{ink_freelist_new(f)};

    ink_freelist_free(f, a);
    ink_freelist_free(f, b);

    void *x{ink_freelist_new(f)};
    void *y{ink_freelist_new(f)};

    CHECK((a == y && b == x));

    ink_freelist_free(f, x);
    ink_freelist_free(f, y);
  }
}

TEST_CASE("Freelist falls back to regular-page alignment when huge pages fail", "[libts][InkFreeList]")
{
#if defined(TEST_HAVE_ASAN)
  SKIP("Address-space limits prevent AddressSanitizer from allocating its own bookkeeping memory");
#elif !defined(RLIMIT_AS)
  SKIP("Address-space limits are unavailable on this platform");
#else
  // The child limits its own address space, which must not affect other tests.
  int const status{run_in_child(check_hugepage_fallback)};

  CAPTURE(status);
  if (WIFEXITED(status) && WEXITSTATUS(status) == FALLBACK_UNSUPPORTED) {
    SKIP("Huge pages are unavailable or the allocator does not over-map hugepage-aligned requests");
  }
  REQUIRE(WIFEXITED(status));
  CHECK(WEXITSTATUS(status) == FALLBACK_OK);
#endif
}

namespace
{

// Runs body in a forked child process and returns the child's wait status.
int
run_in_child(int (*body)())
{
  pid_t const child{fork()};
  if (child < 0) {
    throw std::system_error(errno, std::generic_category(), "fork");
  }
  if (child == 0) {
    _exit(body());
  }

  int status{0};
  if (waitpid(child, &status, 0) != child) {
    throw std::system_error(errno, std::generic_category(), "waitpid");
  }
  return status;
}

// Allocates a hugepage-sized chunk under an address-space cap that fits a
// page-aligned chunk but not a hugepage-aligned one. A fallback that keeps
// hugepage alignment fails the allocation and aborts.
int
check_hugepage_fallback()
try {
  prepare_for_expected_abort();

  std::optional<std::size_t> const hugepage_size{arrange_detectable_fallback()};
  if (!hugepage_size) {
    return FALLBACK_UNSUPPORTED;
  }

  InkFreeList *f{ink_freelist_create("test_hugepage_fallback", *hugepage_size, 1, 8, true)};
  void        *item{ink_freelist_new(f)};

  // A hugepage pool with free pages bypasses the fallback entirely.
  if (f->hugepages_failure == 0) {
    return FALLBACK_UNSUPPORTED;
  }
  if (!is_page_aligned(item)) {
    return FALLBACK_MISALIGNED;
  }
  return FALLBACK_OK;
} catch (std::exception const &e) {
  std::fprintf(stderr, "hugepage fallback test setup failed: %s\n", e.what());
  return FALLBACK_SETUP_ERROR;
}

// Enables huge pages and caps the address space so that a hugepage-aligned
// fallback chunk cannot fit but a page-aligned one can. Returns the hugepage
// size, or nothing if this host cannot tell the two fallbacks apart.
std::optional<std::size_t>
arrange_detectable_fallback()
{
  ats_hugepage_init(1);
  if (!ats_hugepage_enabled()) {
    return std::nullopt;
  }
  std::size_t const hugepage_size{ats_hugepage_size()};

  // glibc maps roughly twice the size for a hugepage-aligned request, but
  // only a page more for a page-aligned one.
  cap_address_space(hugepage_size + hugepage_size / 2);
  if (!can_detect_overalignment(hugepage_size)) {
    return std::nullopt;
  }
  return hugepage_size;
}

// Lets an abort end the process with SIGABRT and without leaving a core file.
void
prepare_for_expected_abort()
{
  std::signal(SIGABRT, SIG_DFL);

  rlimit const no_core{0, 0};
  if (setrlimit(RLIMIT_CORE, &no_core) != 0) {
    throw std::system_error(errno, std::generic_category(), "setrlimit(RLIMIT_CORE)");
  }
}

// Limits the process to the address space it already maps plus headroom.
void
cap_address_space(std::size_t headroom)
{
  // rlim_t is signed on FreeBSD, so brace-initializing it from a size_t narrows.
  rlim_t const cap{static_cast<rlim_t>(get_mapped_bytes() + headroom)};
  rlimit const limit{cap, cap};
  if (setrlimit(RLIMIT_AS, &limit) != 0) {
    throw std::system_error(errno, std::generic_category(), "setrlimit(RLIMIT_AS)");
  }
}

// Reads the process's total mapped address space from /proc, which is what
// RLIMIT_AS is enforced against.
std::size_t
get_mapped_bytes()
{
  std::ifstream     statm{"/proc/self/statm"};
  std::size_t       pages{0};
  std::size_t const page_size{ats_pagesize()};

  if (!(statm >> pages)) {
    throw std::runtime_error("cannot read /proc/self/statm");
  }
  if (page_size == 0 || pages > std::numeric_limits<std::size_t>::max() / page_size) {
    throw std::runtime_error("cannot size the mapped address space from /proc/self/statm");
  }
  return pages * page_size;
}

// Whether the current address-space cap rejects a hugepage-aligned chunk but
// admits a page-aligned one, which is what distinguishes the two fallbacks.
bool
can_detect_overalignment(std::size_t hugepage_size)
{
  return !can_memalign(hugepage_size, hugepage_size) && can_memalign(ats_pagesize(), hugepage_size);
}

bool
can_memalign(std::size_t alignment, std::size_t size)
{
  void *probe{nullptr};

  if (posix_memalign(&probe, alignment, size) != 0) {
    return false;
  }
  std::free(probe);
  return true;
}

bool
is_page_aligned(void const *p)
{
  return (reinterpret_cast<std::uintptr_t>(p) & (ats_pagesize() - 1)) == 0;
}

} // end anonymous namespace
