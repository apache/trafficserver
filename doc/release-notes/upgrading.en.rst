.. Licensed to the Apache Software Foundation (ASF) under one
   or more contributor license agreements.  See the NOTICE file
   distributed with this work for additional information
   regarding copyright ownership.  The ASF licenses this file
   to you under the Apache License, Version 2.0 (the
   "License"); you may not use this file except in compliance
   with the License.  You may obtain a copy of the License at

   http://www.apache.org/licenses/LICENSE-2.0

   Unless required by applicable law or agreed to in writing,
   software distributed under the License is distributed on an
   "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
   KIND, either express or implied.  See the License for the
   specific language governing permissions and limitations
   under the License.

.. include:: ../common.defs

.. _upgrading:

Upgrading to ATS v10.2
======================

This section covers changes when upgrading from |TS| v10.1 to v10.2. If you are
upgrading from v9.x, read :ref:`upgrading-to-10x` below as well, since all of
those changes apply too.

TLS Session Resumption
----------------------

Inbound TLS sessions are now bound to the SNI they were issued under and to that
SNI's ``verify_client`` policy from :file:`sni.yaml`, including the trust anchors
the client certificate was verified against. A session ticket or session ID
offered under a different SNI, after the policy for its SNI changed, or after
those trust anchors were replaced, is no longer resumed and completes a full
handshake instead. Replacing the bundle named by
:ts:cv:`proxy.config.ssl.CA.cert.filename` takes effect on the next
:option:`traffic_ctl config reload`, which is also when a replaced bundle begins
to apply to fresh handshakes. Clients that key their session
caches by hostname, which includes browsers and curl, are unaffected. Sessions
issued by a previous release may not resume after the upgrade and complete a
full handshake instead. See :ref:`admin-mtls` for details.

Security Hardening in 10.2.2
----------------------------

10.2.2 carries a further set of security fixes. As in 10.2.1, several of them
refuse traffic or reject configuration that earlier releases accepted, so review
this section before upgrading from any earlier 10.2 release. Where a fix has a CVE
identifier it is noted inline; refer to the security advisory for this release for
severities and affected version ranges.

This section covers only changes with operator-visible effect. The same work
included memory-safety and bounds fixes across the core, the TLS stack and the
plugins -- use-after-free, out-of-bounds access, null dereference and data races
-- which change no behavior a configuration can observe and are not listed
individually.

Changed Defaults
~~~~~~~~~~~~~~~~

* Leaving :ts:cv:`proxy.config.ssl.server.cert_compression.algorithms` or
  :ts:cv:`proxy.config.ssl.client.cert_compression.algorithms` unset or empty now
  turns TLS certificate compression off, as documented (CVE-2026-150580). On
  OpenSSL 3.2 and later it previously stayed on, with every algorithm OpenSSL was
  built with. A deployment that relied on that should list the algorithms it
  wants.

* Log fields whose values are supplied by a peer -- ``cssn``, the client SNI
  (CVE-2026-150530), and the PROXY protocol fields ``ppa`` (CVE-2026-63717),
  ``pptc``, ``pptv`` and ``pptg`` -- are now written with ``hex`` escaping when a
  log format does not set ``escape``, so a control character, ``"``, ``\`` or a
  byte at or above ``0x7f`` appears as ``\xHH``. Set ``escape: none`` on the
  format to keep the previous output. See :ref:`admin-logging-defining-format`.

* In :ts:cv:`proxy.config.http.redirect.actions`, ``0.0.0.0/8`` is now a
  ``loopback`` range, and an IPv4-mapped IPv6 address takes the class of the IPv4
  address it embeds. Both previously took the ``routable`` action, so under the
  default ``routable:follow`` a redirect to either form was followed
  (CVE-2026-150579).

Stricter Request and Response Validation
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

* A request that applies the ``chunked`` transfer coding more than once, including
  across duplicate ``Transfer-Encoding`` field lines, is rejected
  (CVE-2026-150577).

* HTTP/2 and HTTP/3 field names are checked with the same rule the HTTP/1 parser
  applies, so a name containing a colon or another character not valid in a
  field name is rejected. A field value containing a control character is
  rejected, in trailers as well as in headers.

* With :ts:cv:`proxy.config.http2.initial_window_size_in` set below ``65535``,
  |TS| shrinks the HTTP/2 connection receive window by withholding
  ``WINDOW_UPDATE``, and now enforces connection-level flow control while it does.
  A client that sends more ``DATA`` than the window allows is closed with
  ``FLOW_CONTROL_ERROR`` (CVE-2026-150545).

Access Control Corrections
~~~~~~~~~~~~~~~~~~~~~~~~~~

These rules now apply as written. Re-check any configuration that relies on them.

* Method rules in :file:`ip_allow.yaml` and remap ACL filters deny every case
  variant of a denied method, so ``deny`` with ``DELETE`` also denies ``delete``
  (CVE-2026-150582). Allow lists admit only the spelling they name: an
  :file:`ip_allow.yaml` ``allow`` list with ``FETCH`` no longer allows ``fetch``.
  List each spelling your clients send.

* A ``deny`` rule in :file:`ip_allow.yaml` whose ``methods`` list names only
  nonstandard methods, such as ``FETCH``, denies those methods, and a rule that
  denies every method also denies nonstandard methods when it is checked after
  remap, as happens when a remap rule deactivates the ip_allow filter. A
  well-known header or directive name sent as the method, such as ``Date`` or
  ``s-maxage``, is checked against an ``allow`` list as a nonstandard method
  (CVE-2026-150582).

* With ``PLUGIN`` in :ts:cv:`proxy.config.acl.subjects`, remap ACL filtering uses
  the plugin-verified address only when a plugin has set one for the transaction
  (CVE-2026-150543). Otherwise the next listed subject is used, or the peer
  address. A verified address is also cleared at the start of each transaction on
  a keep-alive connection, which affects every reader of it: remap ACLs,
  ``header_rewrite``'s ``PLUGIN`` IP source, the verified-address log field and
  ``TSHttpTxnVerifiedAddrGet()``.

