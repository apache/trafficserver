.. _admin-plugins-s3-auth:

Origin Server Authentication plugin
***********************************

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

.. important::

    s3_auth plugin was replaced with origin_server_auth, which is 100% compatible with s3_auth plugin.
    For smooth transition, s3_auth plugin is available and provided as an alias of origin_server_auth
    plugin on this version of ATS. It is recommended that both the plugin name on your config files and
    the config file format for this plugin be updated as soon as possible. The alias and the support for
    s3_auth config format will be removed on a future release.

This is a plugin for Apache Traffic Server that provides support for
``Amazon S3`` and ``Google Cloud Storage`` authentication features. This is useful if you for example want
to use ``S3`` as your origin server, yet want to avoid direct user access to
the content.

Using the plugin
================


Using the plugin in a remap rule would be e.g.::

   # remap.config

   ...  @plugin=origin_server_auth.so @pparam=--access_key @pparam=my-key \
                           @pparam=--secret_key @pparam=my-secret \
                           @pparam=--session_token @pparam=my-token \
                           @pparam=--virtual_host


Alternatively, you can store the access key and secret in an external configuration file, and point the remap rule(s) to it::

   # remap.config

   ...  @plugin=origin_server_auth.so @pparam=--config @pparam=s3_auth_v2.config


Where ``s3.config`` could look like::

    # s3_auth_v2.config

    access_key=my-key
    secret_key=my-secret
    version=awsv2
    virtual_host=yes

Both ways could be combined as well

Versions
========

New structure:

  =====  =============================
  Value  Description
  =====  =============================
  awsv2   AWS S3 version 2 (Default)
  awsv4   AWS S3 version 4
  gcpv1   Google Storage
  =====  =============================

Old structure (Deprecated):

  =====  =============================
  Value  Description
  =====  =============================
  2       AWS S3 version 2 (Default)
  4       AWS S3 version 4
  =====  =============================


AWS Authentication version 4
============================

The origin_server_auth plugin fully implements: `AWS Signing Version 4 <http://docs.aws.amazon.com/AmazonS3/latest/API/sig-v4-authenticating-requests.html>`_ / `Authorization Header <http://docs.aws.amazon.com/AmazonS3/latest/API/sigv4-auth-using-authorization-header.html>`_ / `Transferring Payload in a Single Chunk <http://docs.aws.amazon.com/AmazonS3/latest/API/sig-v4-header-based-auth.html>`_ / Unsigned Payload Option

Configuration options::

    # Mandatory options
    --access_key=<access_id>
    --secret_key=<key>
    --version=awsv4

    # Optional
    --session_token=<token>
    --v4-include-headers=<comma-separated-list-of-headers-to-be-signed>
    --v4-exclude-headers=<comma-separated-list-of-headers-not-to-be-signed>
    --v4-region-map=region_map.config
    --v4-service=<aws-service-name>
    --v4-sign-payload=<true|false>
    --v4-double-encode=<true|false>


If the following option is used then the options could be specified in a file::

    --config=s3_auth_v4.config


The ``s3_auth_v4.config`` config file could look like this::

    # s3_auth_v4.config

    access_key=<access_id>
    secret_key=<secret_key>
    session_token=<token>
    version=awsv4
    v4-include-headers=<comma-separated-list-of-headers-to-be-signed>
    v4-exclude-headers=<comma-separated-list-of-headers-not-to-be-signed>
    v4-region-map=region_map.config
    v4-service=<aws-service-name>
    v4-sign-payload=<true|false>
    v4-double-encode=<true|false>

Where the ``region_map.config`` defines the entry-point hostname to region mapping i.e.::

    # region_map.config

    # "us-east-1"
    s3.amazonaws.com                     : us-east-1
    s3-external-1.amazonaws.com          : us-east-1
    s3.dualstack.us-east-1.amazonaws.com : us-east-1

    # us-west-1
    s3-us-west-1.amazonaws.com           : us-west-1
    s3.dualstack.us-west-1.amazonaws.com : us-west-1

    # Default region if no entry-point matches:
    : s3.amazonaws.com

If ``--v4-region-map`` is not specified the plugin defaults to the mapping defined in `"Regions and Endpoints - S3" <http://docs.aws.amazon.com/general/latest/gr/rande.html#s3_region>`_

