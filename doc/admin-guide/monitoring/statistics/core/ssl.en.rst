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

.. include:: ../../../../common.defs

.. _admin-stats-core-ssl:

SSL/TLS
*******

.. ts:stat:: global proxy.process.ssl.origin_server_bad_cert integer
   :type: counter

   Indicates the number of certificates presented by origin servers which
   contained invalid information, since statistics collection began.

.. ts:stat:: global proxy.process.ssl.origin_server_cert_verify_failed integer
   :type: counter

   The number of origin server SSL certificates presented which failed
   verification, since statistics collection began.

.. ts:stat:: global proxy.process.ssl.origin_server_decryption_failed integer
   :type: counter

   The number of SSL connections to origin servers which returned data that
   could not be properly decrypted, since statistics collection began.

.. ts:stat:: global proxy.process.ssl.origin_server_expired_cert integer
   :type: counter

   The number of SSL connections to origin servers for which expired origin
   certificates were presented, since statistics collection began.

.. ts:stat:: global proxy.process.ssl.origin_server_other_errors integer
   :type: counter

   The number of SSL connections to origin servers which encountered otherwise
   uncategorized errors, since statistics collection began.

.. ts:stat:: global proxy.process.ssl.origin_server_revoked_cert integer
   :type: counter

   The number of SSL connections to origin servers during which a revoked
   certificate was presented by the origin, since statistics collection began.

.. ts:stat:: global proxy.process.ssl.origin_server_unknown_ca integer
   :type: counter

   The number of SSL connections to origin servers during which the origin
   presented a certificate signed by an unrecognized Certificate Authority,
   since statistics collection began.

.. ts:stat:: global proxy.process.ssl.origin_server_unknown_cert integer
   :type: counter

.. ts:stat:: global proxy.process.ssl.origin_server_wrong_version integer
   :type: counter

   The number of SSL connections to origin servers which were terminated due to
   unsupported SSL/TLS protocol versions, since statistics collection began.

.. ts:stat:: global proxy.process.ssl.client_hello_raw_parse_failure integer
   :type: counter

   The number of inbound TLS handshakes whose raw ClientHello extensions could
   not be parsed, since statistics collection began. Only OpenSSL builds parse
   the raw ClientHello. OpenSSL rejects such malformed ClientHellos too, most of
   them before any plugin sees the ClientHello, so these handshakes do not
   complete and this counter does not indicate missing fingerprints. If a plugin
   does see one, ``TSClientHello::get_extension_types()`` falls back to the
   extensions OpenSSL recognizes.

.. ts:stat:: global proxy.process.ssl.ssl_error_ssl integer
   :type: counter

.. ts:stat:: global proxy.process.ssl.ssl_error_syscall integer
   :type: counter

.. ts:stat:: global proxy.process.ssl.ssl_error_async integer
   :type: counter

   Track the number of times OpenSSL async jobs paused.

.. ts:stat:: global proxy.process.ssl.ssl_session_cache_eviction integer
   :type: counter

.. ts:stat:: global proxy.process.ssl.ssl_session_cache_hit integer
   :type: counter

.. ts:stat:: global proxy.process.ssl.ssl_origin_session_cache_hit integer
   :type: counter

.. ts:stat:: global proxy.process.ssl.ssl_session_cache_lock_contention integer
   :type: counter

.. ts:stat:: global proxy.process.ssl.ssl_session_cache_miss integer
   :type: counter

.. ts:stat:: global proxy.process.ssl.ssl_session_cache_timeout integer
   :type: counter

.. ts:stat:: global proxy.process.ssl.ssl_origin_session_cache_miss integer
   :type: counter

.. ts:stat:: global proxy.process.ssl.ssl_origin_session_cache_timeout integer
   :type: counter

.. ts:stat:: global proxy.process.ssl.ssl_session_cache_new_session integer
   :type: counter

.. ts:stat:: global proxy.process.ssl.ssl_sni_name_set_failure integer
   :type: counter

