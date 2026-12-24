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
.. default-domain:: cpp

.. _admin-logging-formats:

Formatting Log Files
********************

This section covers the creation of logging formats. All but a few logging
output related settings in |TS| are performed in :file:`logging.yaml` and
consulting the documentation for that file is recommended in addition to this
section. Any configurations or settings performed outside that file will be
clearly noted.

.. _admin-logging-defining-format:

Defining Formats
================

Logging formats in |TS| are defined by editing :file:`logging.yaml`
and adding new format entries for each format you wish to define. The syntax is
fairly simple: every format must contain a ``Format`` attribute, which is the
string defining the contents of each line in the log, and may also contain an
optional ``Interval`` attribute defining the log aggregation interval for
any logs which use the format (see :ref:`admin-logging-type-summary` for more
information). It may also contain an optional ``escape`` attribute defining the
escape of log fields. Possible values for ``escape`` are ``json``, ``hex``, or
``none``. ``hex`` writes the bytes below ``0x20``, ``"``, ``\`` and the bytes
``0x7f`` and above as ``\xHH``. When ``escape`` is not specified, the fields
whose values are supplied by a peer (``cssn``, ``ppa``, ``pptc``, ``pptv`` and ``pptg``)
are escaped as if ``hex`` were specified, and the other fields are written as
they are. Specify ``escape: none`` to write these fields as they are. ``escape``
applies when a log is written as text, so a binary log keeps the original bytes,
up to the first NUL.
``traffic_logcat`` does not use ``escape``. It converts a binary log as if
``escape`` were not specified, or with ``--json``, escapes every string as JSON.
``escape`` does not apply to fields registered by plugins.

The return value from the ``format`` function is the log format object which
may then be supplied to the appropriate ``log.*`` functions that define your
logging destinations.

A very simple example, which contains only the timestamp of when the event began
and the canonical URL of the request, would look like:

.. code:: yaml

   formats:
   - name: myformat
     format: '%<cqtq> %<cauc>'


You may include as many custom field codes as you wish. The full list of codes
available can be found in :ref:`admin-logging-fields`. You may also include
any literal characters in your format. For example, if we wished to separate
the timestamp and canonical URL in our customer format above with a slash
instead of a space, or even a slash surrounded by spaces, we could do so by
just adding the desired characters to the format string:

.. code:: yaml

   formats:
   - name: myformat
     format: '%<cqtq> / %<cauc>'

You may define as many custom formats as you wish. To apply changes to custom
formats, you will need to run the command :option:`traffic_ctl config reload`
after saving your changes to :file:`logging.yaml`.

.. _admin-logging-fields:

Log Fields
==========

The following sections detail all the available |TS| logging fields, broken
down into the following broad categories for (hopefully) easier reference:

- :ref:`admin-logging-fields-auth`
- :ref:`admin-logging-fields-cache`
- :ref:`admin-logging-fields-txn`
- :ref:`admin-logging-fields-content-type`
- :ref:`admin-logging-fields-hierarchy`
- :ref:`admin-logging-fields-headers`
- :ref:`admin-logging-fields-methods`
- :ref:`admin-logging-fields-ids`
- :ref:`admin-logging-fields-lengths`
- :ref:`admin-logging-fields-network`
- :ref:`admin-logging-fields-plugin`
- :ref:`admin-logging-fields-proto`
- :ref:`admin-logging-fields-request`
- :ref:`admin-logging-fields-ssl`
- :ref:`admin-logging-fields-status`
- :ref:`admin-logging-fields-tcp`
- :ref:`admin-logging-fields-time`
- :ref:`admin-logging-fields-urls`

Individual log fields are used within a log format string by enclosing them in
angle brackets and prefixing with a percent sign. For example, to use the log
field cqhl_ (the length in bytes of the client request headers), you
would do the following::

    Format = '%<cqhl>'

Literal characters may be used, but they must be outside the log fields'
placeholders, as so::

    Format = 'Client Header Length (bytes): %<cqhl>'

