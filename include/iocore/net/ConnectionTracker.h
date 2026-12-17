/** @file

  A brief file description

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

#pragma once

#include "swoc/IntrusiveHashMap.h"

#include <string_view>
#include <chrono>
#include <atomic>
#include <memory>
#include <mutex>
#include <sstream>
#include <tuple>
#include <utility>
#include "records/RecCore.h"
#include "tscore/ink_platform.h"
#include "tscore/ink_config.h"
#include "tscore/ink_mutex.h"
#include "tscore/ink_inet.h"
#include "tscore/Diags.h"
#include "tscore/CryptoHash.h"
#include "swoc/bwf_fwd.h"
#include "swoc/TextView.h"
#include <tscore/MgmtDefs.h>
#include "iocore/net/SessionSharingAPIEnums.h"
#include "tsutil/Metrics.h"
#include "tsutil/Bravo.h"

/**
 * Singleton class to keep track of the number of inbound and outbound connections.
 *
 * Outbound connections are divided into equivalence classes called "groups"
 * here. For outbound connections, groups will vary based on the session
 * matching configuration.  For inbound connections, a group is always based on
 * the remote IP address.  Tracking data is stored for each group.
 */
class ConnectionTracker
{
  using self_type = ConnectionTracker; ///< Self reference type.

public:
  // Non-copyable.
  ConnectionTracker(const self_type &)    = delete;
  self_type &operator=(const self_type &) = delete;

  /// Definition of an upstream server group equivalence class.
  enum MatchType {
    MATCH_IP   = TS_SERVER_OUTBOUND_MATCH_IP,   ///< Match by IP address.
    MATCH_PORT = TS_SERVER_OUTBOUND_MATCH_PORT, ///< Match by IP address and port.
    MATCH_HOST = TS_SERVER_OUTBOUND_MATCH_HOST, ///< Match by hostname (FQDN).
    MATCH_BOTH = TS_SERVER_OUTBOUND_MATCH_BOTH, ///< Hostname, IP Address and port.
  };

  /// String equivalents for @c MatchType.
  static const std::array<std::string_view, static_cast<int>(MATCH_BOTH) + 1> MATCH_TYPE_NAME;

  /** Whether, and how, the per hostname aggregate metrics are published.
   *
   * This is independent of @c TxnConfig::metric_enabled, which decides only whether per server
   * metrics exist for a group at all. The per group metrics are always created in the hidden metric
   * store; what varies here is what gets published from them.
   *
   * Two kinds of per hostname aggregate exist. The *sums* are @c current_connection,
   * @c total_connection and @c blocked_connection added across the groups of a hostname. The *max*
   * is @c current_connection.max, the largest @c current_connection among those groups. Which of
   * them are published, and whether the per group metrics are published alongside, is what this
   * selects:
   *
   *   | value                | per group | sums | max |
   *   |----------------------|-----------|------|-----|
   *   | @c AGGREGATE_NONE    | yes       | no   | no  |
   *   | @c AGGREGATE_GROUP   | yes       | yes  | yes |
   *   | @c AGGREGATE_MAX     | no        | no   | yes |
   *   | @c AGGREGATE_SUM     | no        | yes  | yes |
   *
   * @c AGGREGATE_NONE is the default and matches the behavior of releases that had no aggregate
   * support. @c AGGREGATE_MAX is the smallest useful configuration: one metric per hostname,
   * answering how close the busiest group is to @c per_server.connection.max. @c AGGREGATE_SUM adds
   * the totals for that hostname. Both keep the published metric count proportional to hostnames
   * rather than to groups.
   *
   * Where a group has no aggregate to belong to -- see @c Group::host_metric_name, which only
   * yields a name for match type @c MATCH_BOTH -- the per group metrics are published whatever this
   * says, since otherwise nothing at all would be reported for that group.
   *
   * Keeping the per group metrics in the hidden store in every case means changing this at runtime
   * is only a change of what is registered for publication, with no metric to migrate between the
   * two stores.
   *
   * A change is applied per group, when that group is next constructed, which happens on the first
   * connection after its count last fell to zero. A group that never goes idle keeps whatever was
   * in effect when it was created.
   *
   * The per group names belong to one group, so a group that stops publishing them retracts them,
   * see @c ts::Metrics::unlist. The sums and the max are named per hostname and shared by its
   * groups, so a group that stops publishing those only stops contributing to them, see
   * @c ts::Metrics::Derived::remove_source; they are retracted once no group of that hostname
   * publishes them.
   *
   * The records layer validates and clamps this to 0..3. A plugin setting the overridable config
   * directly is not clamped, see @c METRIC_AGGREGATE_CONV; any other value behaves as
   * @c AGGREGATE_GROUP, publishing everything.
   */
  enum MetricAggregate : int {
    AGGREGATE_NONE  = 0, ///< No hostname aggregate; the per group metrics are published.
    AGGREGATE_GROUP = 1, ///< Hostname sums and max, published along with the per group metrics.
    AGGREGATE_MAX   = 2, ///< Hostname max only; the per group metrics stay hidden.
    AGGREGATE_SUM   = 3, ///< Hostname sums and max; the per group metrics stay hidden.
  };