.. ts:stat:: global proxy.process.ssl.ssl_multicert_load_failures integer
   :type: counter

   Counts certificates that failed to load during live SSL configuration reloads
   triggered by :program:`traffic_ctl`.
   When :ts:cv:`proxy.config.ssl.server.multicert.partial_reload` is enabled, failed
   certificates are skipped and the remaining valid certificates are committed.  This
   counter increments regardless of that setting and can be used to alert on cert
   load failures even in strict (default) mode.

   .. note::

      This counter does not include failures from the initial startup load,
      nor from the QUIC certificate loader (``QUICCertConfig``).  The QUIC
      loader uses the same :file:`ssl_multicert.yaml` but tracks its own
      load state independently and does not increment this counter.
      TLS startup failures are only visible in :file:`diags.log`.

.. ts:stat:: global proxy.process.ssl.total_handshake_time integer
   :type: counter
   :units: nanoseconds

   The total amount of time spent performing SSL/TLS handshakes, inbound and
   outbound, since statistics collection began. Handshakes that resume a session
   are included.

.. ts:stat:: global proxy.process.ssl.total_attempts_handshake_count_in integer
   :type: counter

   The total number of inbound SSL/TLS handshake attempts received since
   statistics collection began.

.. ts:stat:: global proxy.process.ssl.total_success_handshake_count_in integer
   :type: counter

   The total number of inbound SSL/TLS handshakes successfully performed since
   statistics collection began.

.. ts:stat:: global proxy.process.ssl.total_attempts_handshake_count_out integer
   :type: counter

   The total number of outbound SSL/TLS handshake attempts made since
   statistics collection began.

.. ts:stat:: global proxy.process.ssl.total_success_handshake_count_out integer
   :type: counter

   The total number of outbound SSL/TLS handshakes successfully performed since
   statistics collection began.

.. ts:stat:: global proxy.process.ssl.origin_server_total_sslv3 integer
   :type: counter

   The number of successful outbound handshakes that negotiated SSLv3.

.. ts:stat:: global proxy.process.ssl.origin_server_total_tlsv1 integer
   :type: counter

   The number of successful outbound handshakes that negotiated TLSv1.0.

.. ts:stat:: global proxy.process.ssl.origin_server_total_tlsv11 integer
   :type: counter

   The number of successful outbound handshakes that negotiated TLSv1.1.

.. ts:stat:: global proxy.process.ssl.origin_server_total_tlsv12 integer
   :type: counter

   The number of successful outbound handshakes that negotiated TLSv1.2.

.. ts:stat:: global proxy.process.ssl.origin_server_total_tlsv13 integer
   :type: counter

   The number of successful outbound handshakes that negotiated TLSv1.3.

.. ts:stat:: global proxy.process.ssl.total_ticket_keys_renewed integer
   :type: counter

.. ts:stat:: global proxy.process.ssl.total_tickets_created integer
   :type: counter

.. ts:stat:: global proxy.process.ssl.total_ech_accepted integer
   :type: counter

   Incoming TLS and QUIC connections whose Encrypted Client Hello was decrypted with a key from
   :ts:cv:`proxy.config.ssl.server.ech.filename`. Counted only while ECH keys are configured.

.. ts:stat:: global proxy.process.ssl.total_ech_not_accepted integer
   :type: counter

   Incoming TLS and QUIC connections whose ClientHello carried an Encrypted Client Hello extension
   that was not decrypted. Most are GREASE, which clients send when they hold no ECH configuration;
   the rest used a key |TS| does not hold. The two cannot be told apart, so watch
   :ts:stat:`proxy.process.ssl.user_agent_ech_required` for real failures. Counted only while ECH keys
   are configured.

.. ts:stat:: global proxy.process.ssl.total_ech_tunnel_refused integer
   :type: counter

   Incoming TLS connections whose Encrypted Client Hello was decrypted and whose handshake |TS| failed
   because a blind tunnel chosen by name (``tunnel_route`` in :file:`sni.yaml`, or a plugin calling
   :cpp:func:`TSVConnTunnel`) would have forwarded a ClientHello the origin cannot decrypt. A rise means
   an ECH client reached a name that is tunneled. See :ref:`admin-encrypted-client-hello`.