You may combine many fields into a single format string (logs wouldn't be very
useful if you couldn't). Some fields do require a little extra treatment, which
is noted clearly in their descriptions below. This affects, primarily, those
fields which provide access to HTTP header values as you need to specify which
header's value you wish to appear in the log data. For these, the header name
is noted inside the angle brackets, before the log field name, and are
enclosed within a curly braces pair. For example, to include the value of the
Age header from an origin server response you would do::

    Format = '%<{Age}ssh>'

.. _admin-logging-fields-auth:

Authentication
~~~~~~~~~~~~~~

.. _caun:

These log fields provide access to various details of a client or proxy's
means of request authentication to their destination (whether it be the client
request to a proxy server, or the proxy server's request to an origin).

===== ============== ==========================================================
Field Source         Description
===== ============== ==========================================================
caun  Client Request Authentication User name as a result of the RFC931/ident
                     lookup for the client-provided name.
===== ============== ==========================================================

.. _admin-logging-fields-cache:

Cache Details
~~~~~~~~~~~~~

.. _cluc:
.. _crc:
.. _crsc:
.. _chm:
.. _ckh:
.. _cwr:
.. _cwtr:
.. _crra:
.. _cwra:
.. _cccs:
.. _cfl:
.. _cca:

These log fields reveal details of the |TS| proxy interaction with its own
cache while attempting to service incoming client requests.

===== ============== ==========================================================
Field Source         Description
===== ============== ==========================================================
cluc  Client Request Cache Lookup URL, also known as the :term:`cache key`,
                     which is the canonicalized version of the client request
                     URL.
ckh   Proxy Cache    Cache Key Hash. The base64-encoded cryptographic hash of the
                     effective cache key used for cache lookup and storage. This
                     is the actual key used to index cache objects. Empty
                     (``-``) when no cache lookup was performed.
crc   Proxy Cache    Cache Result Code. The result of |TS| attempting to obtain
                     the object from cache; :ref:`admin-logging-cache-results`.
crsc  Proxy Cache    Cache Result Sub-Code. More specific code to complement the
                     Cache Result Code.
chm   Proxy Cache    Cache Hit-Miss status. Specifies the level of cache from
                     which this request was served by |TS|. Currently supports
                     only RAM (``HIT_RAM``), disk (``HIT_DISK``) and Read While Write (``HIT_RWW``).
                     HIT_RWW could imply either HIT_RAM or HIT_DISK.
cwr   Proxy Cache    Cache Write Result. Specifies the result of attempting to
                     write to cache: not relevant (``-``), no cache write
                     (``WL_MISS``), write interrupted (``INTR``), error while
                     writing (``ERR``), or cache write successful (``FIN``).
cwt   Proxy Cache    Cache Write Transform Result.
crra  Proxy Cache    Cache read retry attempts to read the object from cache.
cwra  Proxy Cache    Cache write retry attempts to write a fresh or updated
                     object to cache.
cccs  Proxy Cache    Cache collapsed connection success;
                     -1: collapsing was attempted but failed, request went upstream
                     0: collapsing was unnecessary
                     1: attempted to collapse and got a cache hit on subsequent read attempts

cfl   Proxy Cache    Freshness limit, in seconds, for an object served from or
                     written to cache. The limit is calculated from response
                     headers and the configured guaranteed and heuristic
                     lifetime bounds, unless a matching :file:`cache.config`
                     ``ttl-in-cache`` or ``revalidate`` rule overrides it. A
                     ``ttl-in-cache`` limit is compared against how long the
                     object has been in cache rather than against ``cca``. The
                     value is ``-1`` when not applicable, including when a
                     cache lookup hit is not served from cache.

cca   Proxy Cache    Current age, in seconds, of the cached object when served.
                     The age is calculated from the cached response metadata
                     and cache timing state. The value is ``-1`` when not
                     applicable.

===== ============== ==========================================================

.. _admin-logging-fields-txn:

Connections and Transactions
~~~~~~~~~~~~~~~~~~~~~~~~~~~~

.. _sca:
.. _surc:
.. _ssrc:
.. _sstc:
.. _ccid:
.. _ctid:
.. _ctpw:
.. _ctpd:

The following log fields are used to list various details of connections and
transactions between |TS| proxies and origin servers.

===== ============== ==================================================================
Field Source         Description
===== ============== ==================================================================
sca   Proxy          Number of attempts within the current transaction by |TS|
                     in connecting to the origin server.
surc  Proxy          Parent unavailable retry count within the current transaction by |TS|.
ssrc  Proxy          Parent simple server retry count within the current transaction by |TS|.
sstc  Proxy          Number of transactions between the |TS| proxy and the origin
                     server from a single session. Any value greater than zero
                     indicates connection reuse.
ccid  Client Request Client Connection ID, a non-negative number for a connection,
                     which is different for all currently-active connections to
                     clients.
ctid  Client Request Client Transaction ID, a non-negative number for a transaction,
                     which is different for all currently-active transactions on the
                     same client connection.  For client HTTP/2 transactions, this
                     value is the stream ID for the transaction.
ctpw  Client Request Client Transaction Priority Weight, the priority weight for the
                     underlying HTTP/2 protocol.
ctpd  Client Request Client Transaction Priority Dependence, the transaction ID that
                     the current transaction depends on for HTTP/2 priority logic.
===== ============== ==================================================================

.. _admin-logging-fields-content-type:

Content Types
~~~~~~~~~~~~~

.. _psct:

Log fields used to reveal the HTTP content types in effect for transactions.

===== ====================== ==================================================
Field Source                 Description
===== ====================== ==================================================
psct  Origin Server Response Content type of the document obtained by |TS| from
                             the origin server response.
===== ====================== ==================================================

.. _admin-logging-fields-error-code:

Error Code
~~~~~~~~~~

.. _crec:
.. _ctec:

The log fields of error code which is triggered session close or
transaction close. The first byte of this field indicates that the error
code is session level (``S``) or transaction level (``T``).
When no error code is received or transmitted, these fields are ``-``.
For HTTP/2, error code are described in RFC 7540 section 7.

===== =============== =========================================================
Field Source          Description
===== =============== =========================================================
crec  Client Request  Error code in hex which |TS| received
ctec  Client Response Error code in hex which |TS| transmitted
===== =============== =========================================================

.. _admin-logging-fields-hierarchy:

Hierarchical Proxies
~~~~~~~~~~~~~~~~~~~~

.. _phr:

The log fields detail aspects of transactions involving hierarchical caches.

===== ====== ==================================================================
Field Source Description
===== ====== ==================================================================
phr   Proxy  Proxy Hierarchy Route. Specifies the route through configured
             hierarchical caches used to retrieve the object.
===== ====== ==================================================================

.. _admin-logging-fields-headers:

HTTP Headers
~~~~~~~~~~~~

.. _cqh:
.. _pqh:
.. _psh:
.. _ssh:
.. _cssh:
.. _ecqh:
.. _epqh:
.. _epsh:
.. _essh:
.. _ecssh:
.. _cqah:
.. _pqah:
.. _psah:
.. _ssah:
.. _cssah:

The following log tables provide access to the values of specified HTTP headers
from each phase of the transaction lifecycle. Unlike many of the other log
fields, these require a little extra notation in the log format string, so that
|TS| knows the individual HTTP header from which you aim to extract a value for
the log entry.

This is done by specifying the name of the HTTP header in curly braces, just
prior to the log field's name, as so::

    Format = '%<{User-agent}cqh>'

The above would insert the User Agent string from the client request headers
into your log entry (or ``-`` if no such header was present).

Header fields can also be chained with a fallback operator, ``??``, when you want
the log to use the first header that exists among n headers. For example::

    Format = '%<{x-primary-id}cqh??{x-secondary-id}cqh??{x-tertiary-id}cqh>'

|TS| evaluates the candidates from left to right and logs the first header that
exists. If none of the headers exist, |TS| logs ``-`` by default. A header that
exists but has an empty value is considered present, so |TS| logs the empty
value instead of falling back. So in the example above, the value of
x-primary-id of the client request is logged if it exists, otherwise the value
of x-secondary-id is logged if it exists, otherwise ``-`` is logged if neither
of the headers is present.

The final log field in the chain can be a non-header log field whose value
specifies the final fallback in the chain. This symbol is used only after all
the previous header candidates in the chain are missing. For example::

    Format = '%<{x-remote-ip}cqh??chi>'

In this case, the value of the x-remote-ip HTTP header field is logged if that
client request header exists. Otherwise, |TS| logs the value of ``chi``, the IP
address of the client host.

The final non-HTTP header log field must be the last term in the chain, so
forms like ``%<chi??{x-id}cqh>`` are invalid.

Alternatively, you can provide an explicit quoted default literal as the final
term in the chain to use instead of the default ``-`` literal::

    Format = '%<{x-primary-id}cqh??{x-secondary-id}cqh??"missing-id">'

If none of the headers exist, |TS| logs the default literal instead,
``missing-id`` in this case. The default literal must be quoted and must be the
last term in the chain. Also, final non-header log fields and final default
string literals cannot be used together. Thus forms like
'%<{x-remote-ip}cqh??chi??"missing-id">' are invalid.


Slices apply to each candidate in the fallback chain individually::

    Format = '%<{x-primary-id}cqh[0:8]??{x-secondary-id}cqh[0:16]>'

This is also true of non-header log fields. That is, if the final log field
supports slicing, its own slice is preserved as usual::

    Format = '%<{x-remote-ip}cqh??pqup[0:8]>'

===== ====================== ==================================================
Field Source                 Description
===== ====================== ==================================================
cqh   Client Request         Logs the value of the named header from the
                             client's request to the |TS| proxy.
pqh   Proxy Request          Logs the value of the named header from the |TS|
                             proxy's request to the origin server.
psh   Proxy Response         Logs the value of the named header from the |TS|
                             proxy's response to the client.
ssh   Origin Response        Logs the value of the named header from the origin
                             server's response to the proxy.
cssh  Cached Origin Response Logs the value of the named header from the
                             *cached* origin server response.
===== ====================== ==================================================

Each of these also includes a URI-encoded variant, which replaces various
characters in the string with entity encodings - rendering them safe for use in
URL path components or query parameters. The variants' names follow the pattern
of the origin field named prefixed with ``e``, as shown here:

============== ===================
Original Field URL-Encoded Variant
============== ===================
cqh            ecqh
pqh            epqh
psh            epsh
ssh            essh
cssh           ecssh
============== ===================

It is also possible to log all of the headers in a transaction message with a
single field.  For each original field, there is a variant which ends in
``ah`` rather than ``h``, as shown here:

============== ===================
Original Field All Headers Variant
============== ===================
cqh            cqah
pqh            pqah
psh            psah
ssh            ssah
cssh           cssah
============== ===================

No particular header is specified when using these variants, for example::

    Format = '%<cqah>'

The output generated by these fields has the pattern::

    {{{tag1}:{value1}}{{tag2}:{value2}}...}

(The size of some messages may exceed internal buffer capacity.  This may
result in the value of the last header being truncated, in which case, the
value will end with ``...}``.  This may also result in the omission of
entire tag/value pairs.)

.. _admin-logging-fields-methods:

HTTP Methods
~~~~~~~~~~~~

.. _cqhm:

These fields are used to log information about the HTTP methods/verbs used by
requests.

===== ============== ==========================================================
Field Source         Description
===== ============== ==========================================================
cqhm  Client Request HTTP method used in the client request to the |TS| proxy
                     (e.g. ``GET``, ``POST``, etc.).
===== ============== ==========================================================

.. _admin-logging-fields-ids:

Identifiers
~~~~~~~~~~~

.. _crid:
.. _cruuid:
.. _puuid:
.. _psfid:

Logging fields used to obtain various unique identifiers for transactions or
objects.

====== ============== =========================================================
Field  Source         Description
====== ============== =========================================================
crid   Client Request Sequence number of the current client request. Resets to
                      ``0`` on every |TS| restart.
cruuid Client Request UUID of the current client request; generated by
                      concatenating the puuid_ and crid_ field values.
puuid  Proxy Server   UUID for the currently running :program:`traffic_server`
                      process. Regenerated on every |TS| startup.
psfid  Proxy Server   The Base64 encoded snowflake ID for the currently running
                      :program:`traffic_server` process. Regenerated on every
                      |TS| startup.
====== ============== =========================================================

.. _admin-logging-fields-lengths:

Lengths and Sizes
~~~~~~~~~~~~~~~~~

.. _cqcl:
.. _cqhl:
.. _cqql:
.. _cqqtl:
.. _csscl:
.. _csshl:
.. _cssql:
.. _fsiz:
.. _pqcl:
.. _pqhl:
.. _pqql:
.. _pscl:
.. _pshl:
.. _psql:
.. _psqtl:
.. _sscl:
.. _sshl:
.. _ssql:

These log fields are used to obtain various lengths and sizes of transaction
components (headers, content bodies, etc.) between clients, proxies, and
origins. Unless otherwise noted, all lengths are in bytes.

===== ====================== ==================================================
Field Source                 Description
===== ====================== ==================================================
cqcl  Client Request         Client request content length, in bytes.
cqhl  Client Request         Client request header length, in bytes.
cqql  Client Request         Client request header and content length combined,
                             in bytes.
cqqtl Client Request         Same as cqql_, but for the first transaction on a
                             TLS connection, also includes TLS handshake bytes
                             received from the client. Note that this metric
                             may not always be 100% accurate.
csscl Cached Origin Response Content body length from cached origin response.
csshl Cached Origin Response Header length from cached origin response.
cssql Cached Origin Response Content and header length from cached origin
                             response.
fsiz  Origin                 Size of the file as seen by the origin server.
pqcl  Proxy Request          Content body length of the |TS| proxy request to
                             the origin server.
pqhl  Proxy Request          Header length of the |TS| proxy request to the
                             origin server.
pqql  Proxy Request          Content body and header length combined, of the
                             |TS| request to the origin server.
pscl  Proxy Response         Content body length of the |TS| proxy response.
pshl  Proxy Response         Header length of the |TS| response to client.
psql  Proxy Response         Content body and header length combined of the
                             |TS| response to client.
psqtl Proxy Response         Same as psql_, but for the first transaction on a
                             TLS connection, also includes TLS handshake bytes
                             sent to the client. Note that this metric may not
                             always be 100% accurate.
sscl  Origin Response        Content body length of the origin server response
                             to |TS|.
sshl  Origin Response        Header length of the origin server response.
ssql  Origin Response        Content body and header length combined of the
                             origin server response to |TS|.
===== ====================== ==================================================

.. _admin-logging-fields-network:

Network Addresses, Ports, and Interfaces
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

.. _chi:
.. _chih:
.. _chiv:
.. _hii:
.. _hiih:
.. _chp:
.. _php:
.. _pqsi:
.. _pqsp:
.. _shi:
.. _shn:
.. _nhi:
.. _nhp:

The following log fields are used to log details of the network (IP) addresses,
incoming/outgoing ports, and network interfaces used during transactions.

===== ============== ==========================================================
Field Source         Description
===== ============== ==========================================================
chi   Client         IP address of the client's host. If :ref:`Proxy Protocol <proxy-protocol>`
                     is configured with the pp-clnt flag, this represents the proxy protocol SRC IP address, otherwise
                     the IP is that of the connected peer.
chih  Client         IP address of the client's host, in hexadecimal.
chiv  Client         IP address of the client's host verified by a plugin. If not available,
                     ``chi`` is used.
rchi  Remote Client  This is alway the IP address of the inbound remote peer.
rchh  Remote Client  The IP address of the inbound remote peer in hexadecimal.
hii   Proxy          IP address for the proxy's incoming interface (to which
                     the client connected).
