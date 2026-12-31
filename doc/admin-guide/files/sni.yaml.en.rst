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

.. include:: ../../common.defs

sni.yaml
**********************

.. configfile:: sni.yaml

Description
===========

This file is used to configure aspects of TLS connection handling for both inbound and outbound
connections. With the exception of ``host_sni_policy`` (see the description below), the configuration is driven by the SNI values provided by the inbound connection. The
file consists of a set of configuration items, each identified by an SNI value and optionally one or more port ranges (``fqdn``, ``inbound_port_ranges``).
When an inbound TLS connection is made, the SNI value from the TLS negotiation is matched against
the items specified by this file and if there is a match, the values specified in that item override
the defaults. This is done during the inbound connection processing; some outbound properties
can be overridden again later, such as via :file:`remap.config` or plugins.

By default this is named :file:`sni.yaml`. The filename can be changed by setting
:ts:cv:`proxy.config.ssl.servername.filename`. This file is loaded on start up and by
:option:`traffic_ctl config reload` if the file has been modified since process start.

The configuration file is YAML-based. After parsing the configuration, a list of tables will be the result.
Each table is a set of key / value pairs that create a configuration item. This configuration file accepts
wildcard entries. To apply an SNI based setting on all the server names with a common upper level domain name,
the user needs to enter the FQDN in the configuration with a ``*.`` followed by the common domain name. (``*.yahoo.com`` for example).

For some settings, there is no guarantee that they will be applied to a connection under certain conditions.
An established TLS connection may be reused for another server name if it’s used for HTTP/2. This also means that settings
for server name A may affects requests for server name B as well. See https://daniel.haxx.se/blog/2016/08/18/http2-connection-coalescing/
for a more detailed description of HTTP/2 connection coalescing. A similar thing can happen on a QUIC connection for HTTP/3 as well.

.. _override-verify-server-policy:
.. _override-verify-server-properties:
.. _override-host-sni-policy:
.. _override-h2-properties:

The following fields make up the key for each item in the configuration file.

========================= ========= ========================================================================================
Key                       Direction Meaning
========================= ========= ========================================================================================
fqdn                      Both      Fully Qualified Domain Name. Matching depends on the order of entries (like :file:`remap.config`)

                                    Wildcard Support:
                                      1. Allow single left-most ``*``
                                      2. Do NOT support regex
                                      3. Allow ``$1`` (capturing) support in the ``tunnel_route`` field

                                      For example:
                                        Supported:
                                          - ``*.example.com``
                                          - ``*``

                                        NOT Supported:
                                          - ``foo[0-9]+.example.com`` (regex)
                                          - ``bar.*.example.net`` (``*`` in the middle)
                                          - ``*.bar.*.com`` (multiple ``*``)
                                          - ``*.*.baz.com`` (multiple ``*``)
                                          - ``baz*.example.net`` (partial wildcard)
                                          - ``*baz.example.net`` (partial wildcard)
                                          - ``b*z.example.net`` (partial wildcard)

inbound_port_ranges       Inbound   The port ranges for the inbound connection in the form ``port`` or
                                    ``min-max``.

                                    For example:

                                       .. code-block:: yaml

                                          sni:
                                            - fqdn: example.com
                                              inbound_port_ranges:
                                              - 443
                                              - 8080-8086
                                            - fqdn: other.com
                                              inbound_port_ranges: 443

                                    would match all requests with an SNI for example.com on port 443, and on ports
                                    8080 through 8086 inclusive, and all
                                    requests with an SNI for other.com on port
                                    443

========================= ========= ========================================================================================

The following fields are the directives that determine the behavior of connections matching the key.

======================================== ========= ========================================================================================
Key                                      Direction Meaning
======================================== ========= ========================================================================================
ip_allow                                 Inbound   Specify a list of client IP address, subnets, or ranges what are allowed to complete
                                                   the connection. This list is comma separated. IPv4 and IPv6 addresses can be specified.
                                                   Here is an example list ::

                                                      192.168.1.0/24,192.168.10.1-192.168.10.4

                                                   This would allow connections
                                                   from clients in the 19.168.1.0 network or in the range from 192.168.10.1 to 192.168.1.4.

                                                   Alternatively, the path to a file containing
                                                   the list of IP addresses can be specified in
                                                   the form of ``"@path_to_file"``. The IP
                                                   addresses in the file can be either
                                                   comma-separated or line-separated. If a
                                                   given file path does not begin with ``/``,
                                                   it must be relative to the Traffic Server
                                                   configuration directory. Here is an example
                                                   showing this form of the configuration:

                                                   ``ip_allow: "@ip_dir/example.com.ip.txt"``