.. ts:stat:: global proxy.process.ssl.total_tickets_no_certificate integer
   :type: counter

   The number of session ticket operations skipped because the certificate context selected by
   the connection's destination address has no certificate to bind the ticket keys to, or deriving
   the keys from it failed. No ticket is issued or accepted for such a connection. A ``dest_ip``
   entry with ``action: tunnel`` is not counted; connections to it use the global ticket keys.

.. ts:stat:: global proxy.process.ssl.total_tickets_not_found integer
   :type: counter

.. ts:stat:: global proxy.process.ssl.total_tickets_renewed integer
   :type: counter

.. ts:stat:: global proxy.process.ssl.total_tickets_verified integer
   :type: counter

.. ts:stat:: global proxy.process.ssl.total_tickets_verified_old_key integer
   :type: counter

.. ts:stat:: global proxy.process.ssl.user_agent_bad_cert integer
   :type: counter

   Incoming client SSL connections which have presented invalid data in lieu of
   a client certificate, since statistics collection began.

.. ts:stat:: global proxy.process.ssl.user_agent_cert_verify_failed integer
   :type: counter

   Incoming client SSL connections which presented a client certificate that did
   not pass verification, since statistics collection began.

.. ts:stat:: global proxy.process.ssl.user_agent_decryption_failed integer
   :type: counter

   Incoming client SSL connections which failed to be properly decrypted, since
   statistics collection began.

.. ts:stat:: global proxy.process.ssl.user_agent_expired_cert integer
   :type: counter

   Incoming client SSL connections which presented a client certificate that had
   already expired, since statistics collection began.

.. ts:stat:: global proxy.process.ssl.user_agent_other_errors integer
   :type: counter

   Incoming client SSL connections which experienced otherwise uncategorized
   errors, since statistics collection began.

.. ts:stat:: global proxy.process.ssl.user_agent_resumed_cert_rejected integer
   :type: counter

   Incoming client SSL connections rejected because the session they resumed
   carried no client certificate where the current SNI's :file:`sni.yaml`
   ``verify_client`` policy requires one, since statistics collection began.
   Sessions are normally bound to the SNI and ``verify_client`` policy that
   issued them, and a session offered under a different policy is declined by
   the TLS library and completes a full handshake instead, so this counter is
   usually zero. It can still be reached where that binding cannot be applied
   before the TLS library selects a session: on a build providing neither
   ClientHello callback, and on |TS| built against OpenSSL when a plugin changes
   client verification from a ``TS_EVENT_SSL_CERT`` hook.

.. ts:stat:: global proxy.process.ssl.user_agent_revoked_cert integer
   :type: counter

   Incoming client SSL connections which presented a client certificate that had
   been revoked, since statistics collection began.

.. ts:stat:: global proxy.process.ssl.user_agent_decryption_failed_or_bad_record_mac integer
   :type: counter

   Incoming client SSL connections which failed decryption or had a mismatched
   MAC, since statistics collection began.

.. ts:stat:: global proxy.process.ssl.user_agent_http_request integer
   :type: counter

   Incoming client SSL connections which attempted to use plaintext HTTP without
   SSL encryption, since statistics collection began.

.. ts:stat:: global proxy.process.ssl.user_agent_inappropriate_fallback integer
   :type: counter

   Incoming client SSL connections which used a fallback to an older TLS version
   that |TS| doesn't support, since statistics collection began.

.. ts:stat:: global proxy.process.ssl.user_agent_no_shared_cipher integer
   :type: counter

   Incoming client SSL connections which failed due to no match in supported
   ciphers between the client and |TS|, since statistics collection began.

.. ts:stat:: global proxy.process.ssl.user_agent_version_too_high integer
   :type: counter

   Incoming client SSL connections which failed due to the client only
   supporting TLS versions that are too high for |TS| to support, since
   statistics collection began.

   This stat is only incremented when |TS| is built against an SSL library, such
   as OpenSSL, that supports the ``SSL_R_VERSION_TOO_HIGH`` error.