hiih  Proxy          IP address for the proxy's incoming interface (to which
                     the client connected), in hexadecimal.
chp   Client         Port number of the client's host.
rchp  Remote Client  Port number of the inbound remote peer.
php   Proxy Response TCP port number from which |TS| serviced the request.
pqsi  Proxy Request  IP address from which |TS| issued the proxy request to the
                     origin server. Cache hits will result in a value of ``0``.
pqsp  Proxy Request  Port number from which |TS| issued the proxy request to
                     the origin server. Cache hits will yield a value of ``0``.
shi   Origin Server  IP address resolved via DNS by |TS| for the origin server.
                     For hosts with multiple IP addresses, the address used by
                     |TS| for the connection will be reported. See note below
                     regarding misleading values from cached documents.
shn   Origin Server  Host name of the origin server.
nhi   Origin Server  Destination IP address of next hop
nhp   Origin Server  Destination port of next hop
ppv   Proxy Protocol Proxy Protocol Version used (if any) between the Load Balancer
      Version        and |TS|
pps   Proxy Protocol Source IP received via Proxy Protocol context from the LB to
      Source IP      the |TS|
ppd   Proxy Protocol Destination IP received via Proxy Protocol context from the LB
      Dest IP        to the |TS|
ppa   Proxy Protocol The Authority TLV from Proxy Protocol context from the LB
      Authority      to the |TS|