verify_server_policy                     Outbound  One of the values :code:`DISABLED`, :code:`PERMISSIVE`, or :code:`ENFORCED`.

                                                   By default this is :ts:cv:`proxy.config.ssl.client.verify.server.policy`.
                                                   This controls how |TS| evaluated the origin certificate.

verify_server_properties                 Outbound  One of the values :code:`NONE`, :code:`SIGNATURE`, :code:`NAME`, and :code:`ALL`

                                                   By default this is :ts:cv:`proxy.config.ssl.client.verify.server.properties`.
                                                   This controls what |TS| checks when evaluating the origin certificate.

verify_client                            Inbound   One of the values :code:`NONE`, :code:`MODERATE`, or :code:`STRICT`.
                                                   If ``NONE`` is specified, |TS| requests no certificate.  If ``MODERATE`` is specified
                                                   |TS| will verify a certificate that is presented by the client, but it will not
                                                   fail the TLS handshake if no certificate is presented.  If ``STRICT`` is specified
                                                   the client must present a certificate during the TLS handshake.

                                                   By default this is :ts:cv:`proxy.config.ssl.client.certification_level`.

                                                   A resumed TLS session does not re-request a client certificate, so |TS|
                                                   only resumes a session under the SNI and ``verify_client`` policy that
                                                   issued it, where the policy includes the trust anchors in force. A session
                                                   offered under any other SNI, after that SNI's policy changed, or after
                                                   those trust anchors were replaced, falls back to a full handshake in which
                                                   the current policy is applied. Replacing a bundle file named by
                                                   ``verify_client_ca_certs`` takes effect on the next connection, whereas
                                                   replacing :ts:cv:`proxy.config.ssl.CA.cert.filename` takes effect on the
                                                   next :option:`traffic_ctl config reload`; a hashed directory contributes
                                                   only its path. Disabling session tickets via ``ssl_ticket_enabled`` is not
                                                   required as a workaround for this. See :ref:`admin-mtls` for the cases
                                                   where the binding cannot be applied.

verify_client_ca_certs                   Inbound   Specifies an alternate set of certificate authority certs to use to verify the
                                                   client cert.  The value must be either a file path, or a nested set of key /
                                                   value pairs.  If the value is a file path, it must specify a file containing the
                                                   CA certs.  Otherwise, there should be up to two nested pairs.  The possible keys
                                                   are ``file`` and ``dir``.  The value for ``file`` must be a file path for a file
                                                   containing CA certs.  The value for ``dir`` must be a file path for an OpenSSL
                                                   X509 hashed directory containing CA certs.  If a given file path does not begin
                                                   with ``/`` , it must be relative to the |TS| configuration directory. This differs
                                                   from ``verify_client_rpk_ca`` in the same entry, which resolves a relative path
                                                   against :ts:cv:`proxy.config.ssl.CA.cert.path`.
                                                   ``verify_client_ca_certs`` can only be used with capabilities provided by
                                                   OpenSSL 1.0.2 or later.

                                                   Setting this or ``verify_client_rpk_ca`` replaces both global trust settings,
                                                   :ts:cv:`proxy.config.ssl.CA.cert.filename` and
                                                   :ts:cv:`proxy.config.ssl.CA.rpk.filename`, for this entry: a client can then
                                                   authenticate only with a credential the entry names. If only this key is set, no
                                                   raw public key is accepted.

verify_client_rpk_ca                     Inbound   The PEM file containing the raw public key(s) (`RFC 7250
                                                   <https://www.rfc-editor.org/rfc/rfc7250>`_) that a client is trusted to present,
                                                   in place of :ts:cv:`proxy.config.ssl.CA.rpk.filename`. It is the raw public key
                                                   counterpart of ``verify_client_ca_certs``, but a relative path is resolved
                                                   against :ts:cv:`proxy.config.ssl.CA.cert.path`, as for the global record, not
                                                   against the configuration directory as for ``verify_client_ca_certs``. The file
                                                   may contain more than one key concatenated together, which allows an "old" and a
                                                   "new" key to be trusted at the same time during a planned key rotation. It
                                                   requires ``verify_client`` in the same entry, which decides whether a client
                                                   credential is requested at all. As with ``verify_client_ca_certs``, it replaces
                                                   both global trust settings for this entry, so if only this key is set, no X.509
                                                   client certificate is accepted.

                                                   A client that authenticates with a raw public key has no certificate chain to
                                                   verify, so the trusted set takes the place of the certificate checks. A key
                                                   outside the set is always fatal to the connection, as a failed certificate check
                                                   is. Replacing the contents of the file and running :option:`traffic_ctl config
                                                   reload` takes effect for new handshakes, and a TLS session a client
                                                   authenticated under the old set cannot be resumed under the new one.

                                                   When |TS| is built with quiche, a ``verify_client`` action does not reach an HTTP/3
                                                   connection, so neither this nor ``verify_client_ca_certs`` applies there; see
                                                   :ts:cv:`proxy.config.ssl.CA.rpk.filename` for what does.

                                                   Only available in builds linked against a TLS library with RFC 7250 support.
                                                   On a build without that support, setting this key is a configuration error,
                                                   since ignoring it would leave the global client CA trusted for this entry.