* ``map_with_recv_port`` rules, including the ``http+unix`` and ``https+unix``
  forms, no longer match a request a plugin makes inside |TS| through
  ``TSHttpConnect()``, ``TSHttpConnectPlugin()`` or ``TSFetchUrl()``, such as an
  ESI include (CVE-2026-150583). Those requests use the other mapping rules. See
  :file:`remap.config`.

Connection Reuse and TLS
~~~~~~~~~~~~~~~~~~~~~~~~

* Certificate name verification no longer falls back to the Common Name once the
  certificate presents a ``dNSName`` or ``iPAddress`` subject alternative name,
  per :rfc:`9525` (CVE-2026-150537). Origin certificates that only matched via
  their Common Name are now rejected under ``verify_server_properties`` of
  ``NAME`` or ``ALL``, with a ``not in certificate`` warning in :file:`diags.log`.
  See :file:`sni.yaml`.

* When a ``TS_SSL_CERT_HOOK`` plugin pauses the handshake, the server name's
  ``verify_client_ca_certs`` and session ticket settings from :file:`sni.yaml` are
  applied before the handshake resumes (CVE-2026-150551). For a name served by an
  :file:`ssl_multicert.config` entry other than the default, such a handshake
  previously verified the client certificate against
  :ts:cv:`proxy.config.ssl.CA.cert.filename` instead. A client certificate trusted
  only by that global bundle is now refused, and one issued by the name's own CA
  is now accepted.

Management API
~~~~~~~~~~~~~~

* The JSON-RPC management socket bounds how much one request may carry, a request
  being the whole JSON document sent on the socket and a message being one entry
  of it when that document is a batch. A batch of more than 64 messages is refused
  with ``-32600``, and a request whose ``params`` hold more than 1024 elements in
  total across its messages is refused with ``-32602``. Both refusals name the
  limit in ``error.data``. An element is one array element or object member of a
  message's ``params``, counted once per YAML alias reference, and only messages
  the server accepts for dispatch are counted. A refused request runs none of its
  messages, so a client that sends more than this must split the work across
  requests. The |TS| clients that send a fixed number of elements stay well inside
  the limit: the largest, ``traffic_top``, sends 101 per refresh. The one that
  scales with the deployment is ``traffic_ctl config reset``, which sends one
  element per record whose value differs from its default; on an instance with
  more than 1024 such records it is now refused whole and resets nothing, so reset
  by path there. On the command line the same count is visible as arguments: every
  name given to ``traffic_ctl config get``, ``config describe``, ``metric get`` or
  ``metric describe`` is one element, so 1024 names run and 1025 are refused with
  ``-32602`` having run nothing.

* One JSON-RPC request is answered with at most 10,000 records in total, counted
  across every ``params`` element of every message in it. A request that reaches
  the limit still succeeds: the records collected are returned and an
  ``errorList`` entry with the new code ``2012`` (``RESPONSE_TRUNCATED``) reports
  the list as a partial one. The record lookup commands -- ``config get``,
  ``config match``, ``config describe``, ``metric get``, ``metric match``,
  ``metric describe`` -- exit non-zero on it. The ``rpc`` pass-through commands do
  not: ``rpc file`` and ``rpc invoke`` print the response and exit zero, and
  ``rpc input`` under ``--format json`` prints nothing at all. Clients that read
  ``errorList`` should treat ``2012`` the way they treat ``2011``.

  On a default instance the limit is not reached: one element matching every
  record returns on the order of a thousand. It is reachable on an instance whose
  metric store is large, because the metric store is not bounded the way the
  config store is and a plugin that registers metrics per host or per remap rule
  -- ``remap_stats`` is the in-tree one -- can take it past 10,000. On such an
  instance ``traffic_ctl metric match .`` now returns the first 10,000 metrics and
  exits 2 where it previously returned all of them and exited 0, and a monitoring
  client that ignores ``errorList`` sees a silently short set. Which records a
  truncated answer carries is not specified: the walk stops where it is, so the
  result is a store-walk subset rather than a stable prefix.

* A ``record_name_regex`` lookup caps backtracking steps per record name, scaled
  to the length of that name rather than flat (CVE-2026-150538). An expression
  whose ambiguous groups compose can exceed the budget on short names where it
  previously resolved; the lookup then reports a partial result through
  ``errorList`` rather than silently omitting records, and ``traffic_ctl`` exits
  non-zero. See :ref:`admin_lookup_records`.

* The ``restricted_api`` setting in :file:`jsonrpc.yaml` defaults to ``false``,
  which creates the socket with ``0777`` permissions and lets any local process
  make read-only calls. Earlier documentation stated a default of ``true``, but the
  code default has not changed. Set ``restricted_api: true`` to restrict the
  socket to root and its owner.

Plugins
~~~~~~~

* ``uri_signing`` requires ``alg`` on every configured key, and a configuration
  carrying a key without one fails to load. The plugin documentation already
  listed ``alg`` as required. A token is verified only against a key whose ``alg``
  matches the token's own, and its ``iss`` must name the issuer that key is
  configured under. A token signed with any other algorithm is rejected
  (CVE-2026-150535).

* ``esi`` no longer expands request headers through ``$(HTTP_HEADER{...})`` unless
  they are listed in the handler configuration with ``allowlistHeader``
  (CVE-2026-150546). An ESI document that inserted request header values will
  expand them to nothing until those headers are allowlisted. There is no
  wildcard, and ``Cookie`` cannot be allowlisted this way. See
  :doc:`../admin-guide/plugins/esi.en`.

* ``authproxy`` authorizes internal requests made by other plugins, such as ESI
  includes or ``background_fetch``, like any other request; only its own
  authorization requests are exempt (CVE-2026-150525). It also removes every
  client request header matching ``--forward-header-prefix``, duplicates included,
  before adding the headers from the authorization response (CVE-2026-150526). See
  :ref:`admin-plugins-authproxy`.