  /// Per transaction configuration values.
  struct TxnConfig {
    int             server_max{0};                    ///< Maximum concurrent server connections.
    int             server_min{0};                    ///< Minimum keepalive server connections.
    MatchType       server_match{MATCH_IP};           ///< Server match type.
    int             metric_enabled{0};                ///< Whether per server metrics exist for a group.
    MetricAggregate metric_aggregate{AGGREGATE_NONE}; ///< What is published, see @c MetricAggregate.
  };

  /** Static configuration values. */
  struct GlobalConfig {
    GlobalConfig() = default;
    GlobalConfig(GlobalConfig const &);
    GlobalConfig &operator=(GlobalConfig const &);

    std::chrono::seconds client_alert_delay{60}; ///< Alert delay in seconds.
    std::chrono::seconds server_alert_delay{60}; ///< Alert delay in seconds.
    std::string          metric_prefix;          ///< Per server metric prefix.
    swoc::IPRangeSet     client_exempt_list;     ///< The set of IP addresses to not block due client connection counting.
    /// Fast-path flag to skip acquiring client_exempt_list_mutex when the exempt list is empty.
    /// Every writer must update this under client_exempt_list_mutex.
    std::atomic<bool>               has_client_exempt_entries{false};
    mutable ts::bravo::shared_mutex client_exempt_list_mutex; ///< Protects client_exempt_list from concurrent access.
  };

  // The names of the configuration values.
  // Unfortunately these are not used in RecordsConfig.cc so that must be made consistent by hand.
  // Note: These need to be @c constexpr or there are static initialization ordering risks.
  static constexpr std::string_view CONFIG_CLIENT_VAR_ALERT_DELAY{"proxy.config.http.per_client.connection.alert_delay"};
  static constexpr std::string_view CONFIG_CLIENT_VAR_EXEMPT_LIST{"proxy.config.http.per_client.connection.exempt_list"};
  static constexpr std::string_view CONFIG_SERVER_VAR_MAX{"proxy.config.http.per_server.connection.max"};
  static constexpr std::string_view CONFIG_SERVER_VAR_MIN{"proxy.config.http.per_server.connection.min"};
  static constexpr std::string_view CONFIG_SERVER_VAR_MATCH{"proxy.config.http.per_server.connection.match"};
  static constexpr std::string_view CONFIG_SERVER_VAR_ALERT_DELAY{"proxy.config.http.per_server.connection.alert_delay"};
  static constexpr std::string_view CONFIG_SERVER_VAR_METRIC_ENABLED{"proxy.config.http.per_server.connection.metric_enabled"};
  static constexpr std::string_view CONFIG_SERVER_VAR_METRIC_AGGREGATE{"proxy.config.http.per_server.connection.metric_aggregate"};
  static constexpr std::string_view CONFIG_SERVER_VAR_METRIC_PREFIX{"proxy.config.http.per_server.connection.metric_prefix"};

  /// A record for the outbound connection count.
  /// These are stored per outbound session equivalence class, as determined by the session matching.
  struct Group {
    /// Base clock.
    using Clock = std::chrono::system_clock;
    /// Time point type, based on the clock to be used.
    using TimePoint = Clock::time_point;
    /// Raw type for clock / time point counts.
    using Ticker = TimePoint::rep;
    /// Length of time to suppress alerts for a group.
    static const std::chrono::seconds ALERT_DELAY;

    /// Equivalence key - two groups are equivalent if their keys are equal.
    struct Key {
      IpEndpoint const &_addr;       ///< Remote IP address.
      CryptoHash const &_hash;       ///< Hash of the FQDN.
      MatchType const  &_match_type; ///< Type of matching.
    };