server_cipher_suite                      Inbound   Specifies an override to the global :ts:cv:`proxy.config.ssl.server.cipher_suite`
                                                   :file:`records.yaml` configuration. See the
                                                   `OpenSSL SSL_CTX_set_cipher_list <https://docs.openssl.org/3.1/man3/SSL_CTX_set_cipher_list/>`_
                                                   documentation. Note that this configures the cipher suite used for inbound TLS
                                                   (version 1.2 and below) connections.

server_TLSv1_3_cipher_suites             Inbound   Specifies an override to the global :ts:cv:`proxy.config.ssl.server.TLSv1_3.cipher_suites`
                                                   :file:`records.yaml` configuration. See the
                                                   `OpenSSL SSL_set_ciphersuites <https://docs.openssl.org/3.1/man3/SSL_set_ciphersuites/>`_
                                                   documentation. Note that this configures the cipher suite used for inbound TLSv1.3 and
                                                   above connections.

server_groups_list                       Inbound   Specifies an override to the global :ts:cv:`proxy.config.ssl.server.groups_list`
                                                   :file:`records.yaml` configuration. See the
                                                   `OpenSSL SSL_CTX_set_groups_list <https://docs.openssl.org/3.5/man3/SSL_CTX_set1_curves/>`_
                                                   documentation.

ssl_ticket_enabled                       Inbound   Specifies an override to the global
                                                   :ts:cv:`proxy.config.ssl.server.session_ticket.enable`
                                                   :file:`records.yaml` configuration. Set this to :code:`1` to enable
                                                   session tickets or :code:`0` to disable them for matching inbound TLS
                                                   connections. On HTTP/3 with OpenSSL's QUIC, :code:`0` disables them but
                                                   :code:`1` does not enable them where the global setting disables them.

ssl_ticket_number                        Inbound   Specifies an override to the global
                                                   :ts:cv:`proxy.config.ssl.server.session_ticket.number`
                                                   :file:`records.yaml` configuration. This controls how many TLSv1.3
                                                   session tickets are issued for matching inbound TLS connections.
                                                   BoringSSL does not support setting the ticket number on a
                                                   per-SNI basis, so this configuration does not apply when ATS is
                                                   linked against BoringSSL. The configured ticket count from the
                                                   selected SSL context remains in effect.

host_sni_policy                          Inbound   One of the values :code:`DISABLED`, :code:`PERMISSIVE`, or :code:`ENFORCED`.

                                                   If not specified, the value of :ts:cv:`proxy.config.http.host_sni_policy` is used.
                                                   This controls how policy impacting mismatches between host header and SNI values are
                                                   dealt with.  For details about how this configuration behaves, see the corresponding
                                                   :ts:cv:`proxy.config.http.host_sni_policy` :file:`records.yaml` documentation.

                                                   Note that this particular configuration will be inspected at the time the HTTP Host
                                                   header field is processed. Further, this policy check will be keyed off of the Host header
                                                   field value rather than the SNI in this :file:`sni.yaml` file. This is done because
                                                   the Host header field is ultimately the resource that will be retrieved from the
                                                   origin and the administrator will intend to guard this resource rather than the SNI,
                                                   which a malicious user may alter to some other server value whose policies are more
                                                   lenient than the host he is trying to access.

