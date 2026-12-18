/** @file

  A TS_HTTP_SELECT_ALT_HOOK plugin that tries to write the cached request and response it is shown. Those headers live
  in the cached document's buffer, which other readers share, so every write must be refused. The plugin counts the
  writes the API accepted and refused, and reports the running totals since it loaded on each client response as
  X-Alt-Writes-Accepted and X-Alt-Writes-Refused.

  @section license License

  Licensed to the Apache Software Foundation (ASF) under one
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
 */

#include <ts/ts.h>

#include <atomic>
#include <string>
#include <string_view>

namespace
{
constexpr char PLUGIN_NAME[] = "http_alt_info_readonly";

std::atomic<int> accepted{0};
std::atomic<int> refused{0};

void
count(TSReturnCode rc)
{
  ++(rc == TS_SUCCESS ? accepted : refused);
}

void
try_writes(TSMBuffer buffer, TSMLoc header, bool response)
{
  TSMLoc field = TSMimeHdrFieldFind(buffer, header, "X-Orig", -1);
  if (field != TS_NULL_MLOC) {
    count(TSMimeHdrFieldValueStringSet(buffer, header, field, -1, "plugin", -1));
    count(TSMimeHdrFieldDestroy(buffer, header, field));
    TSHandleMLocRelease(buffer, header, field);
  }

  TSMLoc added = TS_NULL_MLOC;
  if (TSMimeHdrFieldCreateNamed(buffer, header, "X-Plugin", -1, &added) == TS_SUCCESS) {
    count(TS_SUCCESS);
    TSMimeHdrFieldAppend(buffer, header, added);
    TSHandleMLocRelease(buffer, header, added);
  } else {
    count(TS_ERROR);
  }

  if (response) {
    count(TSHttpHdrStatusSet(buffer, header, TS_HTTP_STATUS_INTERNAL_SERVER_ERROR));
    count(TSHttpHdrReasonSet(buffer, header, "Plugin", -1));
  } else {
    TSMLoc url = TS_NULL_MLOC;
    if (TSHttpHdrUrlGet(buffer, header, &url) == TS_SUCCESS) {
      count(TSUrlHostSet(buffer, url, "plugin.example.com", -1));
      count(TSUrlPathSet(buffer, url, "plugin", -1));
      TSHandleMLocRelease(buffer, header, url);
    }
  }

  // Creating a header allocates in the buffer's heap, so it is a write as well.
  count(TSHttpHdrCreate(buffer) != TS_NULL_MLOC ? TS_SUCCESS : TS_ERROR);
}

int
select_alternate(TSCont /* contp ATS_UNUSED */, TSEvent event, void *edata)
{
  TSAssert(event == TS_EVENT_HTTP_SELECT_ALT);

  auto      alt_info = static_cast<TSHttpAltInfo>(edata);
  TSMBuffer buffer;
  TSMLoc    header;

  if (TSHttpAltInfoCachedReqGet(alt_info, &buffer, &header) == TS_SUCCESS) {
    try_writes(buffer, header, false);
    TSHandleMLocRelease(buffer, TS_NULL_MLOC, header);
  }
  if (TSHttpAltInfoCachedRespGet(alt_info, &buffer, &header) == TS_SUCCESS) {
    try_writes(buffer, header, true);
    TSHandleMLocRelease(buffer, TS_NULL_MLOC, header);
  }
  TSHttpAltInfoQualitySet(alt_info, 1.0F);
  return 0;
}

void
add_count(TSMBuffer buffer, TSMLoc header, std::string_view name, int value)
{
  TSMLoc field = TS_NULL_MLOC;
  if (TSMimeHdrFieldCreateNamed(buffer, header, name.data(), name.size(), &field) != TS_SUCCESS) {
    return;
  }
  std::string const text = std::to_string(value);
  TSMimeHdrFieldValueStringSet(buffer, header, field, -1, text.data(), text.size());
  TSMimeHdrFieldAppend(buffer, header, field);
  TSHandleMLocRelease(buffer, header, field);
}

int
send_response(TSCont /* contp ATS_UNUSED */, TSEvent /* event ATS_UNUSED */, void *edata)
{
  auto      txnp = static_cast<TSHttpTxn>(edata);
  TSMBuffer buffer;
  TSMLoc    header;

  if (TSHttpTxnClientRespGet(txnp, &buffer, &header) == TS_SUCCESS) {
    add_count(buffer, header, "X-Alt-Writes-Accepted", accepted.load());
    add_count(buffer, header, "X-Alt-Writes-Refused", refused.load());
    TSHandleMLocRelease(buffer, TS_NULL_MLOC, header);
  }
  TSHttpTxnReenable(txnp, TS_EVENT_HTTP_CONTINUE);
  return 0;
}
} // namespace

void
TSPluginInit(int /* argc ATS_UNUSED */, const char ** /* argv ATS_UNUSED */)
{
  TSPluginRegistrationInfo info;

  info.plugin_name   = PLUGIN_NAME;
  info.vendor_name   = "Apache Software Foundation";
  info.support_email = "dev@trafficserver.apache.org";

  if (TSPluginRegister(&info) != TS_SUCCESS) {
    TSError("[%s] plugin registration failed", PLUGIN_NAME);
    return;
  }

  TSHttpHookAdd(TS_HTTP_SELECT_ALT_HOOK, TSContCreate(select_alternate, nullptr));
  TSHttpHookAdd(TS_HTTP_SEND_RESPONSE_HDR_HOOK, TSContCreate(send_response, nullptr));
}
