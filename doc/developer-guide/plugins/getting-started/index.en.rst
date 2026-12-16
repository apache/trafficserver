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

.. include:: ../../../common.defs
.. default-domain:: cpp

.. _developer-plugins-getting-started:

Getting Started
***************

.. toctree::
   :maxdepth: 2

   a-simple-plugin.en
   plugin-registration-and-version-checking.en
   naming-conventions.en

The Traffic Server API enables you to create plugins, using the C++
programming language, that customize the behavior of your Traffic Server
installation. (Your plugin may not work properly if you use a version of C++
older than C++17.)

C++ exceptions are not a supported error channel across the plugin API. API
functions report failure through their return values, and a plugin must not
allow one of its own exceptions to propagate into Traffic Server (for example
out of a continuation handler). API functions that plugins commonly call
during cleanup are declared ``noexcept``; if an internal error would otherwise
escape such a call as an exception, Traffic Server aborts with a message
naming the function rather than raising an exception in the plugin.

This chapter contains the following sections:

-  `Understanding Traffic Server Plugins`_ -- a brief introduction to plugins.

-  :ref:`developer-plugins-getting-started-simple-plugin` -- walks through
   compiling and loading an example ``hello world`` plugin.

-  :ref:`developer-plugins-getting-started-registration` -- shows
   you how to register your plugin and make sure it's compatible with the
   version of Traffic Server you're using.

-  :ref:`developer-plugins-getting-started-naming` -- outlines Traffic
   Server API naming conventions. For guidelines on creating plugin
   source code, see :ref:`developer-plugins-introduction`.

Understanding Traffic Server Plugins
====================================

Traffic Server enables sophisticated caching and processing of
web-related traffic, such as DNS and HTTP requests and responses.

Traffic Server itself consists of an event-driven loop that can be
simplified as follows:

.. code-block:: c

   for (;;) {
      event = get_next_event();
      handle_event (event);
   }

The Role of Plugins
-------------------

You compile your plugin source code to create a shared library that
Traffic Server loads when it is started. Your plugin contains callback
functions that are registered for specific Traffic Server events. When
Traffic Server needs to process an event, it invokes any and all
call-back functions you've registered for that event type.

.. caution::

   Since plugins add object code to Traffic Server, programming errors in a
   plugin can have serious implications. Bugs in your plugin, such as an
   out-of-range pointer, can cause Traffic Server processes to crash and
   may ultimately result in unpredictable behavior.

**Plugin Process**

.. _PluginProcess:

.. figure:: /static/images/sdk/plugin_process.jpg
   :align: center
   :alt: Plugin Process

   Plugin Process

Possible Uses for Plugins
-------------------------

Possible uses for plugins include the following:

-  HTTP processing: plugins can filter, deny access, authorize users,
   transform content

-  Protocol support: plugins can enable Traffic Server to proxy-cache
   new protocol content

Some examples of plugins include:

-  **Denylisting plugin**: denies attempts to access web sites that are
   off-limits.

-  **Append transform plugin**: adds text to HTTP response content.

-  **Image conversion plugin**: transforms JPEG images to GIF images.

-  **Compression plugin**: sends response content to a compression
   server that compresses the data (alternatively, a compression library
   local to the Traffic Server host machine could do the compression).

-  **Authorization plugin**: checks a user's permissions to access
   particular web sites. The plugin could consult a local authorization
   program or send queries to an authorization server.

-  **A plugin that gathers client information** from request headers and
   enters this information in a database.

-  **Protocol plugin**: listens for specific protocol requests on a
   designated port and then uses Traffic Server's proxy server & cache
   to serve client requests.

The figure below, :ref:`possibleTSplugins`, illustrates several types of plugins.

**Possible Traffic Server Plugins**

.. _possibleTSplugins:

.. figure:: /static/images/sdk/Uses.jpg
   :align: center
   :alt: Possible Traffic Server Plugins

   Possible Traffic Server Plugins

You can find basic examples for many plugins in the SDK sample code:

