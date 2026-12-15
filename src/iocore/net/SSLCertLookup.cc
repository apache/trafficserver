/** @file

  SSL Context management

  @par License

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

#include "P_SSLCertLookup.h"

#include "tscore/MatcherUtils.h"
#include "tscore/ink_config.h"

#include "swoc/BufferWriter.h"
#include "swoc/bwf_base.h"

#include "tsutil/Convert.h"

#include "P_SSLUtils.h"
#include "TLSECH.h"

#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <utility>
#include <vector>
#include <openssl/rand.h>

namespace
{
DbgCtl dbg_ctl_ssl{"ssl"};

} // end anonymous namespace

struct SSLAddressLookupKey {
  explicit SSLAddressLookupKey(const IpEndpoint &ip)
  {
    // For IP addresses, the cache key is the hex address with the port concatenated. This makes the
    // lookup insensitive to address formatting and also allow the longest match semantic to produce
    // different matches if there is a certificate on the port.

    swoc::FixedBufferWriter w{key, sizeof(key)};
    w.print("{}", ip.isIp6() ? swoc::bwf::As_Hex(ip.sin6.sin6_addr) :
                               swoc::bwf::As_Hex(ip.sin.sin_addr)); // dump as raw hex bytes, don't format as IP address.
    if (in_port_t port = ip.host_order_port(); port) {
      sep = static_cast<unsigned char>(w.size());
      w.print(".{:x}", port);
    }
    w.write('\0'); // force C-string termination.
  }

  const char *
  get() const
  {
    return key;
  }
  void
  split()
  {
    key[sep] = '\0';
  }
  void
  unsplit()
  {
    key[sep] = '.';
  }

private:
  char          key[(TS_IP6_SIZE * 2) /* hex addr */ + 1 /* dot */ + 4 /* port */ + 1 /* nullptr */];
  unsigned char sep = 0; // offset of address/port separator
};

struct SSLContextStorage {
public:
  SSLContextStorage();
  ~SSLContextStorage();

  /// Add a cert context to storage
  /// @return The @a host_store index or -1 on error.
  int insert(const char *name, SSLCertContext const &cc);

  /// Add a cert context to storage.
  /// @a idx must be a value returned by a previous call to insert.
  /// This creates an alias, a different @a name referring to the same
  /// cert context.
  /// @return @a idx
  int             insert(const char *name, int idx);
  SSLCertContext *lookup(const std::string &name);
  void            printWildDomains() const;
  unsigned
  count() const
  {
    return this->ctx_store.size();
  }
  SSLCertContext *
  get(unsigned i)
  {
    return &this->ctx_store[i];
  }

private:
  /** A struct that can be stored a @c Trie.
      It contains the index of the real certificate and the
      linkage required by @c Trie.
  */
  struct ContextRef {
    ContextRef() {}
    explicit ContextRef(int n) : idx(n) {}
    void
    Print() const
    {
      Dbg(dbg_ctl_ssl, "Item=%p SSL_CTX=#%d", this, idx);
    }
    int idx = -1;           ///< Index in the context store.
    LINK(ContextRef, link); ///< Require by @c Trie
  };

  /// We can only match one layer with the wildcards
  /// This table stores the wildcarded subdomain
  std::unordered_map<std::string, int> wilddomains;
  /// Contexts stored by IP address or FQDN
  std::unordered_map<std::string, int> hostnames;
  /// List for cleanup.
  /// Exactly one pointer to each SSL context is stored here.
  std::vector<SSLCertContext> ctx_store;

  /// Add a context to the clean up list.
  /// @return The index of the added context.
  int store(SSLCertContext const &cc);
};

// Zero out and free the heap space allocated for ticket keys to avoid leaking secrets.
// The first several bytes stores the number of keys and the rest stores the ticket keys.
void
ticket_block_free(void *ptr)
{
  if (ptr) {
    ssl_ticket_key_block *key_block_ptr   = static_cast<ssl_ticket_key_block *>(ptr);
    unsigned              num_ticket_keys = key_block_ptr->num_keys;
    memset(ptr, 0, sizeof(ssl_ticket_key_block) + num_ticket_keys * sizeof(ssl_ticket_key_t));
  }
  ats_free(ptr);
}

