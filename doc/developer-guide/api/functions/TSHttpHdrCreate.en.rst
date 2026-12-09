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

TSHttpHdrCreate
***************

Synopsis
========

.. code-block:: cpp

    #include <ts/ts.h>

.. function:: TSMLoc TSHttpHdrCreate(TSMBuffer bufp)

Description
===========

Creates an HTTP header in :arg:`bufp` and returns its location. Returns :var:`TS_NULL_MLOC` if :arg:`bufp`
is read-only. The buffer of a request or response read from the cache is read-only, such as one that
``TSHttpAltInfoCachedReqGet`` or ``TSHttpAltInfoCachedRespGet`` returns for a stored alternate.
Release the returned location with a call to :func:`TSHandleMLocRelease`.