-  ``append_transform.cc`` adds text from a specified file to HTTP/text
   responses. This plugin is explained in
   :ref:`developer-plugins-http-transformations-append`

-  The compression plugin in the figure communicates with the server
   that actually does the compression. The ``server-transform.cc`` plugin
   shows how to open a connection to a transformation server, have the
   server do the transformation, and send transformed data back to the
   client. Although the transformation is null in
   ``server-transform.cc``, a compression or image translation plugin
   could be implemented in a similar way.

-  ``basic_auth.cc`` performs basic HTTP proxy authorization.

-  ``denylist_1.cc`` reads a list of servers from a configuration file
   and denies client access to these servers. This plugin is explained
   in :ref:`developer-plugins-examples-denylist`.

Plugin Loading
--------------

When Traffic Server is first started, it consults the :file:`plugin.yaml`
file to determine the names of all shared plugin libraries that need to
be loaded. The :file:`plugin.yaml` file also defines arguments that are to
be passed to each plugin's initialization function, ``TSPluginInit``.
The :file:`records.yaml` file defines the path to each plugin shared
library, as described in :ref:`specify-the-plugins-location`.

.. note:: The path for each of these files is *<root_dir>*\ ``/config/``, where *<root_dir>* is where you installed Traffic Server.

Plugin Configuration
--------------------

The sample :file:`plugin.yaml` file below contains a comment line and two
plugin entries:

.. code-block:: yaml

   # This is a comment line.
   plugins:
     - path: my-plugin.so
       params:
         - junk.example.com
         - trash.example.org
         - garbage.example.edu

     - path: some-plugin.so
       params:
         - arg1
         - arg2
         - $proxy.config.http.cache.on

Each entry in the ``plugins`` sequence names a plugin shared library with
``path`` and lists the arguments to pass to it in ``params``.

The first entry is for a plugin named ``my-plugin.so``. It contains three
arguments that are to be passed to that plugin's initialization routine.
The second entry is for a plugin named ``some-plugin.so``; it contains
three arguments. The last argument, ``$proxy.config.http.cache.on``, is
actually a configuration variable. Traffic Server will look up the
specified configuration variable and substitute its value.

Plugins with global variables should not appear more than once in
:file:`plugin.yaml`. For example, if you enter:

.. code-block:: yaml

   plugins:
     - path: add_header.so
       params:
         - header1
     - path: add_header.so
       params:
         - header2

then the second global variable, ``header2``, will be used for both
instances. A simple workaround is to give different names to different
instances of the same plugin. For example:

::

    cp add_header.so add_header1.so
    cp add_header.so add_header2.so

These entries will produce the desired result below:

.. code-block:: yaml

   plugins:
     - path: add_header1.so
       params:
         - header1
     - path: add_header2.so
       params:
         - header2

Configuration File Rules
------------------------

-  :file:`plugin.yaml` is a YAML file, so comments begin with **#** and
   continue to the end of the line.

-  Plugins are loaded and initialized by Traffic Server in the order
   they appear in the ``plugins`` sequence, unless an entry sets
   ``load_order``.

-  An entry with ``enabled: false`` is not loaded.

See :file:`plugin.yaml` for the full format, including the ``enabled``,
``load_order`` and ``config`` fields.

Plugin Initialization
---------------------

Each plugin must define an initialization function named
``TSPluginInit`` that Traffic Server invokes when the plugin is loaded.
The ``TSPluginInit`` function is commonly used to read configuration
information and register hooks for event notification.

The ``TSPluginInit`` function has two arguments:

-  The ``argc`` argument is the number of elements in ``argv``. It is
   always at least 1, since ``argv[0]`` holds the plugin path even for
   an entry without ``params``.

-  The ``argv`` argument is an array of pointers to the arguments: the
   plugin path in ``argv[0]``, then the path of the generated file in
   ``argv[1]`` if the entry has an inline ``config``, then each of the
   entry's ``params`` in order.

See :func:`TSPluginInit` for details about ``TSPluginInit``.

