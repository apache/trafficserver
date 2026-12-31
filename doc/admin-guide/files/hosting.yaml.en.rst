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

============
hosting.yaml
============

.. configfile:: hosting.yaml

The :file:`hosting.yaml` file (by default, located in
``/usr/local/etc/trafficserver/``) allows you to assign cache volumes to
specific origin servers and/or domains so that you can manage cache
space efficiently and restrict disk usage. For step-by-step instructions
on partitioning the cache according to origin servers and/or domains,
refer to :ref:`partitioning-the-cache`.

Before you can assign cache volumes to specific origin servers and/or
domains, you must first partition your cache according to size and
protocol in the :file:`storage.yaml` file.

After you modify :file:`hosting.yaml`, run :option:`traffic_ctl config reload`
to apply your changes. The file name can be changed with
``proxy.config.cache.hosting_filename``.

The line based ``hosting.config`` from earlier releases is deprecated. |TS|
still reads it, with a warning, when ``proxy.config.cache.hosting_filename``
names a ``.config`` file, or when ``hosting.config`` is in the configuration
directory and :file:`hosting.yaml` is not. |TS| refuses to start when both
``hosting.config`` and :file:`hosting.yaml` are present, since it cannot tell
which one to read, and if one appears beside the other later, a reload fails and
keeps the volume assignments in effect. Convert ``hosting.config`` with
:option:`traffic_ctl config convert` and remove it::

    traffic_ctl config convert hosting hosting.config hosting.yaml

Format
======

All configuration is under a top level ``hosting`` node:

.. code-block:: yaml

   hosting:
     default:
       volumes: [3, 4]
     rules:
       - domain: mydomain.com
         volumes: [1]
       - hostname: www.myhost.com
         volumes: [2]

``hosting.default``
   The volumes that store content from every origin server that no rule
   matches. If all volumes for a particular origin server become corrupt,
   |TS| also uses these volumes for that origin server.

``hosting.rules``
   A list of rules. Each rule has exactly one of these keys:

   ``hostname``
      The fully-qualified host name of the origin server whose content the
      rule stores, for example ``www.myhost.com``.

   ``domain``
      The domain whose content the rule stores, for example
      ``mydomain.com``. It matches the domain and its subdomains.

   and the volumes to store that content in:

   ``volumes``
      A list of volume ids, or a single id. Each must be the ``id`` of a
      volume in :file:`storage.yaml`.

A host name or domain may appear in only one rule. A rule for ``"*"`` is
rejected: list the volumes for unmatched origins under ``hosting.default``.

When the file has no rules and no ``default``, every volume stores content
from every origin server. When it has rules but no ``default``, content
from origin servers that no rule matches is not cached.

Errors
======

|TS| rejects a :file:`hosting.yaml` that cannot be parsed, has an unknown
key, or names a volume that :file:`storage.yaml` does not configure, and
logs the file, the line and the reason. At startup |TS| then stops. On
:option:`traffic_ctl config reload` it keeps the volume assignments that
were already loaded.

Examples
========

The following example stores content from the domain ``mydomain.com`` in
volume 1 and content from ``www.myhost.com`` in volume 2. Content from all
other origin servers goes to volumes 3 and 4.

.. code-block:: yaml

   hosting:
     default:
       volumes: [3, 4]
     rules:
       - domain: mydomain.com
         volumes: [1]
       - hostname: www.myhost.com
         volumes: [2]

The equivalent ``hosting.config`` from earlier releases was::

    domain=mydomain.com volume=1
    hostname=www.myhost.com volume=2
    hostname=* volume=3,4