``--v4-service`` sets the AWS SigV4 service name used in the credential scope and signing key (default: ``s3``),
allowing the plugin to sign requests for other AWS services such as ``mediapackagev2``. Note that the built-in
default region map only covers S3 endpoints (falling back to ``us-east-1``), so when signing for a non-S3
service you should also supply a custom ``--v4-region-map``.

``--v4-sign-payload`` controls whether ``x-amz-content-sha256`` carries the SHA-256 hash of an empty payload
(``true``) or ``UNSIGNED-PAYLOAD`` (``false``). When unset, it defaults to ``false`` for ``s3`` and ``true``
for any other ``--v4-service``.

.. warning::

   The plugin does not read the request body, so ``--v4-sign-payload=true`` always signs the hash of an empty
   payload. A request with a body, such as a ``POST`` or ``PUT``, then fails the signature check at AWS. Use
   ``--v4-sign-payload=true`` only for requests without a body.

``--v4-double-encode`` controls whether the canonical URI path is URI-encoded twice (``true``, standard AWS
SigV4) or once (``false``, the S3 exception). When unset, it defaults to ``false`` for ``s3`` and ``true`` for
any other ``--v4-service``. The plugin signs the path as received and does not normalize it, while non-S3
services remove ``.`` and ``..`` segments and merge repeated ``/`` before they check the signature, so a request
with such a path fails the signature check.

According to `Transferring Payload in a Single Chunk <http://docs.aws.amazon.com/AmazonS3/latest/API/sig-v4-header-based-auth.html>`_ specification
the ``CanonicalHeaders`` list *must* include the ``Host`` header,  the ``Content-Type`` header if present in the request and all the ``x-amz-*`` headers
so ``--v4-include-headers`` and ``--v4-exclude-headers`` do not change whether those headers are signed: any of them
still present when the signature is calculated is *always* signed. ``--v4-include-headers`` does, however, govern which
``x-amz-*`` headers are still present at that point, as described below.

The ``Via`` and ``X-Forwarded-For`` headers are *always* excluded from the signature since they are meant to be changed by the proxies and signing them could lead to invalidation of the signature.

If ``--v4-include-headers`` is not specified all headers except those specified in ``--v4-exclude-headers`` will be signed.

If ``--v4-include-headers`` is specified only the headers specified will be signed except those specified in ``--v4-exclude-headers``

Since every ``x-amz-*`` header present at signing time is signed, an ``x-amz-*`` header supplied by a client
would otherwise reach the origin carrying a valid signature over whatever value the client chose. To prevent
this, the plugin removes ``x-amz-*`` headers from the request before signing unless they are explicitly named
in ``--v4-include-headers``.

Signing happens at ``TS_HTTP_SEND_REQUEST_HDR_HOOK``, at which point the plugin cannot distinguish an
``x-amz-*`` header sent by the client from one added by another plugin earlier in the chain, so the removal
applies to both. If a deployment relies on another plugin supplying an ``x-amz-*`` header (for example
``x-amz-server-side-encryption`` set through :ref:`admin-plugins-header-rewrite`), name that header in
``--v4-include-headers`` so that it is preserved and signed.


AWS Authentication version 2
============================

For more details on the S3 auth version 2 , see: `Signing and Authenticating REST Requests <http://docs.aws.amazon.com/AmazonS3/latest/dev/RESTAuthentication.html>`_


There are 4 plugin configuration options for version 2::

    --access_key    <access_id>
    --secret_key    <secret_key>
    --virtual_host
    --config        <config file>
    --version=awsv2

This is a pretty bare bone start for the S3 services, it is missing a number of features:

- It does not do UTF8 encoding (as required)
- It does not deal with canonicalization of AMZ headers.
- It does not handle POST requests (but do we need to ?)
- It does not incorporate query parameters.
- It does not support session tokens.


Contributions to any of these would be appreciated.

Google Cloud Storage
====================

Configuration options::

    # Mandatory options
    --session_token=<session_token>
    --version=gcpv1

If the following option is used then the options could be specified in a file::

    @plugin=origin_server_auth.so @pparam=--config @pparam=gcp_auth.config


The ``gcp_auth.config`` config file could look like this::

    # gcp_auth.config

    session_token=<access_id>
    version=gcpv1

Retrying config loading
=======================

If the specified configuration file cannot be opened or is missing required options, ATS will attempt to reload the file repeatedly with exponential backoff.

If the configuration file includes an `expiration` parameter and the file has exceeded its expiration time, ATS will retry loading the file every minute for a duration of 10 minutes. After 10 minutes, the file must be manually reloaded.
