.. Licensed to the Apache Software Foundation (ASF) under one or more contributor license
   agreements. See the NOTICE file distributed with this work for additional information regarding
   copyright ownership. The ASF licenses this file to you under the Apache License, Version 2.0 (the
   "License"); you may not use this file except in compliance with the License. You may obtain a
   copy of the License at

   http://www.apache.org/licenses/LICENSE-2.0

   Unless required by applicable law or agreed to in writing, software distributed under the License
   is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
   or implied. See the License for the specific language governing permissions and limitations under
   the License.

.. include:: ../../common.defs
.. highlight:: yaml

.. _ip-allow:

===============
ip_allow.yaml
===============

.. configfile:: ip_allow.yaml

The :file:`ip_allow.yaml` file controls client access to |TS| and |TS| connections to upstream servers.
This control is specified via rules. Each rule has:

*  A direction (inbound or out).
*  A range of IP addresses or an IP category to which the rule applies.
*  An action, either accept or deny.
*  A list of HTTP methods.

Inbound rules control access to |TS| from user agents. Outbound rules control access to upstream destinations
from |TS|. The IP addresses always apply to the remote address for |TS|. That is, the user agent IP address
for inbound rules and the upstream destination address for outbound rules. The rule can apply at the connection
level or just to specific methods.

|TS| can be updated for changes to the rules in :file:`ip_allow.yaml` file, by running the
:option:`traffic_ctl config reload`.

Format
======

:file:`ip_allow.yaml` is YAML format. The default configuration is::

   # YAML
   ip_allow:
     - apply: in
       ip_addrs: 127.0.0.1
       action: allow
       methods: ALL
     - apply: in
       ip_addrs: ::1
       action: allow
       methods: ALL
     - apply: in
       ip_addrs: 0/0
       action: deny
       methods:
         - PURGE
         - PUSH
         - DELETE
         - TRACE
         - CONNECT
     - apply: in
       ip_addrs: ::/0
       action: deny
       methods:
         - PURGE
         - PUSH
         - DELETE
         - TRACE
         - CONNECT
     - apply: out
       ip_addrs:
         - 0.0.0.0/8
         - 127.0.0.0/8
         - "::"
         - ::1
         - 10.0.0.0/8
         - 172.16.0.0/12
         - 192.168.0.0/16
         - 169.254.0.0/16
         - ::/96
         - fc00::/7
         - fe80::/10
         - ::ffff:0:0/96
       action: deny
       methods: CONNECT

.. important::

   Upgrade note: the default :file:`ip_allow.yaml` denies inbound ``CONNECT`` requests from
   every client address except ``127.0.0.1`` and ``::1``. A forward proxy that accepts
   ``CONNECT`` from a client network needs an ``apply: in`` rule for that network before the
   ``0/0`` and ``::/0`` rules; see :ref:`allowing CONNECT from client networks
   <ip-allow-forward-proxy-connect>`. The same applies to a parent proxy that receives
   ``CONNECT`` from child proxies, and to the ingress and peer of a :doc:`tls_bridge
   </developer-guide/plugins/example-plugins/tls_bridge.en>` setup. Blind tunnel ports and the
   SNI ``tunnel_route``, ``forward_route`` and ``partial_blind_route`` actions skip this check.

   Installing over an existing configuration keeps an existing :file:`ip_allow.yaml` and writes
   the new default beside it as ``ip_allow.yaml.default``, but a package upgrade may replace a
   file that was never edited. A denied ``CONNECT`` gets a ``403``
   response; enable the ``ip_allow`` debug tag to log which rule denied it.

.. important::

   Upgrade note: newly generated default :file:`ip_allow.yaml` files deny outbound
   ``CONNECT`` tunnels to unspecified, loopback, private, link-local,
   IPv4-compatible IPv6, and IPv4-mapped IPv6 destination ranges. Existing custom files are not
   rewritten, but forward proxy ``CONNECT`` requests and SNI ``tunnel_route`` targets
   in these ranges require an explicit ``apply: out`` allow rule before the default
   deny rule. Outbound :file:`ip_allow.yaml` policy also applies to ``forward_route``
   and ``partial_blind_route`` upstream destinations, so configure explicit policy for
   intentional local or private routes.

