/*
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// Calls the intercept functions two times on one transaction. The path selects the calls:
//   /same:      TSHttpTxnIntercept two times with one continuation.
//   /mixed:     TSHttpTxnServerIntercept, then TSHttpTxnIntercept, with one continuation.
//   /different: TSHttpTxnIntercept with the continuation "first", then with "second".
// Like statichit, a continuation frees its state on TS_EVENT_NET_ACCEPT_FAILED.

#include <string_view>

#include <ts/ts.h>

namespace
{
#define PINAME "test_TSHttpTxnIntercept_twice"
char PIName[] = PINAME;

DbgCtl dbg_ctl{PIName};

constexpr std::string_view RESPONSE = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";

struct Intercept {
  char const      *name;
  TSVConn          vc          = nullptr;
  TSIOBuffer       req_buf     = nullptr;
  TSIOBufferReader req_reader  = nullptr;
  TSIOBuffer       resp_buf    = nullptr;
  TSIOBufferReader resp_reader = nullptr;
};

void
destroy(TSCont contp)
{
  auto *ic = static_cast<Intercept *>(TSContDataGet(contp));

  if (ic->vc != nullptr) {
    TSVConnClose(ic->vc);
  }
  if (ic->req_buf != nullptr) {
    TSIOBufferDestroy(ic->req_buf);
  }
  if (ic->resp_buf != nullptr) {
    TSIOBufferDestroy(ic->resp_buf);
  }
  delete ic;
  TSContDestroy(contp);
}

int
intercept_handler(TSCont contp, TSEvent event, void *edata)
{
  auto *ic = static_cast<Intercept *>(TSContDataGet(contp));

  switch (event) {
  case TS_EVENT_NET_ACCEPT:
    Dbg(dbg_ctl, "%s: accept", ic->name);
    ic->vc          = static_cast<TSVConn>(edata);
    ic->req_buf     = TSIOBufferCreate();
    ic->req_reader  = TSIOBufferReaderAlloc(ic->req_buf);
    ic->resp_buf    = TSIOBufferCreate();
    ic->resp_reader = TSIOBufferReaderAlloc(ic->resp_buf);
    TSVConnRead(ic->vc, contp, ic->req_buf, INT64_MAX);
    TSIOBufferWrite(ic->resp_buf, RESPONSE.data(), RESPONSE.size());
    TSVConnWrite(ic->vc, contp, ic->resp_reader, RESPONSE.size());
    break;
  case TS_EVENT_NET_ACCEPT_FAILED:
    Dbg(dbg_ctl, "%s: accept failed", ic->name);
    destroy(contp);
    break;
  case TS_EVENT_VCONN_READ_READY:
    TSIOBufferReaderConsume(ic->req_reader, TSIOBufferReaderAvail(ic->req_reader));
    break;
  case TS_EVENT_VCONN_WRITE_READY:
    break;
  default:
    destroy(contp);
    break;
  }
  return 0;
}

TSCont
make_intercept(char const *name)
{
  TSCont contp = TSContCreate(intercept_handler, TSMutexCreate());

  TSContDataSet(contp, new Intercept{name});
  return contp;
}

void
handle_read_request_hdr(TSHttpTxn txnp)
{
  TSMBuffer bufp;
  TSMLoc    hdr;
  TSMLoc    url;
  int       len = 0;

  if (TSHttpTxnClientReqGet(txnp, &bufp, &hdr) == TS_SUCCESS && TSHttpHdrUrlGet(bufp, hdr, &url) == TS_SUCCESS) {
    char const      *start = TSUrlPathGet(bufp, url, &len);
    std::string_view path{
      start != nullptr ? std::string_view{start, static_cast<size_t>(len)}
          : std::string_view{}
    };

    if (path == "same") {
      TSCont contp = make_intercept("same");
      TSHttpTxnIntercept(contp, txnp);
      TSHttpTxnIntercept(contp, txnp);
    } else if (path == "mixed") {
      TSCont contp = make_intercept("mixed");
      TSHttpTxnServerIntercept(contp, txnp);
      TSHttpTxnIntercept(contp, txnp);
    } else if (path == "different") {
      TSHttpTxnIntercept(make_intercept("first"), txnp);
      TSHttpTxnIntercept(make_intercept("second"), txnp);
    }
    TSHandleMLocRelease(bufp, hdr, url);
    TSHandleMLocRelease(bufp, TS_NULL_MLOC, hdr);
  }
  TSHttpTxnReenable(txnp, TS_EVENT_HTTP_CONTINUE);
}

int
global_handler(TSCont, TSEvent event, void *edata)
{
  if (event == TS_EVENT_HTTP_READ_REQUEST_HDR) {
    handle_read_request_hdr(static_cast<TSHttpTxn>(edata));
  }
  return 0;
}

} // end anonymous namespace

void
TSPluginInit(int /* argc ATS_UNUSED */, const char ** /* argv ATS_UNUSED */)
{
  TSPluginRegistrationInfo info;

  info.plugin_name   = PIName;
  info.vendor_name   = "Apache Software Foundation";
  info.support_email = "dev@trafficserver.apache.org";

  if (TSPluginRegister(&info) != TS_SUCCESS) {
    TSError(PINAME ": Plugin registration failed");
    return;
  }

  TSHttpHookAdd(TS_HTTP_READ_REQUEST_HDR_HOOK, TSContCreate(global_handler, TSMutexCreate()));
}
