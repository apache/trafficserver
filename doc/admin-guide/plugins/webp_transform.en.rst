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

.. _admin-plugins-webp-transform:

Webp Transform Plugin
*********************

This plugin converts jpeg and png images and transforms them into webp format for browsers that support webp.
Also, the plugin converts webp images and transforms them to jpeg for browsers that don't support webp
All response with content-type 'image/jpeg' or 'image/png' will go through the transform.
Content-type is changed to 'image/webp' or 'image/jpeg' on successful transformation.

Installation
============

Add the following line to :file:`plugin.config`::

    webp_transform.so [convert_to_jpeg] [convert_to_webp] [max_buffer_size=<size>]


Plugin Arguments
================

The plugin is configured with space-separated arguments. All are optional.

``convert_to_webp``
    Convert ``image/jpeg`` and ``image/png`` responses to ``image/webp`` for
    clients that advertise ``image/webp`` in their ``Accept`` header.

``convert_to_jpeg``
    Convert ``image/webp`` responses to ``image/jpeg`` for clients that do not
    advertise ``image/webp``.

    If neither ``convert_to_webp`` nor ``convert_to_jpeg`` is given, both
    conversions are enabled.

``max_buffer_size=<size>``
    The maximum size of a single response body the plugin will buffer in memory
    before handing it to ImageMagick, which bounds the memory a large image
    response can consume. ``<size>`` is a byte count with an optional ``K``,
    ``M``, or ``G`` suffix (1024-based), for example ``max_buffer_size=32M``.
    The default is 16 MiB.

    There are two distinct over-limit behaviors, depending on whether the size
    is known before the body is read:

    * If the origin advertises a ``Content-Length`` greater than the limit, the
      transform is declined up front and the original response is passed through
      to the client unchanged.

    * If the size is not known in advance (for example a chunked response with
      no usable ``Content-Length``), the body is buffered until it exceeds the
      limit. At that point the transform cannot complete and produces no body,
      so the client receives a ``502 Bad Gateway`` rather than a pass-through of
      the original bytes.


Note
====

This plugin only supports jpeg and png and requires Magick++ from ImageMagick.
Other image formats can easily be supported.

In addition to ``max_buffer_size``, the plugin sets fixed ImageMagick decode
resource limits (image dimensions, pixel-cache memory, and disk) so that a
small image declaring very large dimensions cannot decode into an oversized
pixel buffer. An image that exceeds those limits is passed through in its
original format rather than converted.

At startup, the plugin also installs a restrictive ImageMagick security policy
with ``SetMagickSecurityPolicy()``:

* Allows only the coders and modules it uses: read ``JPEG``, ``PNG``, and
  ``WEBP``, and write ``JPEG`` and ``WEBP``. All other coders (including
  ``MNG``, ``JNG``, ``GIF``, ``SVG``, ``MSL``, ``TIFF``, and ``BMP``) and
  modules are denied.
* Denies external delegates, filters, and file path access.
* Caps ``list-length`` at ``2`` so single-frame conversions succeed while
  multi-frame animated inputs are rejected instead of decoded in full.
* Intersects allowed rights with the host ``policy.xml`` and never re-allows
  rights that the host denies. If the host denies a format required by the
  enabled conversion directions, or if post-install verification fails, the
  plugin logs an error and disables itself.
* Logs warnings at startup if the host ``policy.xml`` sets lower decode
  limits (including ``list-length`` below ``2``), a ``time`` limit,
  ``throttle``, ``dynamic-throttle``, or a ``max-memory-request`` smaller than
  the plugin's pixel-cache budget.

Supported ImageMagick versions:

* ``SetMagickSecurityPolicy()`` requires ImageMagick 6 >= 6.9.10 or
  ImageMagick 7 >= 7.0.10 (checked at build time).
* ``module`` domain rules require ImageMagick 6 >= 6.9.10-11 or
  ImageMagick 7 >= 7.0.8-11 (automatically omitted on older releases that lack
  ``ModulePolicyDomain``).
* Layering a runtime policy over a non-empty host ``policy.xml`` requires
  ImageMagick 6 >= 6.9.13-0 or ImageMagick 7 >= 7.1.1-21; older releases reject
  runtime policies when a host ``policy.xml`` already defines rules, causing
  the plugin to fail closed and disable itself.

Because ``SetMagickSecurityPolicy()`` modifies ImageMagick's process-wide
policy, loading ``webp_transform`` also restricts any other ImageMagick user
in the same ``traffic_server`` process, such as the experimental ``magick``
plugin.

Responses that are passed through are not cached. The plugin labels a response
with the conversion target before the body is available, so a response that
ends up passed through carries a body in the original encoding. Correcting the
stored label is not sufficient, because the plugin also adds ``Vary: Accept``:
alternate selection then compares the stored ``Content-Type`` against the
request's ``Accept``, and an honestly labeled pass-through can never match the
``Accept`` that asked for the conversion. Such a response is not the variant
that was negotiated, so it is served to the requesting client with the correct
``Content-Type`` and then not stored. Successful conversions cache normally.