valid_tls_version_min_in                 Inbound   This specifies the minimum TLS version that will be offered to user agents during
                                                   the TLS negotiation.  This replaces the global settings in
                                                   :ts:cv:`proxy.config.ssl.server.version.min`,
                                                   :ts:cv:`proxy.config.ssl.TLSv1`, :ts:cv:`proxy.config.ssl.TLSv1_1`,
                                                   :ts:cv:`proxy.config.ssl.TLSv1_2`, and :ts:cv:`proxy.config.ssl.TLSv1_3.enabled`. The potential
                                                   values are TLSv1, TLSv1_1, TLSv1_2, and TLSv1_3. This key is only valid for OpenSSL
                                                   1.1.0 and later and BoringSSL. Older versions of OpenSSL do not provide a hook early enough to update
                                                   the SSL object.  It is a syntax error for |TS| built against earlier versions.

valid_tls_version_max_in                 Inbound   This specifies the maximum TLS version that will be offered to user agents during
                                                   the TLS negotiation.  This replaces the global settings in
                                                   :ts:cv:`proxy.config.ssl.server.version.max`,
                                                   :ts:cv:`proxy.config.ssl.TLSv1`, :ts:cv:`proxy.config.ssl.TLSv1_1`,
                                                   :ts:cv:`proxy.config.ssl.TLSv1_2`, and :ts:cv:`proxy.config.ssl.TLSv1_3.enabled`. The potential
                                                   values are TLSv1, TLSv1_1, TLSv1_2, and TLSv1_3. This key is only valid for OpenSSL
                                                   1.1.0 and later and BoringSSL. Older versions of OpenSSL do not provide a hook early enough to update
                                                   the SSL object.  It is a syntax error for |TS| built against earlier versions.

                                                   HTTP/3 uses TLSv1.3 only, so with OpenSSL's QUIC, HTTP/3 connections are refused if this
                                                   excludes TLSv1_3.

valid_tls_versions_in                    Inbound   Deprecated. This specifies the list of TLS protocols that will be offered to user agents during
                                                   the TLS negotiation.  This replaces the global settings in
                                                   :ts:cv:`proxy.config.ssl.TLSv1`, :ts:cv:`proxy.config.ssl.TLSv1_1`,
                                                   :ts:cv:`proxy.config.ssl.TLSv1_2`, and :ts:cv:`proxy.config.ssl.TLSv1_3.enabled`. The potential
                                                   values are TLSv1, TLSv1_1, TLSv1_2, and TLSv1_3.  You must list all protocols that |TS|
                                                   should offer to the client when using this key.  This key is only valid for OpenSSL
                                                   1.1.0 and later and BoringSSL. Older versions of OpenSSL do not provide a hook early enough to update
                                                   the SSL object.  It is a syntax error for |TS| built against earlier versions.

                                                   HTTP/3 uses TLSv1.3 only, so with OpenSSL's QUIC, HTTP/3 connections are refused if this
                                                   excludes TLSv1_3.

client_cert                              Outbound  The file containing the client certificate to use for the outbound connection.

                                                   If this is relative, it is relative to the path in
                                                   :ts:cv:`proxy.config.ssl.client.cert.path`. If not set
                                                   :ts:cv:`proxy.config.ssl.client.cert.filename` is used.

client_key                               Outbound  The file containing the client private key that corresponds to the certificate
                                                   for the outbound connection.

                                                   If this is relative, it is relative to the path in
                                                   :ts:cv:`proxy.config.ssl.client.private_key.path`. If not set,
                                                   |TS| tries to use a private key in client_cert.  Otherwise,
                                                   :ts:cv:`proxy.config.ssl.client.private_key.filename` is used.

client_sni_policy                        Outbound  Policy of SNI on outbound connection.

                                                   If not specified, the value of :ts:cv:`proxy.config.ssl.client.sni_policy` is used.

client_rpk_enabled                       Outbound  Set to :code:`true` to offer a raw public key (`RFC 7250
                                                   <https://www.rfc-editor.org/rfc/rfc7250>`_), derived from
                                                   ``client_cert``/``client_key`` (or the global
                                                   :ts:cv:`proxy.config.ssl.client.cert.filename` if those are not set), as an alternative
                                                   to an X.509 certificate for this outbound connection. The raw public key is offered
                                                   alongside the X.509 certificate, not instead of it: if the next hop does not support
                                                   raw public keys, the connection negotiates a normal certificate exchange instead.
                                                   Without a client certificate and key there is nothing to offer, so |TS| logs a
                                                   warning and connects as if this key were not set.

                                                   Only available in builds linked against a TLS library with RFC 7250 support
                                                   (OpenSSL 3.2 or later, or a sufficiently recent BoringSSL). If this key is set on a
                                                   build without that support, |TS| logs a warning and ignores it.