    enum class DirectionType { INBOUND, OUTBOUND };

    DirectionType               _direction;               ///< Whether the group is for inbound or outbound connections.
    IpEndpoint                  _addr;                    ///< Remote IP address.
    CryptoHash                  _hash;                    ///< Hash of the FQDN.
    MatchType                   _match_type{MATCH_IP};    ///< Type of matching.
    std::string                 _fqdn;                    ///< Expanded FQDN, set if matching on FQDN.
    int                         _min_keep_alive_conns{0}; /// < Min keep alive conns on this server group
    Key                         _key;                     ///< Pre-assembled key which references the following members.
    std::chrono::seconds const &_alert_delay; ///< A reference to client or server alert_delay depending upon connection direction.

    // Counting data.
    std::atomic<int>    _count{0};      ///< Number of inbound or outbound connections.
    std::atomic<int>    _count_max{0};  ///< largest observed @a count value.
    std::atomic<int>    _blocked{0};    ///< Number of connections blocked since last alert.
    std::atomic<int>    _in_queue{0};   ///< # of connections queued, waiting for a connection.
    std::atomic<Ticker> _last_alert{0}; ///< Absolute time of the last alert.

    // Recording data as metrics. These are always in the hidden metric store when created; see
    // @c MetricAggregate for how they are published.
    ts::Metrics::Gauge::AtomicType   *_count_metric       = nullptr;
    ts::Metrics::Counter::AtomicType *_count_total_metric = nullptr;
    ts::Metrics::Counter::AtomicType *_blocked_metric     = nullptr;

    /** Constructor.
     * Construct from @c Key because the use cases do a table lookup first so the @c Key is already constructed.
     * @param key A populated @c Key structure - values are copied to the @c Group.
     * @param fqdn The full FQDN.
     * @param min_keep_alive The minimum number of origin keep alive connections to maintain.
     * @param metric_enabled Whether the transaction creating this group wants per server metrics.
     * @param metric_aggregate What that transaction wants published, see @c MetricAggregate.
     * @param[in] direction Whether the connection group is inbound or outbound.
     */
    Group(DirectionType direction, Key const &key, std::string_view fqdn, int min_keep_alive, int metric_enabled = 0,
          MetricAggregate metric_aggregate = AGGREGATE_NONE);
    ~Group();
    /// Key equality checker.
    static bool equal(Key const &lhs, Key const &rhs);
    /// Hashing function.
    static size_t hash(Key const &);
    /// Check and clear alert enable.
    /// This is a modifying call - internal state will be updated to prevent too frequent alerts.
    /// @param lat The last alert time, in epoch seconds, if the method returns @c true.
    /// @return @c true if an alert should be generated, @c false otherwise.
    bool should_alert(std::time_t *lat = nullptr);
    /// Time of the last alert in epoch seconds.
    std::time_t        get_last_alert_epoch_time() const;
    static std::string metric_name(const Key &key, std::string_view fqdn, std::string metric_prefix);

    /** Name of the metric which aggregates a value across all groups of a hostname.
     *
     * Only @c MATCH_BOTH keys carry both a hostname and an address, so it is the only match type
     * whose groups can be gathered by hostname at all. @c MATCH_IP and @c MATCH_PORT key on the
     * address alone and one such group is shared by every hostname resolving to it, so there is no
     * single hostname to aggregate it under. For @c MATCH_HOST there is exactly one group per
     * hostname, so an aggregate would be over a set of one, and @c Group::metric_name already
     * returns the FQDN alone for that match type - identical to what this would return, so
     * publishing both would collide on one name.
     *
     * Note that reasoning holds within a single match type. @c TxnConfig::server_match is
     * overridable, so one hostname can be @c MATCH_HOST on one mapping and @c MATCH_BOTH on
     * another, and then that group's own published name and this aggregate name are the same
     * string and are merged into one derived metric.
     *
     * @param key The group key.
     * @param fqdn The full FQDN.
     * @param metric_prefix The configured metric prefix.
     * @return The metric name, or an empty string if @a key is not @c MATCH_BOTH.
     */
    static std::string host_metric_name(const Key &key, std::string_view fqdn, std::string metric_prefix);