* ``regex_remap`` refuses, with ``403``, a substituted URL whose authority
  contains more ``@`` characters than the rule itself writes there, and a rule
  that places a substitution before an ``@`` in the authority fails to load
  (CVE-2026-150578). Refusals are counted by the new
  ``plugin.regex_remap.userinfo_refused`` metric. Write a ``/`` between the
  authority and a substitution, as in ``http://backend:8080/$1``. See
  :ref:`admin-plugins-regex-remap`.

* ``cachekey`` percent-encodes the host in the default prefix and in the
  ``--canonical-prefix`` input to ``--capture-prefix``, and, with
  ``--canonical-prefix``, the strings captured by ``--capture-prefix-uri``
  (CVE-2026-150527). Cache keys change for hosts containing an escaped character,
  such as an IPv6 literal (``[`` and ``]``), ``%`` or ``~``, and for
  ``--capture-prefix-uri`` captures containing one, so those objects are fetched
  again after the upgrade. Ordinary DNS names and IPv4 addresses keep their keys.
  A ``cachekey`` replacement string ending in a bare ``$`` now fails to compile.

* ``rate_limit`` checks the IP reputation sizing: ``buckets`` must be ``1`` to
  ``31`` and a non-zero ``size`` must be at least ``buckets - 1`` and at most
  ``30``. Any other combination fails the configuration load. A ``size`` of ``0``
  still disables IP reputation (CVE-2026-150550). See
  :ref:`admin-plugins-rate-limit`.

* ``webp_transform`` does not cache a response it passes through in the original
  format. It is still served to the requesting client, with the correct
  ``Content-Type``.

* ``stale_response`` removes client-supplied ``X-CCExtensions-Intercept`` headers
  from the requests it issues to refresh a stale object, and accepts the header
  only in the eight hexadecimal digit form the plugin itself sends
  (CVE-2026-150549).

* ``lua``'s ``ts.fetch()`` derives a ``Host`` header only from a URL that has
  ``://``, and ends the host at the first ``/``, ``?`` or ``#`` (CVE-2026-150522).
  A URL without an authority no longer adds an empty ``Host``.

* ``txn_box`` no longer stops |TS| when a directive throws, for example when a
  string interpolates a duplicated header field. The error is logged and only the
  affected transaction fails. A duplicated field interpolated into a string is
  rendered with its values joined by a comma and a space.

Plugin API
~~~~~~~~~~

* ``TSMimeHdrFieldNext()`` called on a field that has been destroyed returns the
  field that followed it, so a loop can destroy the current field and continue. It
  previously skipped that field (CVE-2026-150581).

* In the ``wasm`` plugin the ``upstream.*`` TLS properties describe the connection
  to the parent or origin. They previously described the client connection.
  Likewise, in Cripts ``cripts::Server::Connection`` refers to the transaction's
  server connection, and has no connection on a cache hit or before |TS| has
  connected, for example in ``do_remap()``.

Security Hardening
------------------

A series of security fixes changed defaults and tightened validation. Many of
them refuse traffic, or reject configuration, that earlier releases accepted, so
review this section before upgrading. Where a fix has a published CVE identifier
it is noted inline; refer to the security advisory for this release for the full
set of identifiers, severities and affected version ranges.

This section covers only changes with operator-visible effect. The same work
included a larger number of memory-safety and bounds fixes -- use-after-free,
out-of-bounds access, integer overflow and stack-allocation fixes across the
core, the protocol stacks and the plugins -- which change no behavior a
configuration can observe and are not listed individually.

Changed Defaults
~~~~~~~~~~~~~~~~

* :file:`ip_allow.yaml` now ships outbound rules that deny ``CONNECT`` tunnels to
  unspecified, loopback, private, link-local and IPv4-mapped IPv6 destination
  addresses. If a deployment intentionally proxies ``CONNECT`` to one of those
  ranges, add a more specific ``apply: out`` allow rule *before* the deny rule:
  the first matching range determines the outcome.

* :ts:cv:`proxy.config.http2.default_buffer_water_mark` now defaults to ``32768``
  instead of ``-1``, and its accepted range is now ``1024`` to ``4294967295``. A
  configuration that explicitly set this to ``-1``, or to any value below
  ``1024``, is no longer valid and must be updated or removed.

* The ``tsmemcache`` plugin now binds only to the loopback address by default. It
  previously bound the wildcard address, which exposed the |TS| cache to every
  host able to reach the port. To bind a specific address, pass it as the second
  plugin argument, and read the security notes in
  :doc:`../admin-guide/plugins/memcache.en` first.

* Two settings that were previously accepted unchecked are now range checked, so a
  configuration carrying an out-of-range value fails to load rather than being
  silently clamped or overflowing. Their defaults are unchanged.
  :ts:cv:`proxy.config.http.header_field_max_size` accepts ``0`` to ``65535``, and
  :ts:cv:`proxy.config.hostdb.round_robin_max_count` accepts ``1`` to ``1024``.

Stricter Request and Response Validation
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Each of the following refuses a message earlier releases would have processed.
The common theme is framing that can be read two ways.

* A ``HEAD`` request carrying ``Content-Length`` or ``Transfer-Encoding`` is
  rejected. Set :ts:cv:`proxy.config.http.reject_head_with_content` to ``0`` to
  restore the previous behavior.

* A ``Transfer-Encoding`` whose final coding is not ``chunked`` is rejected, as is
  any ``Transfer-Encoding`` appearing in HTTP/2 or HTTP/3 request headers, where
  the field has no meaning.

* Chunked parsing is stricter in two further ways: a bare ``LF`` terminating a
  chunked trailer is rejected under strict parsing, and a chunk extension
  quoted-string value containing ``CR`` or ``LF`` is rejected (CVE-2026-24033).

