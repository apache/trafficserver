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

===========
plugin.yaml
===========

.. configfile:: plugin.yaml

The :file:`plugin.yaml` file configures the global plugins available to |TS|.
Global plugins are loaded at startup and have global effect on all
transactions. This is in contrast to plugins specified in
:file:`remap.config` or :file:`remap.yaml`, whose effects are limited to
specific mapping rules.

Missing File and plugin.config
==============================

If :file:`plugin.yaml` is not found, |TS| reads the deprecated
:file:`plugin.config` instead and logs a warning with the command that
converts it. If both files exist, |TS| refuses to start, since it cannot
tell which one lists the intended plugins. Convert a :file:`plugin.config`
with ``traffic_ctl config convert plugin_config plugin.config plugin.yaml``,
then remove it.

A :file:`plugin.yaml` that is there but cannot be loaded, including a
symbolic link whose target is missing, is an error rather than a missing
file; see `Load Errors`_.

Format
======

The :file:`plugin.yaml` file uses YAML syntax with a single required key:

- ``plugins`` (required): A sequence of plugin entries.

Each plugin entry is a YAML mapping with the following fields:

``path``
--------

**Required.** Path to the ``.so`` file. This path can be absolute or
relative to the plugin directory (usually
``/usr/local/libexec/trafficserver``).

``enabled``
-----------

**Optional.** Boolean. When set to ``false``, the plugin is skipped
entirely during startup — no ``dlopen``, no ``TSPluginInit``. The
configuration entry remains in the file for easy re-enabling.

**Default:** ``true``

``params``
----------

**Optional.** A YAML sequence of string arguments passed to the plugin's
``TSPluginInit`` function as ``argc/argv``. Arguments that begin
with ``$`` designate |TS| configuration variables and will be expanded
to their current value before the plugin is loaded.

``config``
----------

**Optional.** Inline configuration content specified as a YAML scalar.
The text is written to a temporary file at startup and the path is
passed to the plugin as an argument, so existing plugins work without
modification.

.. tip::

   Use a literal block scalar (``|``) to preserve exact text including
   newlines and quoting -- this is important for plugins like
   ``txn_box.so`` that assign special meaning to YAML quoting.

.. note::

   Structured YAML (mappings or sequences) is rejected because
   re-serializing through a YAML emitter strips quoting semantics that
   some plugins depend on.  For example, ``txn_box.so`` distinguishes
   ``"literal"`` (a quoted string) from ``extractor-name`` (an unquoted
   reference), and that distinction would be lost after a round-trip
   through ``YAML::Emitter``.  Supporting structured YAML may be
   revisited in the future.

``load_order``
--------------

**Optional.** Integer, zero or greater. Provides explicit control over
the order in which plugins are loaded and therefore the order in which
they are chained for request processing.

The loading rules are:

1. Plugins **with** ``load_order`` are loaded first, sorted ascending by
   value (lowest number loads first).
2. Among plugins with the **same** ``load_order`` value, their relative
   order in the YAML file is preserved (stable sort).
3. Plugins **without** ``load_order`` are loaded after all ordered
   plugins, in the order they appear in the YAML file.

Most deployments do not need ``load_order`` — simply list plugins in the
desired order in the YAML file. Use ``load_order`` when the file is
managed by automation tools that may reorder entries, or when you want
to guarantee a specific plugin loads first regardless of where it
appears in the file.

**Default:** Unset (YAML sequence order).

Basic Structure
===============

.. code-block:: yaml

   plugins:
     - path: stats_over_http.so

     - path: abuse.so
       params:
         - etc/trafficserver/abuse.config

     - path: header_rewrite.so
       params:
         - etc/trafficserver/header_rewrite.config

     - path: icx.so
       params:
         - etc/trafficserver/icx.config
         - $proxy.config.http.connect_attempts_timeout

     - path: experimental_plugin.so
       enabled: false
       params:
         - --verbose

.. important::

   **Loading order matters.** Plugins are loaded in the order they
   appear in the YAML file, and this is the order in which they are
   chained for request processing (hooks are called in load order). If
   you need a plugin to run before another, place it earlier in the file
   or assign it a lower ``load_order`` value.

New Features Over plugin.config
================================

:file:`plugin.yaml` introduces several features not available in the
legacy :file:`plugin.config` format:

*  **Disable without deleting** — set ``enabled: false`` to skip a
   plugin without removing or commenting out the line.