    /// Release the reference count to this group. On the last release, remove
    /// the group from the group table, unless the table entry for its key is a
    /// different group that replaced it.
    void release();
  };

  /// Container for per transaction state and operations.
  struct TxnState {
    std::shared_ptr<Group> _g;                 ///< Active group for this transaction.
    bool                   _reserved_p{false}; ///< Set if a connection slot has been reserved.
    bool                   _queued_p{false};   ///< Set if the connection is delayed / queued.

    /// Check if tracking is active.
    bool is_active() const;

    /// Reserve a connection on the group that the table has for the key of @a _g.
    /// This can change @a _g to a group that replaced it.
    /// @return the number of tracked connections.
    int reserve();
    /// Release a connection reservation.
    void release();
    /// Note blocking a transaction.
    void blocked();
    /// Clear all reservations.
    void clear();
    /// Transfer ownership of the group outside of this state.
    /// @return The group for this reservation.
    std::shared_ptr<Group> drop();
    /// Update the maximum observed count if needed against @a count.
    void update_max_count(int count);

    /** Generate a Notice that the group has become unblocked.
     *
     * @param config Transaction local configuration.
     * @param count Current connection count for display in message.
     * @param addr IP address of the upstream.
     */
    void Note_Unblocked(const TxnConfig *config, int count, const sockaddr *addr);

    /** Generate a Warning that a connection was blocked.
     *
     * @param max_connections The maximum configured number of connections for the group.
     * @param[in] id ID to display in Warning.
     * @param count Count value to display in Warning.
     * @param addr IP address of the upstream.
     * @param debug_tag Tag to use for the debug message. If no debug message should be generated set this to @c nullptr.
     */
    void Warn_Blocked(int max_connections, int64_t id, int count, const sockaddr *addr, DbgCtl *debug_tag = nullptr);
  };

  /** Get or create the @c Group for the specified inbound session properties.
   * @param addr The IP address of the client.
   * @return A @c Group for the arguments, existing if possible and created if not.
   */
  static TxnState obtain_inbound(IpEndpoint const &addr);

  /** Whether client connections from @a addr are exempt from proxy.config.net.connections_throttle and
   * proxy.config.net.per_client.max_connections_in.
   *
   * @param addr The peer address of the client socket, not an address from a PROXY protocol header.
   * @return @c true if @a addr is in the client exempt list.
   */
  static bool is_client_exempt(IpEndpoint const &addr);

  /** Get or create the @c Group for the specified outbound session properties.
   * @param txn_cnf The transaction local configuration.
   * @param fqdn The fully qualified domain name of the upstream.
   * @param addr The IP address of the upstream.
   * @return A @c Group for the arguments, existing if possible and created if not.
   */
  static TxnState obtain_outbound(TxnConfig const &txn_cnf, std::string_view fqdn, IpEndpoint const &addr);

  /** Get the currently existing inbound groups.
   * @param [out] groups parameter - pointers to the groups are pushed in to this container.
   *
   * The groups are loaded in to @a groups, which is cleared before loading. Note the groups returned will remain valid
   * although data inside the groups is volatile.
   */
  static void get_inbound_groups(std::vector<std::shared_ptr<Group const>> &groups);

  /** Get the currently existing outbound groups.
   * @param [out] groups parameter - pointers to the groups are pushed in to this container.
   *
   * The groups are loaded in to @a groups, which is cleared before loading. Note the groups returned will remain valid
   * although data inside the groups is volatile.
   */
  static void get_outbound_groups(std::vector<std::shared_ptr<Group const>> &groups);

  /** Write the inbound connection tracking data to JSON.
   * @return string containing a JSON encoding of the table.
   */
  static std::string inbound_to_json_string();

  /** Write the outbound connection tracking data to JSON.
   * @return string containing a JSON encoding of the table.
   */
  static std::string outbound_to_json_string();
  /** Write the groups to @a f.
   * @param f Output file.
   */
  static void dump(FILE *f);
  /** Write the groups to @a f.
   * @param f Output file.
   */
  static void dump_inbound(FILE *f);
  /** Write the groups to @a f.
   * @param f Output file.
   */
  static void dump_outbound(FILE *f);

  /** Do global initialization.
   *
   * This sets up the global configuration and any configuration update callbacks needed. It is presumed
   * the caller has set up the actual storage where the global configuration data is stored.
   *
   * @param[in,out] global The storage for the global configuration data.
   * @param txn The storage for the default per transaction data.
   * @param config_cb The callback to invoke when a configuration is updated.
   */
  static void config_init(GlobalConfig *global, TxnConfig *txn, RecConfigUpdateCb const &config_cb);