Each rule is a mapping. The YAML data must have a top level key of "ip_allow" and its value must
be a mapping or a sequence of mappings, each of those being one rule.

The keys in a rule are:

``apply``
   This is where the rule is applied, either ``in`` or ``out``. Inbound application means
   the rule is applied to inbound user agent connections. Outbound application means the rule is
   applied to outbound connections from |TS| to an upstream destination. This is a required key.

``ip_addrs``
   IP addresses to match for the rule to be applied. This can be either an address range or an
   array of address ranges. Either this or ``ip_categories`` are required keys for a rule.

``ip_categories``
   A user defined string identifying a category of IP addresses relevant to a particular network.
   For example, ``ACME_INTERNAL`` might represent the set of IP addresses for hosts within a
   company's network. ``ACME_EXTERNAL`` might represet hosts belonging to the company's network, but
   which are outside the company's firewall. ``ACME_ALL`` could be used to represent the set of both
   of these categories. Multiple categories can be specified as an array of strings.

   The set of IP ranges belonging to each category is specified via the separate ``ip_categories``
   root level node. The :file:`ip_allow.yaml` parser also supports supplying the IP categories via
   an external file specified with the :ts:cv:`proxy.config.cache.ip_categories.filename`
   configuration.

   Either this or ``ip_addrs`` are required keys for a rule.

``action``
   The action describing the behavior of the rule. This can be either ``set_allow`` or ``set_deny``.
   ``set_allow`` provides a list of allowed methods, while all requests with other methods are
   denied. ``set_deny`` provides a list of denied methods, while all requests with other methods are
   allowed. This is a required key.

.. note::
   Prior to |TS| 10.x, these actions were named ``allow`` and ``deny``. In order to bring alignment
   to the action names in remap ACL actions (see :ref:`acl-filters` for more details), these have
   been renamed to ``set_allow`` and ``set_deny``. If
   :ts:cv:`proxy.config.url_remap.acl_behavior_policy` is set to 0, which is the default, the old
   ``allow`` and ``deny`` actions are still supported in order to provide backwards compatibility to
   |TS| 9.x :file:`ip_allow.yaml` files. If it is set to 1, then the use of ``allow`` and ``deny``
   will result in a fatal error with a message asking the user to use ``set_allow`` and ``set_deny``
   instead.

``methods``
   This is optional. If not present, the rule action applies to all methods. If present, the rule
   action is applied to connections using those methods and its opposite to all other connections. The
   keyword "ALL" means all methods, making the specification of any other method redundant. Method
   names in the list are case insensitive for well known methods, so ``delete`` names ``DELETE``.
   A request method must match an allowed method exactly, so ``allow`` with ``FETCH`` does not
   allow ``fetch``. A denied method is matched without regard to case, so ``deny`` with ``DELETE``
   also denies ``delete``. This is an optional key.

An IP address range for ``ip_addrs`` or ``ip_categories`` can be specified in several ways. A range
is always IPv4 or IPv6, it is not allowed to have a range that contains addresses from different IP
address families.

*  A single address, which specifies a range of size 1, e.g. "127.0.0.1".
*  A minimum and maximum address separated by a dash, e.g. "10.1.0.0-10.1.255.255".
*  A CIDR based value, e.g. "10.1.0.0/16", which is a range containing exactly the specified network.

A rule must have the ``apply``, ``ip_addrs``, and ``action`` keys. Rules match based on
IP addresses only and are then applied to all matching sessions. If the rule is an ``allow`` rule,
the specified methods are allowed and all other methods are denied. If the rule is a ``deny`` rule,
the specified methods are denied and all other methods are allowed.

For example, from the default configuration, the rule for ``127.0.0.1`` is ``allow`` with all
methods. Therefore an inbound connection from the loopback address (127.0.0.1) is allowed to use any
method. The general IPv4 rule, covering all IPv4 address, is a ``deny`` rule and therefore when it
matches the methods "PURGE", "PUSH", "DELETE", "TRACE", and "CONNECT", these methods are denied and any
other method is allowed.