verify_server_rpk_ca                     Outbound  The file containing the raw public key(s) (RFC 7250) that this next hop is trusted
                                                   to present, PEM-encoded. The file may contain more than one key concatenated together,
                                                   which allows an "old" and "new" key to both be trusted during a planned key rotation.
                                                   Keys are compared in their encoded form, so EC keys must be written with uncompressed
                                                   points, which is what ``openssl pkey -pubout`` produces by default.

                                                   A relative path is resolved against
                                                   :ts:cv:`proxy.config.ssl.client.CA.cert.path`. When this is not set,
                                                   :ts:cv:`proxy.config.ssl.client.CA.rpk.filename` applies, if set. As with
                                                   ``verify_server_policy``, a per-transaction override of that record takes
                                                   precedence over this key.

                                                   Raw public keys have no certificate chain, issuer, or subject alternative name, so
                                                   when the next hop authenticates with one, |TS| checks the offered key against this
                                                   trusted set instead of the usual certificate chain and hostname checks --
                                                   ``verify_server_properties``'s :code:`NAME` check has nothing to act on for a raw
                                                   public key. ``verify_server_policy`` still governs whether a key that does not match
                                                   this trusted set is fatal (:code:`ENFORCED`) or only logged (:code:`PERMISSIVE`).

                                                   Only available in builds linked against a TLS library with RFC 7250 support; see
                                                   ``client_rpk_enabled`` above.

http2                                    Inbound   Indicates whether the H2 protocol should be added to or removed from the
                                                   protocol negotiation list.  The valid values are :code:`on` or :code:`off`.

http2_buffer_water_mark                  Inbound   Specifies the high water mark for all HTTP/2 frames on an outgoing connection.
                                                   By default this is :ts:cv:`proxy.config.http2.default_buffer_water_mark`.
                                                   NOTE: Connection coalescing may prevent this from taking effect.

http2_initial_window_size_in             Inbound   Specifies the initial HTTP/2 stream window size for inbound connections that
                                                   |TS| as a receiver advertises to the peer.
                                                   By default this is :ts:cv:`proxy.config.http2.initial_window_size_in`.
                                                   NOTE: Connection coalescing may prevent this from taking effect.

http2_max_settings_frames_per_minute     Inbound   Specifies how many SETTINGS frames |TS| receives per minute at maximum.
                                                   By default this is :ts:cv:`proxy.config.http2.max_settings_frames_per_minute`.
                                                   NOTE: Connection coalescing may prevent this from taking effect.

http2_max_ping_frames_per_minute         Inbound   Specifies how many PING frames |TS| receives per minute at maximum.
                                                   By default this is :ts:cv:`proxy.config.http2.max_ping_frames_per_minute`.
                                                   NOTE: Connection coalescing may prevent this from taking effect.

http2_max_priority_frames_per_minute     Inbound   Specifies how many PRIORITY frames |TS| receives per minute at maximum.
                                                   By default this is :ts:cv:`proxy.config.http2.max_priority_frames_per_minute`.
                                                   NOTE: Connection coalescing may prevent this from taking effect.

http2_max_rst_stream_frames_per_minute   Inbound   Specifies how many RST_STREAM frames |TS| receives per minute at maximum.
                                                   By default this is :ts:cv:`proxy.config.http2.max_rst_stream_frames_per_minute`.
                                                   NOTE: Connection coalescing may prevent this from taking effect.

http2_max_continuation_frames_per_minute Inbound   Specifies how many CONTINUATION frames |TS| receives per minute at maximum.
                                                   By default this is :ts:cv:`proxy.config.http2.max_continuation_frames_per_minute`.
                                                   NOTE: Connection coalescing may prevent this from taking effect.

http2_max_empty_frames_per_minute        Inbound   Specifies how many empty frames |TS| receives per minute at maximum.
                                                   By default this is :ts:cv:`proxy.config.http2.max_empty_frames_per_minute`.
                                                   NOTE: Connection coalescing may prevent this from taking effect.

quic                                     Inbound   Indicates whether QUIC connections should be accepted. The valid values are :code:`on` or
                                                   :code:`off`. Note that this is a more specific setting to configure QUIC availability per server
                                                   name. More broadly, you will also need to configure :ts:cv:`proxy.config.http.server_ports` to
                                                   open ports for QUIC.