* A header field longer than the 16-bit field-length limit is rejected rather
  than silently truncated to its low 16 bits. A ``Host`` header longer than its
  buffer is likewise bounded rather than overrunning it (CVE-2026-33930).

* A response that cannot be parsed is refused whatever status it claims. Earlier
  releases relayed a ``302`` carrying a ``Location`` header even when parsing its
  header block failed; that exemption keyed only off the status code and never
  accounted for why the parse failed. The responses a broken origin actually
  depends on resolve as a completed parse and are unaffected.

* A URL whose port is outside the 16-bit range is rejected, and response status
  code parsing is bounded rather than allowed to overflow. An IPv6 literal with an
  out-of-range hextet is rejected where it was previously accepted, which can
  affect a configuration file carrying a malformed address.

* Body preclusion for ``CONNECT`` now applies only to successful responses, so an
  error response to a ``CONNECT`` is framed by its own headers.

* HTTP/2 and HTTP/3 header decoding enforces a per-field size limit, rejects
  oversized HPACK indexes and rejects integers that overflow during XPACK
  decoding. ``CONTINUATION`` accumulation that would overflow the header block
  length is rejected. Outstanding HTTP/2 ``SETTINGS`` frames are bounded, and an
  unnecessary ``SETTINGS`` frame closes the connection.

* HTTP/2 ``Content-Length`` is compared against the payload length at full width,
  so a mismatch cannot be hidden by truncation.

* HTTP/2 origin trailers are no longer forwarded to HTTP/1 clients, which cannot
  frame them.

Headers Now Removed
~~~~~~~~~~~~~~~~~~~

* Client-supplied headers whose name begins with ``@`` are stripped before any
  plugin hook runs, in both directions (CVE-2026-33267). ``@`` headers are |TS|
  internal, and
  accepting one from a client let a request set state a plugin would read as
  |TS|'s own. A plugin that relied on reading a client-supplied ``@`` header will
  no longer see it. The log line reporting a strip is throttled, so a client
  sending them in volume does not flood the diagnostics.

* Headers named in the ``Connection`` field are removed per RFC 9110 section
  7.6.1, rather than being forwarded to the next hop.

Proxy Protocol
~~~~~~~~~~~~~~

* A PROXY v1 header whose port is out of range is rejected.

* A PROXY header carrying no addresses is handled rather than assumed to carry
  them, including on TLS connections.

Access Control Corrections
~~~~~~~~~~~~~~~~~~~~~~~~~~

These rules now apply as written. Re-check any configuration that relies on them.

* Nonstandard method matching in remap ACL filtering applies as written.

* The client SNI action test in ``SNI_IpAllow`` applies as written.

* Loop detection is retained on outbound-transparent ports.

Connection Reuse and TLS
~~~~~~~~~~~~~~~~~~~~~~~~

* An inbound TLS session is bound to the SNI and ``verify_client`` policy that
  issued it, so a session offered outside that scope completes a full handshake
  instead of resuming. See `TLS Session Resumption`_ above. This supersedes the
  narrower check that rejected a resumed session presenting no client certificate
  where the matching :file:`sni.yaml` entry required one; that check is retained
  as a last line of defense and is normally unreachable.

* Reusing a pooled outbound session requires that its client certificate match
  the one the current transaction would present, so a transaction cannot inherit
  another's authenticated identity. HTTP/2 origin certificates are likewise
  verified on session reuse.

* A server session is not returned to the pool while unread bytes remain on it,
  so a later request cannot be answered from another transaction's leftover
  response data. Related to this, an origin connection owed an unsent request
  body is closed rather than pooled, including under ``Expect: 100-continue``
  (CVE-2025-31699), and the unread body of an ``Expect: 100-continue`` ``POST``
  is no longer forwarded as a new request (CVE-2025-55702).

* The outbound ``server_name`` SNI policy is validated before use, and the bytes
  it names are owned across a configuration reload rather than referenced into a
  freed configuration.

Origin Selection
~~~~~~~~~~~~~~~~

* ``parent.config`` retries are capped at one per window, so a parent that is
  failing cannot be retried repeatedly within the same window.

Plugins
~~~~~~~

* ``origin_server_auth`` strips client-supplied ``x-amz-`` request headers that
  fall outside the scope its signature covers, rather than forwarding headers the
  signature does not authenticate.

* ``magick`` requires a signing key and allowlists the ``convert`` operators it
  will run. An existing configuration without a signing key will not load.

* ``esi`` bounds nested ESI comments and request length, and validates
  ``esi:include`` URLs before fetching them.

* ``certifier`` rejects SNI names that are unsafe to use as a filename, rather
  than deriving a path from them.

* Several plugins now bound input they previously accepted without limit, so an
  input larger than the bound is refused instead of being processed:
  ``webp_transform`` bounds both the buffered body and the ImageMagick decode,
  ``stale_response`` caps its buffering, ``xdebug`` caps the ``X-Remap`` header to
  the buffer content, ``multiplexer`` rejects oversized chunks, and ``url_sig``
  requires the delimiter in its ``C=`` parameter.

* ``combo_handler`` rejects an empty ``Content-Type`` when an allowlist is
  configured; ``compress`` stops the transform after a ``deflate()`` error rather
  than continuing; ``prefetch`` constrains relative paths; ``rate_limit`` no
  longer allows the queue to be bypassed.

* Cripts: ``Client::Connection::IP()`` returns the PROXY protocol source on a port with ``pp-clnt``.

* Regex rules that drive a security or routing decision can be required to match
  the whole subject. This is off by default. See
  :ts:cv:`proxy.config.regex.anchor_policy_rules` and
  :ref:`admin-regex-best-practices` for the call sites it covers, the config-load
  report that names each pattern it would change, and the rewrites that preserve
  behavior. ``regex_map`` in :file:`remap.config` and ``fqdn`` in
  :file:`sni.yaml` already require a whole-subject match and are unaffected by
  the setting (CVE-2026-22068).

Changes in 10.2.1
-----------------