ssl_ticket_key_block *
ticket_block_alloc(unsigned count)
{
  ssl_ticket_key_block *ptr;
  size_t                nbytes = sizeof(ssl_ticket_key_block) + count * sizeof(ssl_ticket_key_t);

  ptr = static_cast<ssl_ticket_key_block *>(ats_malloc(nbytes));
  memset(ptr, 0, nbytes);
  ptr->num_keys = count;

  return ptr;
}
ssl_ticket_key_block *
ticket_block_create(char *ticket_key_data, int ticket_key_len)
{
  ssl_ticket_key_block *keyblock        = nullptr;
  unsigned              num_ticket_keys = ticket_key_len / sizeof(ssl_ticket_key_t);
  if (num_ticket_keys == 0) {
    Error("SSL session ticket key is too short (>= 48 bytes are required)");
    goto fail;
  }
  Dbg(dbg_ctl_ssl, "Create %d ticket key blocks", num_ticket_keys);

  keyblock = ticket_block_alloc(num_ticket_keys);

  // Slurp all the keys in the ticket key file. We will encrypt with the first key, and decrypt
  // with any key (for rotation purposes).
  for (unsigned i = 0; i < num_ticket_keys; ++i) {
    const char *data = ticket_key_data + (i * sizeof(ssl_ticket_key_t));

    memcpy(keyblock->keys[i].key_name, data, sizeof(keyblock->keys[i].key_name));
    memcpy(keyblock->keys[i].hmac_secret, data + sizeof(keyblock->keys[i].key_name), sizeof(keyblock->keys[i].hmac_secret));
    memcpy(keyblock->keys[i].aes_key, data + sizeof(keyblock->keys[i].key_name) + sizeof(keyblock->keys[i].hmac_secret),
           sizeof(keyblock->keys[i].aes_key));
  }

  return keyblock;

fail:
  ticket_block_free(keyblock);
  return nullptr;
}

ssl_ticket_key_block *
ssl_create_ticket_keyblock(const char *ticket_key_path)
{
#if TS_HAS_TLS_SESSION_TICKET
  ats_scoped_str        ticket_key_data;
  int                   ticket_key_len;
  ssl_ticket_key_block *keyblock = nullptr;

  if (ticket_key_path != nullptr) {
    ticket_key_data = readIntoBuffer(ticket_key_path, __func__, &ticket_key_len);
    if (!ticket_key_data) {
      Error("failed to read SSL session ticket key from %s", (const char *)ticket_key_path);
      goto fail;
    }
    keyblock = ticket_block_create(ticket_key_data, ticket_key_len);
  } else {
    // Generate a random ticket key
    ssl_ticket_key_t key;
    RAND_bytes(reinterpret_cast<unsigned char *>(&key), sizeof(key));
    keyblock = ticket_block_create(reinterpret_cast<char *>(&key), sizeof(key));
  }

  return keyblock;

fail:
  ticket_block_free(keyblock);
  return nullptr;

#else  /* !TS_HAS_TLS_SESSION_TICKET */
  (void)ticket_key_path;
  return nullptr;
#endif /* TS_HAS_TLS_SESSION_TICKET */
}

SSLCertContext::SSLCertContext(SSLCertContext const &other)
{
  std::shared_lock lock(other.ctx_mutex);
  opt        = other.opt;
  userconfig = other.userconfig;
  ctx_type   = other.ctx_type;
  ctx        = other.ctx;
  cert_index = other.cert_index;
}

SSLCertContext &
SSLCertContext::operator=(SSLCertContext const &other)
{
  if (&other != this) {
    std::scoped_lock lock(this->ctx_mutex, other.ctx_mutex);
    this->opt        = other.opt;
    this->userconfig = other.userconfig;
    this->ctx_type   = other.ctx_type;
    this->ctx        = other.ctx;
    this->cert_index = other.cert_index;
  }
  return *this;
}

shared_SSL_CTX
SSLCertContext::getCtx()
{
  std::shared_lock lock(ctx_mutex);
  return ctx;
}

void
SSLCertContext::setCtx(shared_SSL_CTX sc, std::optional<size_t> index)
{
  std::lock_guard lock(ctx_mutex);
  ctx        = std::move(sc);
  cert_index = index;
}

std::pair<shared_SSL_CTX, std::optional<size_t>>
SSLCertContext::getCtxAndCertIndex() const
{
  std::shared_lock lock(ctx_mutex);
  return {ctx, cert_index};
}