The rules are matched in order, by IP address, therefore the general IPv4 rule does not apply to the
loopback address because the latter is matched first.

A major difference in application between ``in`` and ``out`` rules is that by default,
inbound connections are denied and therefore if there is no rule that matches, the connection is
denied. Outbound rules allow by default if no rule matches. The default configuration includes
explicit outbound rules that deny ``CONNECT`` tunnels to unspecified, loopback, private,
link-local, and IPv4-mapped IPv6 destination addresses.

.. note::

   A ``tunnel_route`` in :file:`sni.yaml` synthesizes a ``CONNECT`` transaction, so outbound
   ``ip_allow`` rules are applied to its destination address before |TS| opens the upstream
   connection. ``forward_route`` and ``partial_blind_route`` upstream destinations are also
   subject to outbound ``ip_allow`` policy. The data flowing through these routes is still not
   interpreted as HTTP by |TS|. For details, see :ref:`sni-routing` and :file:`sni.yaml`.

Timing
======

IP allow rules are applied at different stages, depending on the type of rule:

* **On connection accept:** At the beginning of accepting a connection, if the
  source IP address matches an ``in`` rule and the rule denies all methods from
  this client (meaning that all transactions from the client are denied), the
  connection is immediately closed by |TS|. The idea is that since the
  administrator wants to deny all transactions from the client, |TS| should just
  reject any connection from the client and not even process data from it. Note
  that this means that for these all-method rules, no transactions are ever
  processed by |TS|, and thus there will be no transaction log entries for these
  denied connections.
* **Post remap:** ``in`` rules that are not all-method rules (meaning they apply
  only to certain methods) are processed for each transaction after the client
  headers are parsed and remap is applied. Processing the rules post-remap
  allows for remap ACL modifications (see :ref:`Remap ACL Filters
  <acl-filters>`).
* **Preceding server connect:** ``out`` rules are applied after DNS resolution of
  the upstream server but before the connection is established.

Examples
========

The following example enables all clients access::

   apply: in
   ip_addrs: 0.0.0.0-255.255.255.255
   action: allow

The following example allows access to all clients on addresses in a subnet::

   apply: in
   ip_addrs: 123.12.3.000-123.12.3.123
   action: allow

The following example denies access all clients on addresses in a subnet::

   apply: in
   ip_addrs: 123.45.6.0-123.45.6.123
   action: deny

If the entire subnet were to be denied, that would be::

   apply: in
   ip_addrs: 123.45.6.0/24
   action: deny

The following example allows any method to any upstream servers::

   apply: out
   ip_addrs: 0.0.0.0-255.255.255.255
   action: allow

Alternatively this can be done with::

   apply: out
   ip_addrs: 0/0
   action: allow

Or also by having no rules at all, as outbound by default is allow.

The default configuration denies ``CONNECT`` tunnels to unspecified, loopback, private,
link-local, and IPv4-mapped IPv6 destinations. To intentionally allow a private tunnel
destination, add the more specific outbound rule before the default deny rule::

   - apply: out
     ip_addrs: 127.0.0.1
     action: allow
     methods: CONNECT

Because the first matching IP range selects the rule, an allow rule with a method list denies other
methods to the same destination. If the same destination also receives non-``CONNECT`` traffic, add
those methods to the exception or use ``methods: ALL``.

.. _ip-allow-forward-proxy-connect:

The default configuration denies inbound ``CONNECT`` from every client address except
``127.0.0.1`` and ``::1``. To accept ``CONNECT`` from a client network, add a rule for that network
before the ``0/0`` rule, and for an IPv6 client network, before the ``::/0`` rule. The rule
denies the same methods as the default rule, without ``CONNECT``::

   - apply: in
     ip_addrs: 192.0.2.0/24
     action: deny
     methods: [ PURGE, PUSH, DELETE, TRACE ]