These are the behavior changes in 10.2.1 that are not security hardening. The
security-related ones, including the new ``reject_head_with_content`` default, are
under `Security Hardening`_ and `TLS Session Resumption`_ above.

* JA4 fingerprints change. ``ja4_fingerprint`` and ``jax_fingerprint`` now hash
  the client's signature algorithms into the last section of the fingerprint, as
  the JA4 specification requires, hex-encode ALPN bytes that are not
  alphanumeric, and report the correct version code for SSL 2.0. The last section
  of almost every fingerprint differs from 10.2.0, so stored fingerprints, and
  any allow or deny rules built from them, must be regenerated.

* ``compress`` sends a weak ``ETag`` (``W/"abc"``) for a compressed response and
  adds ``Vary`` to cached client responses. A client holding a compressed copy can
  still revalidate with ``If-None-Match``, but ``If-Match`` and ``If-Range``
  compare strongly and no longer match it. See :ref:`admin-plugins-compress`.

* TLS session ticket keys follow the global ticket key configuration for every
  certificate context, and for a ``dest_ip`` certificate they are derived from
  that certificate, so a ticket issued for one certificate is not accepted for
  another. Tickets issued by 10.2.0 may not resume after the upgrade and
  complete a full handshake. A context whose keys cannot be bound to a
  certificate neither issues nor accepts tickets, counted by
  :ts:stat:`proxy.process.ssl.total_tickets_no_certificate`.

* With :ts:cv:`proxy.config.http.allow_half_open` set to ``0``, a client that
  aborts before the origin has sent its response header again tears down the
  origin connection. Since 10.1 it was held open until the response arrived.

* When :ts:cv:`proxy.config.http.cache.try_compat_key_read` is enabled, a
  legacy object is revalidated without conditional headers so the full response
  is stored under the current key, and invalidations are sent to both keys. Plan
  for the extra origin transfer on first revalidation.

* :program:`hrw4u` exits ``1`` when any input fails to compile, where it
  previously exited ``0``. Build scripts that ignored the status will now fail.
  Its sandbox policy also applies to more spellings than before, so a
  configuration that passed with a deny list on 10.2.0 may now be rejected.

* ``ts::Metrics`` no longer has an iterator; see the API note later in this
  section.

* New configuration: :ts:cv:`proxy.config.http.per_server.connection.metric_aggregate`
  and :ts:cv:`proxy.config.http.per_server.connection.metric_prefix`, alongside
  the documented
  :ts:cv:`proxy.config.http.per_server.connection.metric_enabled`. With
  ``metric_enabled`` set and ``metric_aggregate`` at its default of ``0``, behavior
  is unchanged; values ``2`` and ``3`` stop publishing the per group metrics for
  match type ``both``.

Changes in 10.2.2
-----------------

These are the behavior changes in 10.2.2 that are not security hardening. The
security-related ones are under `Security Hardening in 10.2.2`_ above.

The :ref:`admin-plugins-stats-over-http` plugin prints gauge values as signed
integers in its JSON, CSV and Prometheus output. Earlier versions printed a
negative gauge as an unsigned value, for example ``18446744073709551574`` for
``-42``, or ``9223372036854775767`` with ``--wrap-counters``. The
``--wrap-counters`` option now applies only to counters.

Two changes affect the Prometheus version 0.0.4 output of the plugin:

* When two metric names map to the same Prometheus name, the plugin writes
  them as one family: one ``# HELP`` and ``# TYPE`` block, then all of their
  samples. Earlier versions wrote a separate block for each metric.
* The plugin writes sample lines that are longer than 255 bytes. Earlier
  versions left out such a sample, but wrote its ``# HELP`` and ``# TYPE``
  lines.

The plugin renders the statistics on a task thread. Each request waits for a
render that starts after the request arrives. The ``--max-age-ms`` option lets
a render also answer the requests that arrive up to that many milliseconds
after it starts; the default is ``0`` for the global plugin and ``1000`` for a
remap rule. When requests wait and no render finishes for ten seconds, the
requests get a ``503`` response. The ``--wait-timeout-ms`` option sets this
time.

The plugin creates metrics of its own, such as
``plugin.stats_over_http.requests`` and ``plugin.stats_over_http.renders``, so
its output has more metrics than before, in each format.

On OpenSSL builds, ``TSClientHello::get_extension_types()`` now lists every
extension type in the ClientHello, including GREASE values and types OpenSSL
does not recognize, matching its behavior on BoringSSL. Previously it omitted
those extensions on OpenSSL. As a result, ClientHello fingerprints computed
from this list on OpenSSL, such as the JA3 and JA4 values from
``jax_fingerprint`` and ``ja4_fingerprint``, change for clients that send
extensions OpenSSL does not recognize, for example Chrome's ALPS extension.
GREASE values alone do not change these fingerprints, since they are dropped
when the fingerprints are computed. ``ja3_fingerprint`` reads OpenSSL's list
directly, so its output does not change, and on OpenSSL its JA3 can now differ
from the JA3 that ``jax_fingerprint`` logs for the same client.

Incompatible Changes
--------------------

The following change alters existing behavior. It is included deliberately, as
a bug fix: the previous behavior did not match the documented intent of the
settings involved.

* Origin connect retries now honor HostDB state

  |TS| has three settings that bound how many times a failed origin connection
  is retried. Prior to this release none of them were applied according to the
  actual state of the origin, so the configured limits did not take effect as
  documented. The retry limit is now selected by the ``HostDBInfo`` state of the
  server being contacted:

  - ``UP`` uses :ts:cv:`proxy.config.http.connect_attempts_max_retries`
  - ``SUSPECT`` uses
    :ts:cv:`proxy.config.http.connect_attempts_max_retries_suspect_server`
  - ``DOWN`` gets no retries

  This is an intentional incompatibility. Deployments that relied on the
  previous behavior will see a different number of origin connect attempts
  after upgrading, most visibly toward origins HostDB considers ``DOWN``, which
  are no longer retried at all. Review these three settings before upgrading.