pptc  Proxy Protocol The TLS cipher from Proxy Protocol context from the LB
      TLS Cipher     to the |TS|
pptv  Proxy Protocol The TLS version from Proxy Protocol context from the LB
      TLS version    to the |TS|
pptg  Proxy Protocol The TLS group from Proxy Protocol context from the LB
      TLS group      to the |TS|
===== ============== ==========================================================

.. note::

    This can be misleading for cached documents. For example: if the first
    request was a cache miss and came from *IP1* for server *S* and the second
    request for server *S* resolved to *IP2* but came from the cache, then the
    log entry for the second request will show *IP2*.

.. _admin-logging-fields-plugin:

Plugin Details
~~~~~~~~~~~~~~

.. _piid:
.. _pitag:
.. _cqint:

Logging fields which may be used to obtain details of plugins involved in the
transaction.

===== ================ ============================================================
Field Source           Description
===== ================ ============================================================
piid  Proxy Plugin     Plugin ID for the current transaction. This is set for
                       plugin driven transactions via
                       :func:`TSHttpConnectWithPluginId`. or
                       :func:`TSHttpConnectPlugin`.
pitag Proxy Plugin     Plugin tag for the current transaction. This is set for
                       plugin driven transactions via
                       :func:`TSHttpConnectWithPluginId`. or
                       :func:`TSHttpConnectPlugin`.