bool
SSLCertContext::setCtxIfCurrent(const shared_SSL_CTX &expected, shared_SSL_CTX sc, std::optional<size_t> index)
{
  std::lock_guard lock(ctx_mutex);
  if (ctx.get() != expected.get()) {
    return false;
  }
  ctx        = std::move(sc);
  cert_index = index;
  return true;
}

SSLCertLookup::SSLCertLookup()
  : ssl_storage(std::make_unique<SSLContextStorage>()),
    ec_storage(std::make_unique<SSLContextStorage>()),
    is_valid(true),
    ssl_default(nullptr)
{
}

SSLCertLookup::~SSLCertLookup() {}

void
SSLCertLookup::setDefaultContext(shared_SSL_CTX ctx) const
{
  // Installed before the context is published, so no connection starts from it without the keys. A
  // context whose install failed is still published. load() reports the failure, so a reload keeps
  // the previous lookup, at startup exit_on_load_fail decides, and a secret update serves the new
  // certificate without ECH rather than the old one.
  if (ctx && ech_keys && !ech_keys->install(ctx.get())) {
    Error("failed to install the ECH keys on the default context");
    ech_install_failed = true;
  }
  std::lock_guard<ts::bravo::shared_mutex> lock(default_ctx_mutex);
  ssl_default = std::move(ctx);
}

SSLCertContext *
SSLCertLookup::find(const std::string &address, [[maybe_unused]] SSLCertContextType ctxType) const
{
#ifdef OPENSSL_IS_BORINGSSL
  // If the context is EC supportable, try finding that first.
  if (ctxType == SSLCertContextType::EC) {
    auto ctx = this->ec_storage->lookup(address);
    if (ctx != nullptr) {
      return ctx;
    }
  }
#endif
  // non-EC last resort
  return this->ssl_storage->lookup(address);
}

SSLCertContext *
SSLCertLookup::find(const IpEndpoint &address) const
{
#ifdef OPENSSL_IS_BORINGSSL
  // If the context is EC supportable, try finding that first.
  if (auto *cc = this->find(address, SSLCertContextType::EC)) {
    return cc;
  }
#endif

  return this->find(address, SSLCertContextType::RSA);
}

/// @return The context @a key names in @a rsa, else the one it names in @a ec, else nullptr.
static SSLCertContext *
lookup_rsa_then_ec(SSLContextStorage &rsa, SSLContextStorage &ec, const char *key)
{
  if (auto *cc = rsa.lookup(key)) {
    return cc;
  }
  return ec.lookup(key);
}

SSLCertContext *
SSLCertLookup::find_for_client(const IpEndpoint &address, SSLCertContextType ctxType) const
{
  if (ctxType != SSLCertContextType::RSA) {
    return this->find(address);
  }

  // A client classified as RSA may be able to use an RSA certificate. It stays on the most specific entry and gets
  // its EC context when it has no RSA one: only P-256 EC support is recognized, so the client may well be able to use it.
  SSLAddressLookupKey key(address);

  if (auto *cc = lookup_rsa_then_ec(*ssl_storage, *ec_storage, key.get())) {
    return cc;
  }
  if (address.network_order_port()) {
    key.split();
    return lookup_rsa_then_ec(*ssl_storage, *ec_storage, key.get());
  }
  return nullptr;
}

SSLCertContext *
SSLCertLookup::find(const IpEndpoint &address, [[maybe_unused]] SSLCertContextType ctxType) const
{
  SSLAddressLookupKey key(address);

#ifdef OPENSSL_IS_BORINGSSL
  SSLContextStorage *storage = nullptr;
  switch (ctxType) {
  case SSLCertContextType::GENERIC:
  case SSLCertContextType::RSA:
    storage = ssl_storage.get();
    break;
  case SSLCertContextType::EC:
    storage = ec_storage.get();
    break;
  default:
    ink_assert(false);
    return nullptr;
  }
#else
  SSLContextStorage *storage = ssl_storage.get();
#endif

  // First try the full address.
  if (auto *cc = storage->lookup(key.get())) {
    return cc;
  }

  // If that failed, try the address without the port.
  if (address.network_order_port()) {
    key.split();
    return storage->lookup(key.get());
  }

  return nullptr;
}