Changes to Features
-------------------

* :ts:cv:`proxy.config.http.cache.ignore_accept_encoding_mismatch` now honors
  ``Vary: Accept-Encoding`` at its documented default of ``2``. Previously any
  non-zero value was treated as "ignore the mismatch", so the default did not
  behave as documented. Deployments that depended on the old behavior should
  set the value to ``1`` explicitly.

* Replaced configurations are now destroyed on an ``ET_TASK`` thread instead of
  a network thread. This is transparent, but it moves config teardown work off
  the event loop.

Removed Features
----------------

* The ``-k`` / ``--clear_hostdb`` command line flag and the
  ``PROXY_CLEAR_HOSTDB`` environment variable have been removed from
  :program:`traffic_server`. The ``clear_hostdb`` command is still available
  via ``traffic_server -C clear_hostdb``.

* OpenSSL ENGINE support has been removed. It was unintentionally disabled in
  v10.0 and the API is gone in recent OpenSSL releases. The
  :ts:cv:`proxy.config.ssl.engine.conf_file` record still exists but has no
  effect.

Configuration Changes
---------------------

The following :file:`records.yaml` changes have been made in v10.2:

- :ts:cv:`proxy.config.http.connect_attempts_max_retries_down_server` is
  deprecated in favor of
  :ts:cv:`proxy.config.http.connect_attempts_max_retries_suspect_server`. When
  only the deprecated record is set its value is mirrored forward and a warning
  is logged; when both are set, the new record wins.
- :ts:cv:`proxy.config.http.connect.down.policy` accepts a new value ``3``,
  which counts inactive connections as failures.
- :ts:cv:`proxy.config.ssl.max_record_size` now accepts the documented value
  ``-1`` to enable dynamic TLS record sizing. This was previously rejected by
  records validation.
- :ts:cv:`proxy.config.ssl.client.CA.cert.filename` is now overridable.
- ``negative_caching_list`` and ``negative_revalidating_list`` are now
  overridable.
- :ts:cv:`proxy.config.http.cache.targeted_cache_control_headers` has been
  added to support RFC 9213 targeted cache control. It defaults to an empty
  string, so the feature is off unless configured.

See :ref:`whats_new` for the full list of settings added in this release.

JSONRPC now refuses writes to records marked ``RECA_READ_ONLY`` or
``RECA_NO_ACCESS``. Tooling that previously attempted such writes will now
receive an error rather than silently having no effect.

Plugins
-------

* ``redo_cache_lookup`` has been moved out of the experimental plugins and into
  the examples. It is no longer built or installed.

* ``header_rewrite`` now rejects an invalid ``run-plugin`` directive at
  configuration load time rather than at runtime. A configuration that was
  previously accepted and failed later will now fail to load.

``ts::Metrics``, in the installed ``tsutil/Metrics.h``, no longer has an
iterator. ``Metrics::iterator``, ``begin()``, ``end()`` and ``find()`` are
removed, and enumeration is now ``Metrics::for_each(func)``, which invokes
``func(name, type, value)`` for each metric:

.. code-block:: cpp

    ts::Metrics::instance().for_each([](std::string_view name, ts::Metrics::MetricType type, int64_t value) {
      // ...
    });

Handing out a position let a caller name a slot the store was free to change
underneath them, which is what the iterator could not be made safe against.
Reaching a single metric by name is ``lookup()``.

``Metrics::Storage::createSpan()`` and ``Metrics::rename()`` are also removed.
Spans handed out unnamed slots that only ``rename()`` could name, and
``rename()`` mutated a name that the lock free readers hand out views of.

Build
-----

The Python tooling used by the test suite has migrated from Pipenv to ``uv``.
Developers running autests will need ``uv`` available; this does not affect
runtime deployments.


.. _upgrading-to-10x:

Upgrading to ATS v10.x
======================

.. toctree::

Feature Changes
---------------

Removed and Deprecated Features
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
The following features, configurations and plugins are either removed or deprecated in this
version of ATS. Deprecated features should be avoided, with the expectation that they will be
removed in the next major release of ATS.

* Removed Features
  * HostDB no longer supports persistent storage for DNS resolution
  * Removed support for the MMH crypto hash function
  * Removed the built-in stats and cache inspector pages that were previously accessible via the |TS| HTTP interface

  * Traffic Manager is no longer part of |TS|. Administrative tools now interact with |TS| directly by using the :ref:`jsonrpc-node`.

    * traffic_ctl ``server``

      As a part of the above feature removal the ``backtrace``, ``restart``, ``start``, ``status`` options are no longer available in this |TS| version.

* Deprecated Features

  * Next Protocol Negotiation (NPN) support has been deprecated from ATS and will be removed in the next major release.

* Removed Libraries

  * mgmt_c - Client library for traffic_manager

Changes to Features
~~~~~~~~~~~~~~~~~~~
The following features have been changed in this version of ATS.

* Remap ACLs

   Changed in-line ACLs to match before activated ACL rules.
   For details refer to: https://github.com/apache/trafficserver/pull/11033 and :ref:`acl-filters`.

* Administrative API (RPC)

  Moved away from the binary serialization mechanism used to comunicate between |TS| and the tools to a JSON-RPC text based protocol. Underlying
  Unix Domain Socket protocol remains the same. Check :ref:`jsonrpc-protocol` for more details.

* Other changes

  * It is now a fatal error when ATS cannot bind or listen to a configured port
  * Propagate socket options specified in :ts:cv:`proxy.config.net.sock_option_flag_in` to newly accepted connections
  * HostDB internals were restructured, this should (externally) be backwards compatible.
    In any case you can check :ref:`developer-doc-hostdb` for more details.

API Changes
-----------
The following APIs have changed, either in semantics, interfaces, or both.

* Changed TS API

  * TSHttpTxnAborted
  * TSMimeHdrPrint
  * Enum values for hooks and events have been changed (ABI incompatible change)
  * TSSslSecretGet