tunnel_route                             Inbound   Destination as an FQDN and port, separated by a colon ``:``. Capturing matched wildcard in
                                                   the ``fqdn`` field is supported by ``$1``. For example: ``tunnel_route: $1.domain``.

                                                   This will forward all traffic to the specified destination without first terminating
                                                   the incoming TLS connection.

                                                   Only TLS over TCP connections can be routed this way, or with ``forward_route`` or
                                                   ``partial_blind_route``.

                                                   The destination port can be designated with the literal string
                                                   ``{inbound_local_port}`` to specify that |TS| should connect to the tunnel route's
                                                   port on the same destination port that the incoming connection had. For
                                                   example, if a client connected to |TS| on port ``4443`` and the associated
                                                   ``tunnel_route`` had ``{inbound_local_port}`` for the port designation, then |TS|
                                                   will connect to the specified host using port ``4443``.

                                                   The destination port can also be designated with the literal string
                                                   ``{proxy_protocol_port}``, in which case |TS| will connect to the specified host on
                                                   the port that was specified by the incoming Proxy Protocol payload. See :ref:`Proxy
                                                   Protocol <proxy-protocol>` for more information on Proxy Protocol and how it is
                                                   configured for |TS|.

                                                   Note that only one of the ``{inbound_local_port}`` and ``{proxy_protocol_port}`` literal
                                                   strings can be specified. The match group number can be used in combination with either
                                                   one of those.

                                                   The destination must name a host, so it cannot be empty or left out after the key. If
                                                   it names a port, the port must be a number from 1 to 65535 with no leading zero,
                                                   ``{inbound_local_port}``, ``{proxy_protocol_port}``, or
                                                   a match group such as ``$1``. Digits before a match group must themselves be such a
                                                   number, so ``4$1`` is accepted but ``0$1`` and ``70000$1`` are not. A match group, in
                                                   the host or the port, is ``$`` and one digit that names a ``*`` in a wildcard
                                                   ``fqdn``, such as ``$1`` for ``*.example.com``, followed by ``.``, ``:`` or the end of
                                                   the destination. Groups above ``$9`` are not supported, and a ``$`` that does not
                                                   start a match group is refused. A port template must be the whole port, and cannot
                                                   appear anywhere else in the destination. An IPv6 address with a port goes in brackets,
                                                   with the port after ``]:``, such as ``[::1]:443``. Any other destination, such as
                                                   ``:443``, ``backend:443x``, ``backend:0443``, ``backend:99999``,
                                                   ``backend{inbound_local_port}``, ``[::1]443``, ``$2.backend`` for ``*.example.com`` or
                                                   ``back$end``, stops |TS| at startup. On a reload of :file:`sni.yaml` it fails the
                                                   reload, and |TS| keeps the previous configuration.

                                                   A destination filled in from a match group is checked for each connection. It must
                                                   keep the shape it was configured with: ``$1`` filled in as ``10.0.0.1:22`` gains a
                                                   port, and ``127.0.0.1:$1`` filled in as ``127.0.0.1:1:2`` loses one. If the filled-in
                                                   destination changes shape, names no host, or has a port that is not a number from 1
                                                   to 65535 with no leading zero, |TS| fails the TLS handshake.

                                                   For each of these tunnel targets, unless the port is explicitly specified in the target
                                                   (e.g., if the port is derived from the Proxy Protocol header), the port must be
                                                   specified in the :ts:cv:`proxy.config.http.connect_ports` configuration in order for
                                                   the tunnel to succeed.

                                                   The destination address is also subject to outbound :file:`ip_allow.yaml` policy. The
                                                   default :file:`ip_allow.yaml` denies ``CONNECT`` tunnels to unspecified, loopback,
                                                   private, link-local, and IPv4-mapped IPv6 destination addresses. To
                                                   intentionally tunnel to one of those ranges, add an explicit outbound allow rule
                                                   before the default deny rule.

forward_route                            Inbound   Destination as an FQDN and port, separated by a colon ``:``. The destination
                                                   follows the same rules as for ``tunnel_route``.

                                                   This is similar to tunnel_route, but it terminates the TLS connection and forwards the
                                                   decrypted traffic. |TS| will not interpret the decrypted data, so the contents do not
                                                   need to be HTTP.
                                                   The upstream destination is subject to outbound :file:`ip_allow.yaml` policy before
                                                   |TS| opens the connection.