  /** Set the client connection exempt list programmatically.
   *
   * This allows plugins to override the per-client connection exempt list with their own
   * IPRangeSet. This will replace the existing exempt list entirely.
   *
   * @param ip_ranges The IPRangeSet containing the addresses that should be exempt from per-client connection limits.
   * @return true if the exempt list was successfully updated, false otherwise.
   */
  static bool set_client_exempt_list(swoc::IPRangeSet const &ip_ranges);

  /** Add an IP range to the client connection exempt list.
   *
   * This allows plugins to add an additional IP range to the existing per-client connection exempt list.
   * The new range will be added to any existing ranges in the list.
   *
   * @param ip_range The IPRange containing the addresses to add to the exempt list.
   * @return true if the range was successfully added, false otherwise.
   */
  static bool add_client_exempt_range(swoc::IPRange const &ip_range);

  /** Remove an IP range from the client connection exempt list.
   *
   * This allows plugins to remove an IP range from the existing per-client connection exempt list.
   * If the range is not present in the list, the operation succeeds without error.
   *
   * @param ip_range The IPRange containing the addresses to remove from the exempt list.
   * @return true if the operation completed successfully, false otherwise.
   */
  static bool remove_client_exempt_range(swoc::IPRange const &ip_range);

  /** Clear all IP ranges from the client connection exempt list.
   *
   * This allows plugins to remove all entries from the per-client connection exempt list.
   */
  static void clear_client_exempt_list();

  /// Debug control used for debugging output.
  static inline DbgCtl dbg_ctl{"conn_track"};

  /** Convert a string to a match type.
   *
   * @a type is updated only if this method returns @c true.
   *
   * @param [in] tag Tag to look up.
   * @param [out] type Resulting type.
   * @return @c true if @a tag was valid and @a type was updated, otherwise @c false.
   */
  static bool lookup_match_type(std::string_view tag, MatchType &type);

  /** Generate a warning message for a bad @c MatchType tag.
   *
   * @param tag The invalid tag.
   */
  static void Warning_Bad_Match_Type(std::string_view tag);

  // Converters for overridable values for use in the TS API.
  static const MgmtConverter MIN_SERVER_CONV;
  static const MgmtConverter MAX_SERVER_CONV;
  static const MgmtConverter SERVER_MATCH_CONV;
  static const MgmtConverter METRIC_ENABLED_CONV;
  static const MgmtConverter METRIC_AGGREGATE_CONV;

protected:
  static GlobalConfig *_global_config; ///< Global configuration data.

  /// Provide std::unordered_map compatible hash and equality functions for @c Group.
  struct GroupMapHelper {
    using key_type   = Group::Key const &;
    using value_type = Group;

    /// Return the hash of @a key.
    size_t operator()(key_type &key) const;

    /// Compare @a lhs and @a rhs for equality.
    bool operator()(key_type &lhs, key_type &rhs) const;
  };

  /// Internal implementation class instance.
  struct TableSingleton {
    friend struct ConnectionTracker::Group;
    std::unordered_map<Group::Key, std::shared_ptr<Group>, GroupMapHelper, GroupMapHelper>
               _table; ///< Hash table of connection groups.
    std::mutex _mutex; ///< Lock for insert, delete, and find.
  };
  static TableSingleton _inbound_table;
  static TableSingleton _outbound_table;

  /// Get the implementation instance.
  /// @note This is done purely to allow subclasses to reuse methods in this class.
  TableSingleton &inbound_instance();
  TableSingleton &outbound_instance();
};

inline ConnectionTracker::TableSingleton &
ConnectionTracker::inbound_instance()
{
  return _inbound_table;
}

inline ConnectionTracker::TableSingleton &
ConnectionTracker::outbound_instance()
{
  return _outbound_table;
}

inline size_t
ConnectionTracker::Group::hash(const Key &key)
{
  switch (key._match_type) {
  case MATCH_IP:
    return ats_ip_hash(&key._addr.sa);
  case MATCH_PORT:
    return ats_ip_port_hash(&key._addr.sa);
  case MATCH_HOST:
    return key._hash.fold();
  case MATCH_BOTH:
    return ats_ip_port_hash(&key._addr.sa) ^ key._hash.fold();
  default:
    return 0;
  }
}