* New TS API

  * TSContScheduleOnEntirePool
  * TSContScheduleEveryOnEntirePool

* Removed TS API

  * TSContSchedule
  * TSHttpSsnArgSet
  * TSHttpSsnArgGet
  * TSHttpSsnArgIndexReserve
  * TSHttpSsnArgIndexNameLookup
  * TSHttpSsnArgIndexLookup
  * TSHttpTxnArgSet
  * TSHttpTxnArgGet
  * TSHttpTxnArgIndexReserve
  * TSHttpTxnArgIndexNameLookup
  * TSHttpTxnArgIndexLookup
  * TSHttpTxnClientPacketTosSet
  * TSHttpTxnServerPacketTosSet
  * TSMgmtConfigIntSet
  * TSUrlHttpParamsGet
  * TSUrlHttpParamsSet
  * TSVConnArgSet
  * TSVConnArgGet
  * TSVConnArgIndexReserve
  * TSVConnArgIndexNameLookup
  * TSVConnArgIndexLookup
  * TSRecordType::TS_RECORDTYPE_CLUSTER
  * TSRecordType::TS_RECORDTYPE_LOCAL

* Removed INK UDP API

  * INKUDPBind
  * INKUDPSendTo
  * INKUDPRecvFrom
  * INKUDPConnFdGet
  * INKUDPPacketCreate
  * INKUDPPacketBufferBlockGet
  * INKUDPPacketFromAddressGet
  * INKUDPPacketFromPortGet
  * INKUDPPacketConnGet
  * INKUDPPacketDestroy
  * INKUDPPacketGet


Cache
-----
The cache in this releases of ATS is compatible with previous versions of ATS. You would not expect
to lose your cache, or have to reinitialize the cache when upgrading.

Configuration Changes
---------------------
The following incompatible changes to the configurations have been made in this version of ATS.

The ``records.config`` file has been renamed to :file:`records.yaml` and now it is structured in YAML format.
Check :ref:`rec-config-to-yaml` and :file:`records.yaml`  for more details.

The following :file:`records.yaml` changes have been made:

- The records.yaml entry ``proxy.config.http.down_server.abort_threshold`` has been removed.
- The records.yaml entry ``proxy.config.http.connect_attempts_max_retries_dead_server`` has been renamed to :ts:cv:`proxy.config.http.connect_attempts_max_retries_down_server`.
- The records.yaml entry ``proxy.config.http.connect_attempts_max_retries_down_server`` is now deprecated in favor of
  :ts:cv:`proxy.config.http.connect_attempts_max_retries_suspect_server`. The new name aligns with the
  ``HostDBInfo::State::SUSPECT`` state it actually applies to (a recovering origin allowed a limited probe budget after
  :ts:cv:`proxy.config.http.down_server.cache_time` elapses). When only the deprecated record is set, its value is mirrored
  forward to the new record and a warning is logged. When both are set, the new record wins.
- The entry ``proxy.config.http.connect.dead.policy`` has been renamed to :ts:cv:`proxy.config.http.connect.down.policy`.
- The records.yaml entry ``proxy.config.http.parent_proxy.connect_attempts_timeout`` and
  ``proxy.config.http.post_connect_attempts_timeout`` have been removed. Instead use
  :ts:cv:`proxy.config.http.connect_attempts_timeout` to control all connection to origin timeouts.
- The per server origin connection feature had a few configurations that were not used removed.
  ``proxy.config.http.per_server.connection.queue_size`` and ``proxy.config.http.per_server.connection.queue_delay``
  have been removed.
- The default value for records.yaml entry ``proxy.config.ssl.client.verify.server.policy`` has been changed
  from ``PERMISSIVE`` to ``STRICT``.
- All ``proxy.config.ssl.TLSv*`` and ``proxy.config.ssl.client.TLSv*`` have been deprecated. Use
  ``proxy.config.ssl.server.version.min/max`` and ``proxy.config.ssl.client.version.min/max`` instead.
- The records.yaml entry ``proxy.config.http.keepalive_internal_vc`` has been removed.  This entry
  was previously undocumented.
- The default values for :ts:cv:`proxy.config.http.request_header_max_size`, :ts:cv:`proxy.config.http.response_header_max_size`, and
  :ts:cv:`proxy.config.http.header_field_max_size` have been changed to 32KB.
- The records.yaml entry :ts:cv:`proxy.config.http.server_ports` now also accepts the
  ``allow-plain`` option
- The records.yaml entry :ts:cv:`proxy.config.http.cache.max_open_write_retry_timeout` has been added to specify a timeout for starting a write to cache
- The records.yaml entry :ts:cv:`proxy.config.net.per_client.max_connections_in` has
  been added to limit the number of connections from a client IP. This works the
  same as :ts:cv:`proxy.config.http.per_server.connection.max`
- The records.yaml entry :ts:cv:`proxy.config.http.no_dns_just_forward_to_parent` is
  not overridable
- The records.yaml entry ``proxy.config.output.logfile`` has been renamed to :ts:cv:`proxy.config.output.logfile.name`.
- The records.yaml entry ``proxy.config.exec_thread.autoconfig`` has been renamed to :ts:cv:`proxy.config.exec_thread.autoconfig.enabled`.
- The records.yaml entry ``proxy.config.tunnel.prewarm`` has been renamed to :ts:cv:`proxy.config.tunnel.prewarm.enabled`.
- The records.yaml entry ``proxy.config.ssl.origin_session_cache`` has been renamed to :ts:cv:`proxy.config.ssl.origin_session_cache.enabled`.
- The records.yaml entry ``proxy.config.ssl.session_cache`` has been renamed to :ts:cv:`proxy.config.ssl.session_cache.mode`.
- The records.yaml entry ``proxy.config.ssl.TLSv1_3`` has been renamed to :ts:cv:`proxy.config.ssl.TLSv1_3.enabled`.
- The records.yaml entry ``proxy.config.ssl.client.TLSv1_3`` has been renamed to :ts:cv:`proxy.config.ssl.client.TLSv1_3.enabled`.
- The records.yaml entry :ts:cv:`proxy.config.allocator.iobuf_chunk_sizes` has been added
  to enable more control of iobuffer allocation.