Because the first matching IP range selects the rule, clients in ``192.0.2.0/24`` are no longer
matched by the default ``0/0`` rule. Removing ``CONNECT`` from the ``methods`` lists of the
default ``0/0`` and ``::/0`` rules instead allows ``CONNECT`` from every client address. The
outbound ``CONNECT`` destination rules and :ts:cv:`proxy.config.http.connect_ports` still apply
to their tunnels.

The following example denies to access all servers on a specific subnet::

   apply: out
   ip_addrs: 10.0.0.0-10.0.255.255
   action: deny

Alternatively::

   apply: out
   ip_addrs: 10.0.0.0/16
   action: deny

The ``ip_addrs`` can be an array of ranges, so that::

   - apply: in
     ip_addrs: 10.0.0.0/8
     action: deny
   - apply: in
     ip_addrs: 172.16.0.0/20
     action: deny
   - apply: in
     ip_addrs: 192.168.1.0/24
     action: deny

can be done more simply as::

  apply: in
  ip_addrs:
    - 10.0.0.0/8
    - 172.16.0.0/20
    - 192.168.1.0/24
  action: deny

If the goal is to allow only ``GET`` and ``HEAD`` requests to those servers, it would be::

   apply: out
   ip_addrs: 10.0.0.0/16
   methods: [ GET, HEAD ]
   action: allow

Alternatively::

   apply: out
   ip_addrs: 10.0.0.0/16
   methods:
   - GET
   - HEAD
   action: allow

This will match the IP address for the target servers on the outbound connection. Then, if the
method is ``GET`` or ``HEAD`` the connection will be allowed, otherwise the connection will be
denied.

For the purposes of illustration, here is the default configuration in compact form::

   ip_allow: [
     { apply: in, ip_addrs: 127.0.0.1, action: allow },
     { apply: in, ip_addrs: "::1", action: allow },
     { apply: in, ip_addrs: 0/0, action: deny, methods: [ PURGE, PUSH, DELETE, TRACE, CONNECT ] },
     { apply: in, ip_addrs: "::/0", action: deny, methods: [ PURGE, PUSH, DELETE, TRACE, CONNECT ] },
     { apply: out,
       ip_addrs: [ 0.0.0.0/8, 127.0.0.0/8, "::", "::1", 10.0.0.0/8, 172.16.0.0/12,
                   192.168.0.0/16, 169.254.0.0/16, "::/96", "fc00::/7",
                   "fe80::/10", "::ffff:0:0/96" ],
       action: deny,
       methods: [ CONNECT ] }
     ]

The following example demonstrates how to use ``ip_categories``. In this example, the
``ip_categories`` is ``ACME_INTERNAL`` which is presumably associated with trusted internal IP
addresses and thus are allowed to ``POST`` and ``DELETE`` resources.

Note this example demonstrates that it is OK to mix ``ip_categories`` and ``ip_addrs`` rules in a
single :file:`ip_allow.yaml` file. In this case all other IPv4 addresses not matched on
``ACME_INTERNAL`` match on ``0/0`` and can only perform ``GET`` and ``HEAD`` requests::

     - apply: in
       ip_categories: ACME_INTERNAL
       action: allow
       methods:
         - GET
         - HEAD
         - POST
         - DELETE
     - apply: in
       ip_addrs: 0/0
       action: allow
       methods:
         - GET
         - HEAD

The set of IP addresses associated with ``ACME_INTERNAL`` can be specified
using the ``ip_categories`` node like so::

     ip_categories:
       - name: ACME_INTERNAL
         ip_addrs:
           - 10.0.0.0/8
           - 172.16.0.0/20
           - 192.168.1.0/24

     ip_allow:
       - apply: in
       # ...

The ``ip_categories`` node will generally be at the start of the :file:`ip_allow.yaml` file.
Alternatively, the same content with the ``ip_categories`` root node can exist in a separate file
specified with the :ts:cv:`proxy.config.cache.ip_categories.filename` configuration.

.. note::

   For ATS 9.0, this file is (almost) backwards compatible. If the first line is a single '#'
   character, or contains only "# ats", then the file will be read in the version 8.0 format. This
   is true for the default format and so if that has not been changed it should still work. This
   allows a grace period before ATS 10.0 which will drop the old format entirely.