*  **Explicit load ordering** — use ``load_order`` to control loading
   priority independent of file position.
*  **Inline configuration** — embed a plugin's config content directly
   via the ``config`` field instead of maintaining a separate file.
*  **Variable expansion** — ``$record`` references in ``params`` are
   expanded to their current value at load time (same as
   :file:`plugin.config`).
*  **Startup logging** — each plugin produces a ``NOTE``-level log line
   showing its load sequence number, path, and status.
*  **Runtime introspection** — ``traffic_ctl plugin list`` shows the
   loaded plugins and their status via JSONRPC.
*  **Automated migration** — ``traffic_ctl config convert plugin_config``
   converts an existing :file:`plugin.config` to :file:`plugin.yaml`.

Examples
========

Disabling a Plugin
------------------

.. code-block:: yaml

   plugins:
     - path: debug_plugin.so
       enabled: false

The plugin entry remains in the configuration file but is not loaded.
Set ``enabled: true`` (or remove the field) to re-enable it.

Plugin Loading Order
---------------------

By default, plugins load in the order they appear in the YAML file —
top to bottom. This is the same behavior as :file:`plugin.config` and
is sufficient for most deployments:

.. code-block:: yaml

   plugins:
     - path: certifier.so           # loads 1st
     - path: header_rewrite.so      # loads 2nd
     - path: stats_over_http.so     # loads 3rd

When ``load_order`` is set, it overrides the file order. Plugins with
``load_order`` always load before plugins without it:

.. code-block:: yaml

   plugins:
     - path: stats_over_http.so
       load_order: 300

     - path: certifier.so
       load_order: 100

     - path: header_rewrite.so
       load_order: 200

     - path: xdebug.so

Despite the YAML sequence order, the actual load order is:

1. ``certifier.so`` (load_order: 100)
2. ``header_rewrite.so`` (load_order: 200)
3. ``stats_over_http.so`` (load_order: 300)
4. ``xdebug.so`` (no load_order — loaded last, in file order)

.. tip::

   Use gaps between ``load_order`` values (e.g. 100, 200, 300) so new
   plugins can be inserted later without renumbering.

Inline Configuration
--------------------

The ``config`` field lets you embed a plugin's configuration directly in
:file:`plugin.yaml` instead of maintaining a separate file. At startup, |TS|
writes the content to a temporary file in the configuration directory and passes
the path of that file to the plugin as an argument — exactly the same way a
``params`` entry pointing to an external file would work. The plugin reads the
file as usual; it has no knowledge the content was inlined.

Use the YAML literal block scalar (``|``) to provide the content:

.. code-block:: yaml

   plugins:
     - path: header_rewrite.so
       config: |
         cond %{SEND_RESPONSE_HDR_HOOK}
            set-header X-Debug "true"

The text after ``|`` is preserved exactly (including newlines and
indentation). It is written to a temporary file named after the plugin
(e.g. ``<config_dir>/.header_rewrite_inline_1.conf``). Temporary files
from a previous run are removed automatically at startup. An inline
``config`` must not be empty.

``traffic_server -C verify_config`` writes these files to the configuration
directory too, so a plugin that resolves a relative path from the directory of
its configuration file resolves it the same way as at startup. The check gives each
file a unique name (e.g. ``<config_dir>/.header_rewrite_inline_1.check.Ab12Cd.conf``),
so it does not change the files that a running |TS| and its plugins use, and
removes them once plugin loading is done. A |TS| that starts while a check runs
leaves the check's files alone, except on a file system without file locks,
where a starting |TS| can remove them and the check logs a warning. Only the
user that runs the check, and root, can read its files. The check normally removes them
as well when a plugin stops it with a fatal error. A check that ends any other
way, such as a crash, leaves them behind. The next startup removes them if it
runs as the same user as the check or as root, and otherwise leaves them and
logs a warning.

This works equally well for plugins that read YAML configuration files.
The block scalar preserves quoting and formatting that some YAML-consuming
plugins rely on:

.. code-block:: yaml

   plugins:
     - path: txn_box.so
       config: |
         txn_box:
           when: proxy-rsp
           do:
             - proxy-rsp-field<X-TxnBox>: "inline-config-active"