partial_blind_route                      Inbound   Destination as an FQDN and port, separated by a colon ``:``. The destination
                                                   follows the same rules as for ``tunnel_route``.

                                                   This is similar to forward_route in that |TS| terminates the incoming TLS connection.
                                                   In addition partial_blind_route creates a new TLS connection to the specified origin.
                                                   It does not interpret the decrypted data before passing it to the origin TLS
                                                   connection, so the contents do not need to be HTTP.
                                                   The upstream destination is subject to outbound :file:`ip_allow.yaml` policy before
                                                   |TS| opens the connection.

tunnel_alpn                              Inbound   List of ALPN Protocol Ids for Partial Blind Tunnel.

                                                   ATS negotiates application protocol with the client on behalf of the origin server.
                                                   This only works with ``partial_blind_route``.

server_max_early_data                    Inbound   Specifies the maximum amount of early data in bytes that is permitted to be sent on a single connection.

                                                   If not specified, the value of :ts:cv:`proxy.config.ssl.server.max_early_data` is used.
======================================== ========= ========================================================================================

Pre-warming TLS Tunnel
----------------------

=============================== ========================================================================================
Key                             Meaning
=============================== ========================================================================================
tunnel_prewarm                  Override :ts:cv:`proxy.config.tunnel.prewarm.enabled` in records.yaml. A destination
                                whose host or port is filled in for each connection, from a match group or a port
                                template, is not pre-warmed.

tunnel_prewarm_srv              Enable SRV record lookup on pre-warming. Default is ``false``.

tunnel_prewarm_rate             Rate of how many connections to pre-warm. Default is ``1.0``.

tunnel_prewarm_min              Minimum number of pre-warming queue size (per thread). Default is ``0``.

tunnel_prewarm_max              Maximum number of pre-warming queue size (per thread). Default is ``-1`` (unlimited).

tunnel_prewarm_connect_timeout  Timeout for TCP/TLS handshake (in seconds).

tunnel_prewarm_inactive_timeout Inactive timeout for connections in the pool (in seconds).
=============================== ========================================================================================

Client verification, via ``verify_client``, corresponds to setting
:ts:cv:`proxy.config.ssl.client.certification_level` for this connection as noted below.

:code:`NONE` -- ``0``
   Do not request a client certificate, ignore it if one is provided.

:code:`MODERATE` - ``1``
   Request a client certificate and do verification if one is provided. The connection is denied if the verification of the client provided certificate fails.
:code:`STRICT` - ``2``
   Request a client certificate and require one to be provided and verified.
   If the verification fails the failure is logged to :file:`diags.log` and the connection is
   denied.

Upstream (server) verification, via ``verify_server_policy`` and ``verify_server_properties``, is similar to client verification
except there is always an upstream certificate. This is equivalent to setting
:ts:cv:`proxy.config.ssl.client.verify.server.policy` and :ts:cv:`proxy.config.ssl.client.verify.server.properties` for this connection.

``verify_server_policy`` specifies how |TS| will enforce the server certificate verification.

:code:`DISABLED`
   Do not verify the upstream server certificate.

:code:`PERMISSIVE`
   Do verification of the upstream certificate but do not enforce. If the verification fails the
   failure is logged in :file:`diags.log` but the connection is allowed.

:code:`ENFORCED`
   Do verification of the upstream certificate. If verification fails, the failure is
   logged in :file:`diags.log` and the connection is denied.

In addition ``verify_server_properties`` specifies what |TS| will check when performing the verification.

:code:`NONE`
  Do not check anything in the standard |TS| verification routine.  Rely entirely on the ``TS_SSL_VERIFY_SERVER_HOOK`` for evaluating the origin's certificate.

:code:`SIGNATURE`
  Check the signature of the origin certificate.

:code:`NAME`
  Verify that the SNI is in the origin certificate.

  The subject alternative name (SAN) extension is authoritative: if the origin certificate presents any
  ``dNSName`` or ``iPAddress`` SAN, the SNI must match one of them and the Common Name is not consulted.
  The Common Name is only used for a certificate that presents no such SAN. A certificate whose SNI match
  comes solely from its Common Name is therefore rejected, and logs ``SNI (%s) not in certificate`` to
  :file:`diags.log`. Note that |TS| compares the SNI as a name, so an origin certificate must carry a
  ``dNSName`` SAN even when the SNI is an IP address literal.

:code:`ALL`
  Verify both the signature and the SNI in the origin certificate.