.. ts:stat:: global proxy.process.ssl.user_agent_version_too_low integer
   :type: counter

   Incoming client SSL connections which failed due to the client only
   supporting TLS versions that are too low for |TS| to accept, since statistics
   collection began.

   This stat is only incremented when |TS| is built against an SSL library, such
   as OpenSSL, that supports the ``SSL_R_VERSION_TOO_LOW`` error.

.. ts:stat:: global proxy.process.ssl.user_agent_session_hit integer
   :type: counter

   Incoming client SSL connections which successfully used a previously
   negotiated session, since statistics collection began.

.. ts:stat:: global proxy.process.ssl.user_agent_session_miss integer
   :type: counter

   Incoming client SSL connections which proposed a session for resumption but
   were not in the session cache, since statistics collection began.

.. ts:stat:: global proxy.process.ssl.user_agent_sessions integer
   :type: counter

   A counter indicating the number of SSL sessions negotiated for incoming
   client connections, since statistics collection began.

.. ts:stat:: global proxy.process.ssl.user_agent_session_timeout integer
   :type: counter

   Incoming client SSL connections which terminated with an expired session,
   since statistics collection began.

.. ts:stat:: global proxy.process.ssl.user_agent_ech_required integer
   :type: counter

   Incoming TLS and QUIC connections the client closed with an ``ech_required`` alert: it offered Encrypted
   Client Hello with a configuration |TS| could not decrypt, and retries with the configurations |TS|
   sent back or reports an error. GREASE never causes this alert. A rise after a key rotation means
   the published ECHConfigs and :ts:cv:`proxy.config.ssl.server.ech.filename` disagree. Over QUIC the
   alert arrives as a connection close; a client that drops the connection without sending it, as some
   do, is not counted.

.. ts:stat:: global proxy.process.ssl.user_agent_unknown_ca integer
   :type: counter

   Incoming client SSL connections which presented a client certificate signed
   by an unrecognized Certificate Authority, since statistics collection began.

.. ts:stat:: global proxy.process.ssl.user_agent_unknown_cert integer
   :type: counter

.. ts:stat:: global proxy.process.ssl.user_agent_wrong_version integer
   :type: counter

   Incoming client SSL connections terminated due to an unsupported or disabled
   version of SSL/TLS, since statistics collection began.

.. ts:stat:: global proxy.process.tunnel.current_active_connections integer
   :type: gauge

   A gauge of current active SNI Routing Tunnels.

.. ts:stat:: global proxy.process.tunnel.total_client_connections_tls_tunnel integer
   :type: counter

   Total number of TCP connections for TLS tunnels where the far end is the client
   created based on a ``tunnel_route`` key in a table in the :file:`sni.yaml` file.

.. ts:stat:: global proxy.process.tunnel.current_client_connections_tls_tunnel integer
   :type: counter

   Current number of TCP connections for TLS tunnels where the far end is the client
   created based on a ``tunnel_route`` key in a table in the :file:`sni.yaml` file.

.. ts:stat:: global proxy.process.tunnel.total_client_connections_tls_forward integer
   :type: counter

   Total number of TCP connections for TLS tunnels where the far end is the client
   created based on a ``forward_route`` key in a table in the :file:`sni.yaml` file.

.. ts:stat:: global proxy.process.tunnel.current_client_connections_tls_forward integer
   :type: counter

   Current number of TCP connections for TLS tunnels where the far end is the client
   created based on a ``forward_route`` key in a table in the :file:`sni.yaml` file.

.. ts:stat:: global proxy.process.tunnel.total_client_connections_tls_partial_blind integer
   :type: counter

   Total number of TCP connections for TLS tunnels where the far end is the client
   created based on a ``partial_blind_route`` key in a table in the :file:`sni.yaml` file.

.. ts:stat:: global proxy.process.tunnel.current_client_connections_tls_partial_blind integer
   :type: counter

   Current number of TCP connections for TLS tunnels where the far end is the client
   created based on a ``partial_blind_route`` key in a table in the :file:`sni.yaml` file.

.. ts:stat:: global proxy.process.tunnel.total_client_connections_tls_http integer
   :type: counter

   Total number of TLS connections for tunnels where the far end is the client
   initiated with an HTTP request.