.. note::

   The ``config`` field and ``params`` can be used together. When both are
   present, the temporary file path is inserted before the ``params`` entries
   in the argument vector:

   .. code-block:: yaml

      plugins:
        - path: header_rewrite.so
          config: |
            cond %{SEND_RESPONSE_HDR_HOOK}
              set-header X-Source "inline"
          params:
            - --verbose

   The plugin receives ``argv = ["header_rewrite.so",
   "<config_dir>/.header_rewrite_inline_1.conf", "--verbose"]``.

   The inline file path is always a bare positional argument at ``argv[1]``.
   This works for plugins that take a config file as their first argument
   (e.g., ``header_rewrite.so``, ``txn_box.so``).  Plugins that require a
   flag before the filename (e.g., ``--config <file>``) should use ``params``
   pointing to a separate file instead of ``config``.

Configuration Variable Expansion
---------------------------------

.. code-block:: yaml

   plugins:
     - path: icx.so
       params:
         - etc/trafficserver/icx.config
         - $proxy.config.http.connect_attempts_timeout

Arguments beginning with ``$`` are expanded to the current value of the
corresponding |TS| configuration variable before the plugin is loaded.

Migration from plugin.config
==============================

.. list-table::
   :header-rows: 1
   :widths: 50 50

   * - plugin.config
     - plugin.yaml
   * - ::

         stats_over_http.so
     - .. code-block:: yaml

         plugins:
           - path: stats_over_http.so

   * - ::

         abuse.so etc/trafficserver/abuse.config
     - .. code-block:: yaml

         plugins:
           - path: abuse.so
             params:
               - etc/trafficserver/abuse.config

   * - ::

         icx.so etc/trafficserver/icx.config $proxy.config.http.connect_attempts_timeout
     - .. code-block:: yaml

         plugins:
           - path: icx.so
             params:
               - etc/trafficserver/icx.config
               - $proxy.config.http.connect_attempts_timeout

   * - ::

         # header_rewrite.so etc/trafficserver/header_rewrite.config
     - .. code-block:: yaml

         plugins:
           - path: header_rewrite.so
             params:
               - etc/trafficserver/header_rewrite.config
             enabled: false

Startup Logging
===============

When plugins are loaded from :file:`plugin.yaml`, each plugin produces a
``NOTE``-level log line showing its load sequence number, path, and status:

::

   [NOTE] plugin #1 loading: certifier.so (load_order: 100)
   [NOTE] plugin #2 loading: header_rewrite.so
   [NOTE] plugin #3 skipped: experimental_plugin.so (enabled: false)

Load Errors
===========

If :file:`plugin.yaml` exists but cannot be loaded as written, |TS| does
not start. Examples are:

- a file that cannot be read, a path that is not a regular file (such
  as a directory), or a symbolic link whose target is missing
- invalid YAML, or a YAML document after the first that is not empty
  (an empty one, such as a trailing ``---``, is accepted)
- a document with no ``plugins`` key, or one that is not a map (such as
  :file:`plugin.config` lines pasted into the file)
- more than one ``plugins`` key, or one entry that gives ``path``,
  ``enabled``, ``load_order``, ``params`` or ``config`` twice
- a ``plugins`` or ``params`` value that is not a list
- an entry with no ``path``, or with a ``path`` that has no value
- a ``params`` item with no value
- a negative ``load_order``
- a value of the wrong type (such as ``enabled: maybe``)
- an inline ``config`` that is empty or has no value
- an inline ``config`` whose file cannot be written, for example when
  the user |TS| runs as cannot write to the configuration directory

The error is logged at ``EMERGENCY`` level and :program:`traffic_server`
exits with status 33. ``traffic_server -C verify_config`` logs the same
error at ``ERROR`` level. A plugin library that cannot be loaded is a
``FATAL`` error instead, and :program:`traffic_server` exits with status 70,
as it does with :file:`plugin.config`.

An empty file, a file of only comments or of only empty documents, and a
``plugins`` key with every entry commented out load no plugins, the same as
``plugins: []``. A ``params`` key with every item commented out passes no
arguments.

|TS| reads :file:`plugin.yaml` only at startup. A configuration reload
does not reread it, so a change, including one that breaks the file,
takes effect at the next restart. Run ``traffic_server -C verify_config``
before restarting to check the file. The check does not change the inline
``config`` files that a running |TS| uses; see `Inline Configuration`_.

See Also
========

:doc:`plugin.config.en`,
:manpage:`TSAPI(3ts)`,
:manpage:`TSPluginInit(3ts)`,
:doc:`remap.config.en`,
:doc:`remap.yaml.en`