If ``verify_server_rpk_ca`` or :ts:cv:`proxy.config.ssl.client.CA.rpk.filename` is set and the next
hop authenticates with a raw public key rather than a certificate, neither the certificate chain
check nor ``verify_server_properties``'s :code:`NAME` check has anything to act on -- a raw public
key has no issuer or subject alternative name -- so matching the offered key against the set that
applies (a per-transaction override of the record if there is one, else ``verify_server_rpk_ca``
if set, else the record) takes the place of both.
``verify_server_policy`` still governs whether a key that is not in the trusted set is fatal,
exactly as for a failed certificate check. Since raw public keys are negotiated alongside X.509
rather than instead of it, this only applies when the next hop actually offers one; a next hop that
does not support RFC 7250 falls back to a normal certificate exchange, and the usual certificate
checks apply.

Replacing the file ``verify_server_rpk_ca`` or the record names and running
:option:`traffic_ctl config reload` takes effect for requests that follow. An origin connection
taken from the session pool, or an HTTP/2 connection shared with
requests that waited for it to open, carries a request verified under :code:`ENFORCED` only while
the set that request would pin still contains the key the connection presented. Adding a key for
rotation keeps existing connections, while removing a key retires the connections that presented it.
Such a connection accepted under :code:`PERMISSIVE` despite a failed check, such as a key outside
the set or a rejection by a ``TS_SSL_VERIFY_SERVER_HOOK`` plugin, never carries a request verified
under :code:`ENFORCED`, even after a reload adds its key to the set. Neither does one opened under
:code:`DISABLED`. A request verified under :code:`PERMISSIVE` would accept the key in a new
handshake anyway, so it may use the connection either way. These checks do not cover a server
session kept with its client connection, such as a private session, or an HTTP/1.1 connection
handed to a request that waited for it to open; both are reused as they are for a certificate.
Cached TLS sessions are keyed on the whole set, so any change to it makes the next connection to
that next hop a full handshake. Requests already in progress on an existing connection are not
interrupted.

If ``tunnel_route`` is specified, none of the certificate verification will be done because the TLS
negotiation will be tunneled to the upstream target, making those values irrelevant for that
configuration item. This option is explained in more detail in :ref:`sni-routing`.

Examples
========

Disable HTTP/2 for ``no-http2.example.com``.

.. code-block:: yaml

   sni:
   - fqdn: no-http2.example.com
     http2: off

Offer a raw public key (RFC 7250) alongside the certificate when connecting to
``parent.example.com``, and pin the exact key it must present. The connection falls back to a
normal certificate exchange if ``parent.example.com`` does not (yet) support raw public keys --
the expected state throughout a rolling upgrade of that next hop, not a failure.

.. code-block:: yaml

   sni:
   - fqdn: parent.example.com
     client_rpk_enabled: true
     verify_server_rpk_ca: parent-rpk-trusted.pem
     verify_server_policy: ENFORCED

Require client certificate verification for ``foo.com`` and any server name ending with ``.yahoo.com``. Therefore, client
request for a server name ending with yahoo.com (e.g., def.yahoo.com, abc.yahoo.com etc.) will cause |TS| require and verify
the client certificate.

For ``foo.com``, if the user agent sets the host header to foo.com but the SNI to some other value, |TS| will warn about the
mismatch but continue to process the request.  Mismatches for the other domains will cause |TS| to warn and return 403.

|TS| will allow a client certificate to be provided for ``example.com`` and if it is, |TS| will require the
certificate to be valid.

.. code-block:: yaml

   sni:
   - fqdn: example.com
     verify_client: MODERATE
   - fqdn: 'foo.com'
     verify_client: STRICT
     host_sni_policy: PERMISSIVE
   - fqdn: '*.yahoo.com'
     verify_client: STRICT

Disable outbound server certificate verification for ``trusted.example.com`` and require a valid
client certificate.

.. code-block:: yaml

   sni:
   - fqdn: trusted.example.com
     verify_server_policy: DISABLED
     verify_client: STRICT

Use FQDN captured group to match in ``tunnel_route``.

.. code-block:: yaml

   sni:
   - fqdn: '*.foo.com'
     tunnel_route: '$1.myfoo'

FQDN ``some.foo.com`` will match and the captured string will be replaced in the ``tunnel_route`` which will end up being
``some.myfoo``.

Establish a blind tunnel to the backend server, connecting to the server's port with the destination port specified
in the Proxy Protocol from the inbound connection. Remember to add any expected values for ``{proxy_protocol_port}`` to
the :ts:cv:`proxy.config.http.connect_ports` list.

.. code-block:: yaml

   sni:
   - fqdn: tunnel-pp.example.com
     tunnel_route: my.backend.example.com:{proxy_protocol_port}

See Also
========

:ref:`sni-routing`