- The records.yaml entry :ts:cv:`proxy.config.allocator.hugepages` will enable
  allocating iobuffers and cache volumes from hugepages if configured in the
  system.
- The records.yaml entry ``proxy.config.plugin.compiler_path`` has been added to specify an optional compiler tool path for compiling plugins.
- The default value of :ts:cv:`proxy.config.http.server_session_sharing.match` is unchanged at
  ``both``, but ``both`` now selects ``cert`` in addition to ``ip`` and ``host``.  A pooled
  outbound TLS session is only reused for a transaction that would present the same client
  certificate, because the origin authorizes the connection on the certificate sent during the
  handshake and reuse performs no second handshake.  Deployments that override
  :ts:cv:`proxy.config.ssl.client.cert.filename` per remap rule or from a plugin will see
  outbound sessions pool per certificate, and so more outbound handshakes.  Set ``ip,host``
  explicitly to select what ``both`` selected before.

The following changes have been made to the :file:`sni.yaml` file:

- ``disable_h2`` has been removed. Use ``http2`` with :code:`off` instead.
- The ``ip_allow`` key can now take a reference to a file containing the ip allow rules
- ``valid_tls_versions_in`` has been deprecated. Use ``valid_tls_version_min_in`` and ``valid_tls_version_max_in`` instead.
- Simplify wildcard support and matching order of the ``fqdn`` field

  * Allow single left-most ``*``
  * Do NOT support regex
  * Allow ``$1`` (capturing) support in the ``tunnel_route`` field
  * Matching depends on the order of entries (like :file:`remap.config`)

Plugins
-------

Deprecated Plugins
~~~~~~~~~~~~~~~~~~
The following plugins have been deprecated.

  * healthchecks - please use the statichit plugin instead
  * icap

Removed Plugins
~~~~~~~~~~~~~~~
The following plugins have been removed from the ATS source code in this version of ATS:

  * mysql_remap - Dynamic remapping of URLs using data from a MySQL database.
  * acme
  * cache_key_genid
  * fast_cgi

Changes to Features
~~~~~~~~~~~~~~~~~~~
The following plugins have been changed in this version of ATS.

* regex_remap - matrix-parameters parameter has been removed. The string that follows a semicolon is now included in path.
* header_rewrite - MATRIX part specifier has been removed. The string that follows a semicolon is now included in PATH part.
* maxmind_acl - The regex part in its configuration takes the entire URL of a request, not just the path.
* rate_limit - Few changes were made on this plugin:

  * A ``YAML`` based configuration, reloadable even as global plugin.
  * SNI aliases
  * The IP reputation objects are now shareable for many SNIs.

  for more details, please check :ref:`admin-plugins-rate-limit`.

Lua Plugin
~~~~~~~~~~
* The following Http config constants have been renamed:

TS_LUA_CONFIG_HTTP_CONNECT_ATTEMPTS_MAX_RETRIES_DEAD_SERVER has been renamed to TS_LUA_CONFIG_HTTP_CONNECT_ATTEMPTS_MAX_RETRIES_DOWN_SERVER.

TS_LUA_CONFIG_HTTP_CONNECT_DEAD_POLICY has been renamed to TS_LUA_CONFIG_HTTP_CONNECT_DOWN_POLICY.

* The following functions have been removed:

  * ts.http.client_packet_tos_set
  * ts.http.server_packet_tos_set
  * ts.client_request.get_uri_params
  * ts.client_request.set_uri_params
  * ts.server_request.get_uri_params
  * ts.server_request.set_uri_params


Metrics
-------

- The HTTP connection metric proxy.process.http.dead_server.no_requests has been renamed to proxy.process.http.down_server.no_requests.
- The network metric ``proxy.process.net.calls_to_readfromnet_afterpoll`` has been removed
- The network metric ``proxy.process.net.calls_to_writetonet_afterpoll`` has been removed
- New cache metrics ``proxy.process.cache.stripes`` and
  ``proxy.process.cache.volume_X.stripes`` that counts cache stripes
- All metric names that ended in ``_stat`` have had that suffix dropped and no
  longer end with ``_stat``
- The metric ``proxy.node.cache.contents.num_doc`` was removed
- The metric ``proxy.node.config.reconfigure_required`` was renamed to
  ``proxy.process.proxy.reconfigure_required``
- The metric ``proxy.node.config.reconfigure_time`` was renamed to
  ``proxy.process.proxy.reconfigure_time``
- The metric ``proxy.node.config.restart_required.proxy`` was renamed to
  ``proxy.process.proxy.restart_required``
- The metric ``proxy.node.restarts.proxy.cache_ready_time`` was renamed to
  ``proxy.process.proxy.cache_ready_time``
- The metric ``proxy.node.restarts.proxy.stop_time`` was renamed to
  ``proxy.process.proxy.start_time``
- The following traffic_manager metrics have been removed:
  - proxy.node.hostname_FQ
  - proxy.node.hostname
  - proxy.node.proxy_running
  - proxy.node.restarts.proxy.restart_count
  - proxy.node.restarts.proxy.start_time
  - proxy.node.http.parent_proxy_total_response_bytes


Logging
-------

The ``cqtx`` log field has been removed, but can be replaced by ``cqhm pqu cqpv``.

The ``cqhv`` log field has been removed.

The ``cpu``, ``cquc``, ``cqup``, and ``cqus`` log fields have new names, ``pqu``, ``pquc``, ``pqup``, and ``pqus``. The old names have been deprecated.

The ``chi`` log field now represents the IP address of the previous hop if :ref:`Proxy Protocol <proxy-protocol>` is used.
