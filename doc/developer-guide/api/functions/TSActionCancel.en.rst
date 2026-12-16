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

TSActionCancel
**************

Synopsis
========

.. code-block:: cpp

    #include <ts/ts.h>

.. function:: void TSActionCancel(TSAction actionp) noexcept

Description
===========

Cancels the action.

The caller must hold the mutex of the continuation that was passed to the call
that returned :arg:`actionp`. This is already the case when cancelling from
that continuation's handler. From any other continuation or thread, lock it
first, for example with :func:`TSContMutexGet` and :func:`TSMutexLock`.
Otherwise the operation may complete, and free the action, while the cancel is
still running.

.. note::
    The argument :arg:`actionp` must be checked prior to calling this function,
    since the function assumes :arg:`actionp` is a valid action pointer.