.. ts:stat:: global proxy.process.tunnel.current_client_connections_tls_http integer
   :type: counter

   Current number of TLS connections for tunnels where the far end is the client
   initiated with an HTTP request.

.. ts:stat:: global proxy.process.tunnel.total_server_connections_tls integer
   :type: counter

   Total number of TCP connections for TLS tunnels where the far end is the server
   created based on a ``partial_blind_route`` key in a table in the :file:`sni.yaml` file.

.. ts:stat:: global proxy.process.tunnel.current_server_connections_tls integer
   :type: counter

   Current number of TCP connections for TLS tunnels where the far end is the server
   created based on a ``partial_blind_route`` key in a table in the :file:`sni.yaml` file.

.. _pre-warming-tls-tunnel-stats:

Pre-warming TLS Tunnel
----------------------

Stats for Pre-warming TLS Tunnel is registered dynamically. The ``POOL`` in below represents combination of ``<Hostname of destination>.<Type of Tunnel>.<ALPN Name (if there)>``.

.. ts:stat:: global proxy.process.tunnel.prewarm.POOL.current_init integer
   :type: gauge

   Represents the current number of initializing connections in the pool.

.. ts:stat:: global proxy.process.tunnel.prewarm.POOL.current_open integer
   :type: gauge

   Represents the current number of established connections in the pool.

.. ts:stat:: global proxy.process.tunnel.prewarm.POOL.total_hit integer
   :type: counter

   Represents the total number of pre-warmed connection is used.

.. ts:stat:: global proxy.process.tunnel.prewarm.POOL.total_miss integer
   :type: counter

   Represents the total number of pre-warmed connection is not used.

.. ts:stat:: global proxy.process.tunnel.prewarm.POOL.total_handshake_time integer
   :type: counter

   Represents the total number of handshake duration of pre-warming.

.. ts:stat:: global proxy.process.tunnel.prewarm.POOL.total_handshake_count integer
   :type: counter

   Represents the total number of handshake time of pre-warming.

.. ts:stat:: global proxy.process.tunnel.prewarm.POOL.total_retry integer
   :type: counter

   Represents the total number of pre-warming retry.

.. ts:stat:: global proxy.process.ssl.cert_compress.zlib integer
   :type: counter

   The number of times a server certificate was compressed with zlib during a
   TLS handshake.

.. ts:stat:: global proxy.process.ssl.cert_compress.zlib_failure integer
   :type: counter

   The number of times zlib compression of a server certificate failed.

.. ts:stat:: global proxy.process.ssl.cert_decompress.zlib integer
   :type: counter

   The number of times a certificate received from an origin server was
   decompressed with zlib.

.. ts:stat:: global proxy.process.ssl.cert_decompress.zlib_failure integer
   :type: counter

   The number of times zlib decompression of a certificate failed.

.. ts:stat:: global proxy.process.ssl.cert_compress.brotli integer
   :type: counter

   The number of times a server certificate was compressed with Brotli during a
   TLS handshake.

.. ts:stat:: global proxy.process.ssl.cert_compress.brotli_failure integer
   :type: counter

   The number of times Brotli compression of a server certificate failed.

.. ts:stat:: global proxy.process.ssl.cert_decompress.brotli integer
   :type: counter

   The number of times a certificate received from an origin server was
   decompressed with Brotli.

.. ts:stat:: global proxy.process.ssl.cert_decompress.brotli_failure integer
   :type: counter

   The number of times Brotli decompression of a certificate failed.

.. ts:stat:: global proxy.process.ssl.cert_compress.zstd integer
   :type: counter

   The number of times a server certificate was compressed with zstd during a
   TLS handshake.

.. ts:stat:: global proxy.process.ssl.cert_compress.zstd_failure integer
   :type: counter

   The number of times zstd compression of a server certificate failed.

.. ts:stat:: global proxy.process.ssl.cert_decompress.zstd integer
   :type: counter

   The number of times a certificate received from an origin server was
   decompressed with zstd.

.. ts:stat:: global proxy.process.ssl.cert_decompress.zstd_failure integer
   :type: counter

   The number of times zstd decompression of a certificate failed.