int
SSLCertLookup::insert(const char *name, SSLCertContext const &cc)
{
#ifdef OPENSSL_IS_BORINGSSL
  switch (cc.ctx_type) {
  case SSLCertContextType::GENERIC:
  case SSLCertContextType::RSA:
    return this->ssl_storage->insert(name, cc);
  case SSLCertContextType::EC:
    return this->ec_storage->insert(name, cc);
  default:
    ink_assert(false);
    return -1;
  }
#else
  return this->ssl_storage->insert(name, cc);
#endif
}

int
SSLCertLookup::insert(const IpEndpoint &address, SSLCertContext const &cc)
{
  SSLAddressLookupKey key(address);

#ifdef OPENSSL_IS_BORINGSSL
  switch (cc.ctx_type) {
  case SSLCertContextType::GENERIC:
  case SSLCertContextType::RSA:
    return this->ssl_storage->insert(key.get(), cc);
  case SSLCertContextType::EC:
    return this->ec_storage->insert(key.get(), cc);
  default:
    ink_assert(false);
    return -1;
  }
#else
  return this->ssl_storage->insert(key.get(), cc);
#endif
}

unsigned
SSLCertLookup::count(SSLCertContextType ctxType) const
{
  switch (ctxType) {
  case SSLCertContextType::EC:
#ifdef OPENSSL_IS_BORINGSSL
    return ec_storage->count();
#endif
  case SSLCertContextType::RSA:
  default:
    return ssl_storage->count();
  }
}

SSLCertContext *
SSLCertLookup::get(unsigned i, SSLCertContextType ctxType) const
{
  switch (ctxType) {
  case SSLCertContextType::EC:
#ifdef OPENSSL_IS_BORINGSSL
    return ec_storage->get(i);
#endif
  case SSLCertContextType::RSA:
  default:
    return ssl_storage->get(i);
  }
}

void
SSLCertLookup::register_cert_secrets(std::vector<std::string> const &cert_secrets, const shared_SSLMultiCertConfigParams &policy)
{
  for (auto const &secret : cert_secrets) {
    cert_secret_registry[secret].insert(policy);
  }
}

void
SSLCertLookup::getPolicies(const std::string &secret_name, std::set<shared_SSLMultiCertConfigParams> &policies) const
{
  auto iter = cert_secret_registry.find(secret_name);
  if (iter != cert_secret_registry.end()) {
    policies.insert(iter->second.begin(), iter->second.end());
  }
}

SSLContextStorage::SSLContextStorage() {}

SSLContextStorage::~SSLContextStorage() {}

int
SSLContextStorage::store(SSLCertContext const &cc)
{
  this->ctx_store.push_back(cc);
  return this->ctx_store.size() - 1;
}

int
SSLContextStorage::insert(const char *name, SSLCertContext const &cc)
{
  int idx = this->store(cc);
  idx     = this->insert(name, idx);
  if (idx < 0) {
    this->ctx_store.pop_back();
  }
  return idx;
}

int
SSLContextStorage::insert(const char *name, int idx)
{
  ats_wildcard_matcher wildcard;
  char                 lower_case_name[TS_MAX_HOST_NAME_LEN + 1];
  ts::transform_lower(name, lower_case_name);

  shared_SSL_CTX ctx = this->ctx_store[idx].getCtx();
  if (wildcard.match(lower_case_name)) {
    // Strip the wildcard and store the subdomain
    const char *subdomain = index(lower_case_name, '*');
    if (subdomain && subdomain[1] == '.') {
      subdomain += 2; // Move beyond the '.'
    } else {
      subdomain = nullptr;
    }
    if (subdomain) {
      if (auto it = this->wilddomains.find(subdomain); it != this->wilddomains.end()) {
        Dbg(dbg_ctl_ssl, "previously indexed '%s' with SSL_CTX #%d, cannot index it with SSL_CTX #%d now", lower_case_name,
            it->second, idx);
        idx = -1;
      } else {
        this->wilddomains.emplace(subdomain, idx);
        Dbg(dbg_ctl_ssl, "indexed '%s' with SSL_CTX %p [%d]", lower_case_name, ctx.get(), idx);
      }
    }
  } else {
    if (auto it = this->hostnames.find(lower_case_name); it != this->hostnames.end() && idx != it->second) {
      Dbg(dbg_ctl_ssl, "previously indexed '%s' with SSL_CTX %d, cannot index it with SSL_CTX #%d now", lower_case_name, it->second,
          idx);
      idx = -1;
    } else {
      this->hostnames.emplace(lower_case_name, idx);
      Dbg(dbg_ctl_ssl, "indexed '%s' with SSL_CTX %p [%d]", lower_case_name, ctx.get(), idx);
    }
  }
  return idx;
}

