/** @file

  Open a TSNetAccept() listener so tests can stop listening on shutdown with one registered.

  The single argument is the port. A second argument of "cancel" makes the plugin cancel its accept
  action after the first connection, leaving an acceptor that stopped before Traffic Server closes its
  listeners.

  @section license License

  Licensed to the Apache Software Foundation (ASF) under one
  or more contributor license agreements.  See the NOTICE file
  distributed with this work for additional information
  regarding copyright ownership.  The ASF licenses this file
  to you under the Apache License, Version 2.0 (the
  "License"); you may not use this file except in compliance
  with the License.  You may obtain a copy of the License at

      http://www.apache.org/licenses/LICENSE-2.0

  Unless required by applicable law or agreed to in writing, software
  distributed under the License is distributed on an "AS IS" BASIS,
  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
  See the License for the specific language governing permissions and
  limitations under the License.
 */

#include <ts/ts.h>

#include <cstdlib>
#include <string_view>
#include <sys/socket.h>

namespace
{
constexpr char PLUGIN_NAME[] = "net_accept_stop";

/// The listener's accept action, cancelled under the accept continuation's mutex.
TSAction accept_action = nullptr;

/// Whether to cancel the accept action after the first connection.
bool cancel_after_accept = false;

int
cancel_accept(TSCont contp, TSEvent /* event ATS_UNUSED */, void * /* edata ATS_UNUSED */)
{
  if (accept_action != nullptr) {
    TSActionCancel(accept_action);
    accept_action = nullptr;
    TSStatus("[%s] cancelled accept action", PLUGIN_NAME);
  }
  TSContDestroy(contp);
  return TS_EVENT_NONE;
}

int
accept_connection(TSCont contp, TSEvent event, void *edata)
{
  if (event != TS_EVENT_NET_ACCEPT) {
    TSError("[%s] unexpected accept event: %d", PLUGIN_NAME, event);
    return TS_EVENT_ERROR;
  }

  TSStatus("[%s] accepted connection", PLUGIN_NAME);
  TSVConnClose(static_cast<TSVConn>(edata));

  // Cancelling from inside the accept callback would close the socket under the accept pass that
  // delivered this connection, so it is done from a separate event under the same mutex.
  if (cancel_after_accept && accept_action != nullptr) {
    TSContScheduleOnPool(TSContCreate(cancel_accept, TSContMutexGet(contp)), 0, TS_THREAD_POOL_NET);
  }
  return TS_EVENT_NONE;
}
} // namespace

void
TSPluginInit(int argc, const char *argv[])
{
  TSPluginRegistrationInfo info{PLUGIN_NAME, "Apache Software Foundation", "dev@trafficserver.apache.org"};

  if (TSPluginRegister(&info) != TS_SUCCESS) {
    TSError("[%s] plugin registration failed", PLUGIN_NAME);
    return;
  }
  if (argc != 2 && argc != 3) {
    TSError("[%s] expected a port and an optional 'cancel'", PLUGIN_NAME);
    return;
  }
  int const port      = std::atoi(argv[1]);
  cancel_after_accept = argc == 3 && std::string_view{argv[2]} == "cancel";

  TSCont contp = TSContCreate(accept_connection, TSMutexCreate());

  TSMutexLock(TSContMutexGet(contp));
  accept_action = TSNetAccept(contp, port, AF_INET, 0);
  TSMutexUnlock(TSContMutexGet(contp));

  if (accept_action == nullptr) {
    TSError("[%s] failed to listen on port %d", PLUGIN_NAME, port);
    TSContDestroy(contp);
    return;
  }
  TSStatus("[%s] listening on port %d", PLUGIN_NAME, port);
}