cqint Client Request   If a request was generated internally (via a plugin), then
                       this has a value of ``1``, otherwise ``0``. This can be
                       useful when tracking internal only requests, such as those
                       generated by the ``authproxy`` plugin.
===== ================ ============================================================

.. _admin-logging-fields-proto:

Protocols and Versions
~~~~~~~~~~~~~~~~~~~~~~

.. _cqpv:
.. _csshv:
.. _sshv:

These logging fields may be used to determine which protocols and/or versions
were in effect for a given event.

===== ===================== ===================================================
Field Source                Description
===== ===================== ===================================================
cqpv  Client Request        Client request protocol and version.
sqpv  Proxy Request         Origin negotiated protocol and version
csshv Cached Proxy Response Origin server's HTTP version from cached version of
                            the document in |TS| proxy cache.
sshv  Origin Response       Origin server's response HTTP version.
===== ===================== ===================================================

.. _admin-logging-fields-request:

Request Details
~~~~~~~~~~~~~~~

The following logging fields show the details of the actual HTTP request and can be used in combination to reproduce a client request line (e.g. ``GET http://www.company.com HTTP/1.0``).

===== ============== ==========================================================
Field Source         Description
===== ============== ==========================================================
cqhm  Client Request HTTP method used in the client request to the |TS| proxy
                     (e.g. ``GET``, ``POST``, etc.).
pqu   Proxy Request  URL of the proxy request from |TS| to the origin. If a
                     remap rule is used (:file:`remap.config`), the original
                     client URL is replaced with the URL in the target of the
                     remap rule.
cqpv  Client Request Client request protocol and version.
===== ============== ==========================================================

.. _admin-logging-fields-ssl:

SSL / Encryption
~~~~~~~~~~~~~~~~

.. _cssn:
.. _cscert:
.. _cqssl:
.. _cqssr:
.. _cqssrt:
.. _cqssv:
.. _cqssc:
.. _cqssu:
.. _cqssg:
.. _cqssig:
.. _cqssin:
.. _cqssa:
.. _cthbr:
.. _cthbt:
.. _cthb:
.. _pqssl:
.. _pqssr:
.. _pqssv:
.. _pqssc:
.. _pqssg:
.. _pscert:

Fields which expose the use, or lack thereof, of specific SSL and encryption
features.

====== ============== ==========================================================
Field  Source         Description
====== ============== ==========================================================
cssn   Client TLS     SNI server name in client Hello message in TLS handshake.
       Hello          If no server name present in Hello, or the transaction
                      was not over TLS (over TCP), this field will contain
                      ``-``.
cscert Client Request 1 if |TS| requested certificate from client during TLS
                      handshake. 0 otherwise.
cqssl  Client Request SSL client request status indicates if this client
                      connection is over SSL.
cqssr  Client Request SSL session resumption status; indicates whether the
                      current request was resumed from a previous SSL session
                      and avoided a full TLS handshake. Resumption may have
                      been via a server side session cache or via a TLS session
                      ticket, see cqssrt_ for the resumption type.
cqssrt Client Request SSL resumption type; indicates the type of TLS session
                      resumption used for this request. 0 for no resumption,
                      1 for server session cache resumption, 2 for TLS session
                      ticket resumption.
cqssv  Client Request SSL version used to communicate with the client.
cqssc  Client Request SSL Cipher used by |TS| to communicate with the client.
cqssu  Client Request SSL Elliptic Curve used by |TS| to communicate with the
                      client when using an ECDHE cipher. The plan is to deprecate
                      this in the 11.0 release. Use cqssg instead.
cqssg  Client Request SSL Group used by |TS| to communicate with the client.
                      This field is only applicable when building |TS| against
                      OpenSSL 3.2 or later or a version of BoringSSL that
                      supports querying group names.
cqssig Client Request TLS signature schemes offered by the client, rendered as
                      dash-separated decimal IANA code points in wire order.
                      RFC 8701 GREASE values are omitted. This field contains
                      ``-`` when the client does not send the extension or the
                      TLS library cannot expose it.
cqssin Client Request TLS signature scheme used by |TS| to authenticate the
                      handshake, rendered as a decimal IANA code point. When the
                      TLS library does not expose the exact scheme, |TS| derives
                      it from the signature type, digest, shared algorithm list,
                      and certificate key. If these do not identify a unique
                      scheme, this field contains ``-``. Resumed sessions always
                      contain ``-`` because they do not create a new handshake
                      signature, as do handshakes that use static RSA key
                      exchange, which authenticate the server with the
                      certificate alone.
cqssa  Client Request ALPN Protocol ID negotiated with the client.
cthbr  Client Request TLS handshake bytes received from the client. This is the
                      number of bytes read from the client during the TLS
                      handshake. Populated for all transactions on a TLS connection,
                      including reused connections.
cthbt  Client Request TLS handshake bytes sent to the client. This is the number
                      of bytes written to the client during the TLS handshake.
                      Populated for all transactions on a TLS connection,
                      including reused connections.
cthb   Client Request Total TLS handshake bytes (received + sent). This is the
                      sum of cthbr_ and cthbt_. Populated for all transactions
                      on a TLS connection, including reused connections.
pqssl  Proxy Request  Indicates whether the connection from |TS| to the origin
                      was over SSL or not.
pqssr  Proxy Request  0 if the connection from |TS| to the origin did a full TLS
                      handshake because no cached session was offered or the
                      origin declined it. 1 if it resumed a TLS session from
                      the origin session cache (see
                      :ts:cv:`proxy.config.ssl.origin_session_cache.enabled`),
                      avoiding a full TLS handshake.
pqssv  Proxy Request  SSL version used to communicate with the origin, such as
                      ``TLSv1.3``. Set for both new and reused origin
                      connections. ``-`` if the origin connection is not TLS.
pqssc  Proxy Request  SSL Cipher used by |TS| to communicate with the origin.
                      Set for both new and reused origin connections. ``-`` if
                      the origin connection is not TLS.
pqssg  Proxy Request  SSL Group used by |TS| to communicate with the origin,
                      such as ``X25519MLKEM768``. Set for both new and reused
                      origin connections. ``-`` if the origin connection is not
                      TLS or no group was negotiated. The same TLS library
                      requirements as cqssg_ apply.
pscert Proxy Request  1 if origin requested certificate from |TS| during TLS
                      handshake but no client certificate was defined. 2 if origin
                      requested certificate from |TS| during TLS handshake and a
                      client certificate was defined. 0 otherwise.
====== ============== ==========================================================

.. _admin-logging-fields-status:

Status Codes
~~~~~~~~~~~~

.. _cfsc:
.. _csssc:
.. _pfsc:
.. _prscs:
.. _pssc:
.. _sssc:
.. _prrp:

These log fields provide a variety of status codes, some numeric and some as
strings, relating to client, proxy, and origin transactions.

===== ===================== ===================================================
Field Source                Description
===== ===================== ===================================================
cfsc  Client Request        Finish status code specifying whether the client
                            request to |TS| was successfully completed
                            (``FIN``) or interrupted (``INTR``).
csssc Cached Proxy Response HTTP response status code of the origin server
                            response, as cached by |TS|.
pfsc  Proxy Request         Finish status code specifying whether the proxy
                            request from |TS| to the origin server was
                            successfully completed (``FIN``), interrupted
                            (``INTR``), or timed out (``TIMEOUT``).
prrp  Proxy Response        HTTP response reason phrase sent by |TS| proxy to the
                            client.
prscs Proxy Response        The identifying label for the entity (such as a plugin
                            name or component) that last set the HTTP status code
                            for the transaction. This is set via
                            :func:`TSHttpTxnStatusSet` with a ``setter`` parameter
                            or :func:`TSHttpHdrStatusSet` with a ``setter``
                            parameter. Shows ``-`` if no setter has been recorded.
                            ``ip_allow`` will be set if the :file:`ip_allow.yaml`
                            component denies the request.
pssc  Proxy Response        HTTP response status code sent by |TS| proxy to the
                            client.
sssc  Origin Response       HTTP response status code sent by the origin server
                            to the |TS| proxy.
===== ===================== ===================================================

.. _admin-logging-fields-tcp:

TCP Details
~~~~~~~~~~~

.. _cqtr:
.. _cqmpt:

The following logging fields reveal information about the TCP layer of client,
proxy, and origin server connections.

===== ============== ==========================================================
Field Source         Description
===== ============== ==========================================================
cqtr  Client Request TCP reused status of the connection between the client and
                     |TS| proxy, indicating whether the request was delivered
                     through an already established connection.
cqmpt Client Request Indicates the MPTCP state of the connection. ``-1`` means
                     MPTCP was not enabled on the listening port, whereas ``0``
                     and ``1`` indicates whether MPTCP was successfully
                     negotiated or not.
===== ============== ==========================================================

.. _admin-logging-fields-time:

Timestamps and Durations
~~~~~~~~~~~~~~~~~~~~~~~~

.. _cqtd:
.. _cqtn:
.. _cqtq:
.. _cqts:
.. _cqtt:
.. _crat:
.. _ms:
.. _msdms:
.. _mstsms:
.. _stms:
.. _stmsh:
.. _stmsf:
.. _sts:
.. _ttms:
.. _ttmsh:
.. _ttmsf:
.. _tts:

The logging fields expose a variety of timing related information about client,
proxy, and origin transactions. Variants of some of the fields provide timing
resolution of the same underlying detail in milliseconds and seconds (both
fractional and rounded-down integers). These variants are particularly useful
in accommodating the emulation of other HTTP proxy softwares' logging formats.

Other fields in this category provide variously formatted timestamps of
particular events within the current transaction (e.g. the time at which a
client request was received by |TS|).

====== ======================= =================================================
Field  Source                  Description
====== ======================= =================================================
cqtd   Client Request          Client request timestamp. Specifies the date of
                               the client request in the format ``YYYY-MM-DD``
                               (four digit year, two digit month, two digit day
                               - with leading zeros as necessary for the latter
                               two).
cqtn   Client Request          Client request timestamp in the Netscape
                               timestamp format.
cqtq   Client Request          The time at which the client request was received
                               expressed as fractional (floating point) seconds
                               since midnight January 1, 1970 UTC (epoch), with
                               millisecond resolution.
cqts   Client Request          Same as cqtq_, but as an integer without
                               sub-second resolution.
cqth   Client Request          Same as cqts_, but represented in hexadecimal.
cqtt   Client Request          Client request timestamp in the 24-hour format
                               ``hh:mm:ss`` (two digit hour, minutes, and
                               seconds - with leading zeros as necessary).
crat   Origin Response         Retry-After time in seconds if specified in the
                               origin server response.
ms     Proxy                   Timestamp in milliseconds of a specific milestone
                               for this request. See note below about specifying
                               which milestone to use.
msdms  Proxy                   Difference in milliseconds between the timestamps
                               of two milestones. See note below about
                               specifying which milestones to use.
mstsms Proxy                   Full milestone report in milliseconds as CSV.
                               See note below about what timestamps are used.
stms   Proxy-Origin Connection Time (in milliseconds) spent accessing the origin
                               server. Measured from the time the connection
                               between proxy and origin is established to the
                               time it was closed.
stmsh  Proxy-Origin Connection Same as stms_, but represented in hexadecimal.
stmsf  Proxy-Origin Connection Same as stms_, but in fractional (floating point)
                               seconds.
sts    Proxy-Origin Connection Same as stms_, but in integer seconds (no
                               sub-second precision).
ttms   Client-Proxy Connection Time in milliseconds spent by |TS| processing the
                               entire client request. Measured from the time the
                               connection between the client and |TS| proxy was
                               established until the last byte of the proxy
                               response was delivered to the client.
ttmsh  Client-Proxy Connection Same as ttms_, but represented in hexadecimal.
ttmsf  Client-Proxy Connection Same as ttms_, but in fraction (floating point)
                               seconds.
tts    Client Request          Same as ttms_, but in integer seconds (no
                               sub-second precision).
====== ======================= =================================================

.. note::

    Logging fields for transaction milestones require specifying which of the
    milestones to use. Similar to how header logging fields are used, these log
    fields take the milestone name(s) in between curly braces, immediately
    before the logging field name, as so::

        %<{Milestone field name}ms>
        %<{Milestone field name1-Milestone field name2}msdms>

    For more information on transaction milestones in |TS|, refer to the
    documentation on :func:`TSHttpTxnMilestoneGet`.

.. note::

   A full milestone report can be generated as a CSV string. The first field is
   the TLS handshake time, and the rest are milliseconds since
   ``TS_MILESTONE_SM_START``, or ``-1`` when a milestone was never set. Fields are:

      1. tls_handshake
      2. ua_begin
      3. ua_first_read
      4. ua_read_header_done
      5. cache_open_read_begin
      6. cache_open_read_end
      7. cache_open_write_begin
      8. cache_open_write_end
      9. dns_lookup_begin
      10. dns_lookup_end
      11. server_connect
      12. server_connect_end
      13. server_first_read
      14. server_read_header_done
      15. server_close
      16. ua_write
      17. ua_close
      18. sm_finish
      19. plugin_active
      20. plugin_total

.. _admin-logging-fields-urls:

URLs, Schemes, and Paths
~~~~~~~~~~~~~~~~~~~~~~~~

.. _cqu:
.. _cquc:
.. _cqup:
.. _cqus:
.. _pqu:
.. _pquc:
.. _pqup:
.. _pqus:
.. _cquuc:
.. _cquup:
.. _cquuh:

These log fields allow capture of URLs, or components (such as schemes and
paths), from transactions processed by |TS|.

===== ============== ==========================================================
Field Source         Description
===== ============== ==========================================================
cqu   Proxy Request  URL of the proxy request from |TS| to the origin. If a
                     remap rule is used (:file:`remap.config`), the original
                     client URL is replaced with the URL in the target of the
                     remap rule. Deprecated since 10.0. Use ``pqu`` instead.
cquc  Proxy Request  Canonical URL from the proxy request to origin. This field
                     differs from cqu_ by having its contents URL-escaped
                     (spaces and various other characters are replaced by
                     percent-escaped entity codes). Deprecated since 10.0.
                     Use ``pquc`` instead.
cqup  Proxy Request  Path component from the proxy request. Deprecated since
                     10.0. Use ``pqup`` instead.
cqus  Proxy Request  URL scheme from the proxy request. Deprecated since 10.0.
                     Use ``pqus`` instead.
pqu   Proxy Request  URL of the proxy request from |TS| to the origin. If a
                     remap rule is used (:file:`remap.config`), the original
                     client URL is replaced with the URL in the target of the
                     remap rule.
pquc  Proxy Request  Canonical URL from the proxy request to origin. This field
                     differs from pqu_ by having its contents URL-escaped
                     (spaces and various other characters are replaced by
                     percent-escaped entity codes).
pqup  Proxy Request  Path component from the proxy request.
pqus  Proxy Request  URL scheme from the proxy request.
cquuc Client Request Canonical (prior to remapping) effective URL from client request.
                     It is possible that plugins prior to the remap phase have
                     changed the client request, so this field may not match the
                     original incoming client request.
cquup Client Request Canonical (prior to remapping) path component from the
                     client request. Compare with cqup_.
cquuh Client Request Unmapped URL host from the client request.
===== ============== ==========================================================

Line Length
===========

The maximum line size for a log entry can be configured via the following
parameters, the details of which are documented in the linked
:file:`records.yaml` descriptions:

- :ts:cv:`proxy.config.log.max_line_size`
- :ts:cv:`proxy.config.log.ascii_buffer_size`
- :ts:cv:`proxy.config.log.log_buffer_size`

Log Field Slicing
=================

It is sometimes desirable to slice a log field to limit the length of a given
log field's output.

Log Field slicing can be specified as below::

    %<field[start:end]>
    %<{field}container[start:end]>

Omitting the slice notation defaults to the entire log field.

Slice notation only applies to a log field that is of type string and can not
be applied to IPs or timestamp which are converted to string from integer.

The below slice specifiers are allowed.

``[start:end]``
          Log field value from start through end-1
``[start:]``
          Log field value from start through the rest of the string
``[:end]``
          Log field value from the beginning through end-1
``[:]``
          Default - entire Log field

Some examples below ::

  '%<pqup>'       // the whole characters of <pqup>.
  '%<pqup>[:]'    // the whole characters of <pqup>.
  '%<pqup[0:30]>' // the first 30 characters of <pqup>.
  '%<pqup[-10:]>' // the last 10 characters of <pqup>.
  '%<pqup[:-5]>'  // everything except the last 5 characters of <pqup>.

Note when ``escape`` in ``format`` is set to ``json``, the start is the
position before escaping JSON strings, and escaped values are sliced at
the length (= end - start). If slicing cuts in the middle of escaped
characters, the whole character is removed.

When ``escape`` is ``hex``, the slice is applied before escaping.