void
SSLContextStorage::printWildDomains() const
{
  for (auto &&it : this->wilddomains) {
    Dbg(dbg_ctl_ssl, "Stored wilddomain %s", it.first.c_str());
  }
}

SSLCertContext *
SSLContextStorage::lookup(const std::string &name)
{
  // First look for an exact name match
  if (auto it = this->hostnames.find(name); it != this->hostnames.end()) {
    return &(this->ctx_store[it->second]);
  }
  // Try lower casing it
  char lower_case_name[TS_MAX_HOST_NAME_LEN + 1];
  ts::transform_lower(name, lower_case_name);
  if (auto it_lower = this->hostnames.find(lower_case_name); it_lower != this->hostnames.end()) {
    return &(this->ctx_store[it_lower->second]);
  }

  // Then strip off the top domain name and look for a wildcard domain match
  const char *subdomain = index(lower_case_name, '.');
  if (subdomain) {
    ++subdomain; // Move beyond the '.'
    if (auto it = this->wilddomains.find(subdomain); it != this->wilddomains.end()) {
      return &(this->ctx_store[it->second]);
    }
  }
  return nullptr;
}

#if TS_HAS_TESTS

#include "tscore/TestBox.h"

static char *
reverse_dns_name(const char *hostname, char (&reversed)[TS_MAX_HOST_NAME_LEN + 1])
{
  char       *ptr  = reversed + sizeof(reversed);
  const char *part = hostname;

  *(--ptr) = '\0'; // NUL-terminate

  while (*part) {
    ssize_t len    = strcspn(part, ".");
    ssize_t remain = ptr - reversed;

    if (remain < (len + 1)) {
      return nullptr;
    }

    ptr -= len;
    memcpy(ptr, part, len);

    // Skip to the next domain component. This will take us to either a '.' or a NUL.
    // If it's a '.' we need to skip over it.
    part += len;
    if (*part == '.') {
      ++part;
      *(--ptr) = '.';
    }
  }
  ts::transform_lower(ptr, {ptr, strlen(ptr) + 1});

  return ptr;
}

REGRESSION_TEST(SSLWildcardMatch)(RegressionTest *t, int /* atype ATS_UNUSED */, int *pstatus)
{
  TestBox              box(t, pstatus);
  ats_wildcard_matcher wildcard;

  box = REGRESSION_TEST_PASSED;

  box.check(wildcard.match("foo.com") == false, "foo.com is not a wildcard");
  box.check(wildcard.match("*.foo.com") == true, "*.foo.com is a wildcard");
  box.check(wildcard.match("bar*.foo.com") == false, "bar*.foo.com not a wildcard");
  box.check(wildcard.match("*bar.foo.com") == false, "*bar.foo.com not a wildcard");
  box.check(wildcard.match("b*ar.foo.com") == false, "*bar.foo.com not a wildcard");
  box.check(wildcard.match("bar.*.foo.com") == false, "bar.*.foo.com not a wildcard");
  box.check(wildcard.match("*.*.foo.com") == false, "multiple *");
  box.check(wildcard.match("*") == false, "* is not a wildcard");
  box.check(wildcard.match("") == false, "'' is not a wildcard");
  box.check(wildcard.match("foo[0-9]+.example.com") == false, "regex is not wildcard");
}

REGRESSION_TEST(SSLReverseHostname)(RegressionTest *t, int /* atype ATS_UNUSED */, int *pstatus)
{
  TestBox box(t, pstatus);

  char reversed[TS_MAX_HOST_NAME_LEN + 1];

#define _R(name) reverse_dns_name(name, reversed)

  box = REGRESSION_TEST_PASSED;

  box.check(strcmp(_R("foo.com"), "com.foo") == 0, "reversed foo.com");
  box.check(strcmp(_R("bar.foo.com"), "com.foo.bar") == 0, "reversed bar.foo.com");
  box.check(strcmp(_R("foo"), "foo") == 0, "reversed foo");
  box.check(strcmp(_R("foo.Com"), "Com.foo") != 0, "mixed case reversed foo.com mismatch");
  box.check(strcmp(_R("foo.Com"), "com.foo") == 0, "mixed case reversed foo.com match");

#undef _R
}

#endif // TS_HAS_TESTS
