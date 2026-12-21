.. Licensed to the Apache Software Foundation (ASF) under one or more
   contributor license agreements.  See the NOTICE file distributed
   with this work for additional information regarding copyright
   ownership.  The ASF licenses this file to you under the Apache
   License, Version 2.0 (the "License"); you may not use this file
   except in compliance with the License.  You may obtain a copy of
   the License at

   http://www.apache.org/licenses/LICENSE-2.0

   Unless required by applicable law or agreed to in writing, software
   distributed under the License is distributed on an "AS IS" BASIS,
   WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or
   implied.  See the License for the specific language governing
   permissions and limitations under the License.

.. include:: ../../../common.defs

.. default-domain:: cpp

TSSslServerCertUpdate
************************

Traffic Server TLS server cert update

Synopsis
========

.. code-block:: cpp

    #include <ts/ts.h>

.. function:: TSReturnCode TSSslServerCertUpdate(const char *cert_path, const char *key_path)

Description
===========

:func:`TSSslServerCertUpdate` updates existing server certificates configured in
:file:`ssl_multicert.yaml` based on the common name in :arg:`cert_path`. if :arg:`key_path` is set
to nullptr, the function will use :arg:`cert_path` for both certificate and private key.
:func:`TSSslServerCertUpdate` returns `TS_SUCCESS` only if there exists such a mapping,
:arg:`cert_path` is a valid cert, and the context is updated to use that cert. On an entry with
several certificates, the one with the same key type as the new certificate is replaced, and the new
certificate is sent with that certificate's chain; the others are kept, unless the context of the
common name was built from one of the entry's certificates alone, because not every certificate had
the name, in which case the updated context leaves out the entry's other certificates.

For such a name, the update has to keep the key algorithm of the certificate, both as configured
and as currently served, which can differ after a secret rotation. A different key size or curve is
allowed. :func:`TSSslServerCertUpdate` returns `TS_ERROR` without changing the context if the
algorithm differs, or if the context for the name is replaced while the update is being built, for
example by a secret rotation.

Where each certificate of an entry is served from a context of its own, an update with a certificate of a key type the entry
has none of also fails with `TS_ERROR`.