inline std::string
ConnectionTracker::Group::metric_name(const Key &key, std::string_view fqdn, std::string metric_prefix)
{
  std::string metric_name = "";
  char        buf[INET6_ADDRSTRLEN];

  switch (key._match_type) {
  case MATCH_IP:
    metric_name += ats_ip_ntop(&key._addr.sa, buf, sizeof(buf));
    break;
  case MATCH_PORT:
    metric_name += ats_ip_nptop(&key._addr.sa, buf, sizeof(buf));
    break;
  case MATCH_HOST:
    metric_name += std::string(fqdn);
    break;
  case MATCH_BOTH:
    metric_name += std::string(fqdn) + "." + ats_ip_nptop(&key._addr.sa, buf, sizeof(buf));
    break;
  default:
    Warning("Invalid matching type to add to per_server.connections metrics");
  }
  return metric_prefix.empty() ? std::move(metric_name) : metric_prefix + "." + metric_name;
}

inline std::string
ConnectionTracker::Group::host_metric_name(const Key &key, std::string_view fqdn, std::string metric_prefix)
{
  if (MATCH_BOTH != key._match_type) {
    return {}; // Only MATCH_BOTH keys carry the hostname needed to gather groups under it.
  }
  return metric_prefix.empty() ? std::string(fqdn) : metric_prefix + "." + std::string(fqdn);
}

inline bool
ConnectionTracker::TxnState::is_active() const
{
  return nullptr != _g;
}

inline int
ConnectionTracker::TxnState::reserve()
{
  _reserved_p = true;

  // Group::release() can erase this group from the table after the lookup. With the table lock, the
  // count goes to the group that the table has for the key.
  TableSingleton             &table = _g->_direction == Group::DirectionType::INBOUND ? _inbound_table : _outbound_table;
  std::lock_guard<std::mutex> lock(table._mutex);
  _g = table._table.try_emplace(_g->_key, _g).first->second;

  // @a _count is always the authoritative count; the metrics, if enabled, only mirror it.
  auto count = ++_g->_count;
  if (_g->_count_metric != nullptr) {
    ts::Metrics::Gauge::increment(_g->_count_metric);
    ts::Metrics::Counter::increment(_g->_count_total_metric);
  }
  return count;
}

inline void
ConnectionTracker::TxnState::release()
{
  if (_reserved_p) {
    _reserved_p = false;
    --_g->_count;
    if (_g->_count_metric != nullptr) {
      ts::Metrics::Gauge::decrement(_g->_count_metric);
    }
  }
}

inline std::shared_ptr<ConnectionTracker::Group>
ConnectionTracker::TxnState::drop()
{
  _reserved_p = false;
  return std::move(_g);
}

inline void
ConnectionTracker::TxnState::clear()
{
  if (_g) {
    this->release();
    _g = nullptr;
  }
}

inline void
ConnectionTracker::TxnState::update_max_count(int count)
{
  auto cmax = _g->_count_max.load(std::memory_order_relaxed);

  while (count > cmax) {
    if (_g->_count_max.compare_exchange_weak(cmax, count, std::memory_order_relaxed, std::memory_order_relaxed)) {
      break;
    }
    // cmax was reloaded by the failed exchange; retry if we are still larger.
  }
}

inline void
ConnectionTracker::TxnState::blocked()
{
  if (_g->_blocked_metric != nullptr) {
    ts::Metrics::Counter::increment(_g->_blocked_metric);
  }
  ++_g->_blocked;
}

/* === GroupMapHelper === */
inline size_t
ConnectionTracker::GroupMapHelper::operator()(key_type &key) const
{
  return Group::hash(key);
}

inline bool
ConnectionTracker::GroupMapHelper::operator()(key_type &lhs, key_type &rhs) const
{
  return Group::equal(lhs, rhs);
}
/* === */

namespace swoc
{
BufferWriter &bwformat(BufferWriter &w, bwf::Spec const &spec, ConnectionTracker::MatchType type);
BufferWriter &bwformat(BufferWriter &w, bwf::Spec const &spec, ConnectionTracker::Group::Key const &key);
BufferWriter &bwformat(BufferWriter &w, bwf::Spec const &spec, ConnectionTracker::Group const &g);
} // namespace swoc
