/** @file

  Implements RFC 5861 (HTTP Cache-Control Extensions for Stale Content)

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

#include "stale_response.h"
#include "BodyData.h"
#include "CacheUpdate.h"
#include "DirectiveParser.h"
#include "MurmurHash3.h"
#include "ServerIntercept.h"

#include "swoc/TextView.h"
#include "ts/apidefs.h"
#include "ts/remap.h"
#include "ts/remap_version.h"
#include "ts_wrap.h"

#include <arpa/inet.h>
#include <cinttypes>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <getopt.h>
#include <string>

using namespace std;

const char PLUGIN_TAG[]     = "stale_response";
const char PLUGIN_TAG_BAD[] = "stale_response_bad";

DEF_DBG_CTL(TAG)
DEF_DBG_CTL(TAG_BAD)
DEF_DBG_CTL(TAG_BODY)

static const char VENDOR_NAME[]   = "Apache Software Foundation";
static const char SUPPORT_EMAIL[] = "dev@trafficserver.apache.org";

static const char HTTP_VALUE_STALE_WARNING[]    = "110 Response is stale";
static const char SIE_SERVER_INTERCEPT_HEADER[] = "@X-CCExtensions-Sie-Intercept";
static const char HTTP_VALUE_SERVER_INTERCEPT[] = "1";

/*-----------------------------------------------------------------------------------------------*/
static ResponseInfo *
create_response_info(void)
{
  ResponseInfo *resp_info = static_cast<ResponseInfo *>(TSmalloc(sizeof(ResponseInfo)));

  resp_info->http_hdr_buf = TSMBufferCreate();
  resp_info->http_hdr_loc = TSHttpHdrCreate(resp_info->http_hdr_buf);
  resp_info->parser       = TSHttpParserCreate();
  resp_info->parsed       = false;
  resp_info->status       = TS_HTTP_STATUS_NONE;

  return resp_info;
}

/*-----------------------------------------------------------------------------------------------*/
static void
free_response_info(ResponseInfo *resp_info)
{
  TSHandleMLocRelease(resp_info->http_hdr_buf, TS_NULL_MLOC, resp_info->http_hdr_loc);
  TSMBufferDestroy(resp_info->http_hdr_buf);
  TSHttpParserDestroy(resp_info->parser);
  TSfree(resp_info);
}

/*-----------------------------------------------------------------------------------------------*/
static RequestInfo *
create_request_info(TSHttpTxn txnp)
{
  RequestInfo *req_info = static_cast<RequestInfo *>(TSmalloc(sizeof(RequestInfo)));

  TSMBuffer hdr_url_buf;
  TSMLoc    hdr_url_loc;

  if (TSHttpTxnClientReqGet(txnp, &hdr_url_buf, &hdr_url_loc) != TS_SUCCESS) {
    SRDBG(TAG_BAD, "[%s] TSHttpTxnClientReqGet failed!", __FUNCTION__);
    TSfree(req_info);
    return nullptr;
  }

  // this only seems to be correct/consistent if done in http read request header state
  char *url = TSHttpTxnEffectiveUrlStringGet(txnp, &req_info->effective_url_length);
  if (url == nullptr) {
    SRDBG(TAG_BAD, "[%s] TSHttpTxnEffectiveUrlStringGet failed!", __FUNCTION__);
    TSHandleMLocRelease(hdr_url_buf, TS_NULL_MLOC, hdr_url_loc);
    TSfree(req_info);
    return nullptr;
  }
  req_info->effective_url = TSstrndup(url, req_info->effective_url_length);
  TSfree(url);

  // copy the headers
  req_info->http_hdr_buf = TSMBufferCreate();
  req_info->http_hdr_loc = TS_NULL_MLOC;
  if (TSHttpHdrClone(req_info->http_hdr_buf, hdr_url_buf, hdr_url_loc, &(req_info->http_hdr_loc)) != TS_SUCCESS) {
    SRDBG(TAG_BAD, "[%s] TSHttpHdrClone failed!", __FUNCTION__);
    TSHandleMLocRelease(hdr_url_buf, TS_NULL_MLOC, hdr_url_loc);
    TSMBufferDestroy(req_info->http_hdr_buf);
    TSfree(req_info->effective_url);
    TSfree(req_info);
    return nullptr;
  }
  // release the client request
  TSHandleMLocRelease(hdr_url_buf, TS_NULL_MLOC, hdr_url_loc);

  // This clone is re-injected as an internal request, where the intercept
  // header is trusted as our own. A client must not be able to smuggle one in.
  strip_intercept_header(req_info->http_hdr_buf, req_info->http_hdr_loc);

  // It turns out that the client_addr field isn't used if the request
  // is internal.  Cannot fetch a real client address in that case anyway
  if (!TSHttpTxnIsInternal(txnp)) {
    // copy client addr
    req_info->client_addr = reinterpret_cast<struct sockaddr *>(TSmalloc(sizeof(struct sockaddr)));
    memmove(req_info->client_addr, TSHttpTxnClientAddrGet(txnp), sizeof(struct sockaddr));
  } else {
    req_info->client_addr = nullptr;
  }

  // create the lookup key fron the effective url
  MurmurHash3_x86_32(req_info->effective_url, req_info->effective_url_length, c_hashSeed, &(req_info->key_hash));

  SRDBG(TAG, "[%s] {%u} url=[%s]", __FUNCTION__, req_info->key_hash, req_info->effective_url);

  return req_info;
}

/*-----------------------------------------------------------------------------------------------*/
static void
free_request_info(RequestInfo *req_info)
{
  TSfree(req_info->effective_url);
  TSHandleMLocRelease(req_info->http_hdr_buf, TS_NULL_MLOC, req_info->http_hdr_loc);
  TSMBufferDestroy(req_info->http_hdr_buf);
  TSfree(req_info->client_addr);
  TSfree(req_info);
}

/*-----------------------------------------------------------------------------------------------*/
static StateInfo *
create_state_info(TSHttpTxn txnp, TSCont contp)
{
  StateInfo *state = new StateInfo(txnp, contp);
  state->req_info  = create_request_info(txnp);
  if (state->req_info == nullptr) {
    delete state;
    return nullptr;
  }
  return state;
}

/*-----------------------------------------------------------------------------------------------*/
void
body_memory_release(ConfigInfo *plugin_config, BodyData *pBody)
{
  if (!pBody) {
    return;
  }

  TSMutexLock(plugin_config->body_data_mutex);
  int64_t memory_accounted = pBody->memory_accounted;
  pBody->memory_accounted  = 0;
  if (memory_accounted > 0) {
    plugin_config->body_data_memory_usage -= memory_accounted;
    if (plugin_config->body_data_memory_usage < 0) {
      plugin_config->body_data_memory_usage = 0;
    }
  }
  TSMutexUnlock(plugin_config->body_data_mutex);
}

/*-----------------------------------------------------------------------------------------------*/
static void
free_state_info(StateInfo *state)
{
  // clean up states copy of url
  if (state->pristine_url) {
    TSfree(state->pristine_url);
  }
  state->pristine_url = nullptr;

  // bunch of buffers state has created
  if (state->req_io_buf_reader) {
    TSIOBufferReaderFree(state->req_io_buf_reader);
  }
  state->req_io_buf_reader = nullptr;
  if (state->req_io_buf) {
    TSIOBufferDestroy(state->req_io_buf);
  }
  state->req_io_buf = nullptr;
  if (state->resp_io_buf_reader) {
    TSIOBufferReaderFree(state->resp_io_buf_reader);
  }
  state->resp_io_buf_reader = nullptr;
  if (state->resp_io_buf) {
    TSIOBufferDestroy(state->resp_io_buf);
  }
  state->resp_io_buf = nullptr;

  // dont think these need cleanup
  // state->r_vio
  // state->w_vio
  // state->vconn

  // clean up request and response data state created
  if (state->req_info) {
    free_request_info(state->req_info);
  }
  state->req_info = nullptr;
  if (state->resp_info) {
    free_response_info(state->resp_info);
  }
  state->resp_info = nullptr;

  // this should be null but check and delete
  if (state->sie_body) {
    body_memory_release(state->plugin_config, state->sie_body);
    delete state->sie_body;
  }
  state->sie_body = nullptr;

  // this is a temp pointer do not delete
  // state->cur_save_body

  delete state;
}

/*-----------------------------------------------------------------------------------------------*/
int64_t
aync_memory_total_add(ConfigInfo *plugin_config, int64_t change)
{
  int64_t          total;
  TSMutexLockGuard lock(plugin_config->body_data_mutex);

  plugin_config->body_data_memory_usage += change;
  total                                  = plugin_config->body_data_memory_usage;

  return total;
}
/*-----------------------------------------------------------------------------------------------*/
inline int64_t
aync_memory_total_get(ConfigInfo *plugin_config)
{
  return aync_memory_total_add(plugin_config, 0);
}

/*-----------------------------------------------------------------------------------------------*/
BodyData *
async_check_active(uint32_t key_hash, ConfigInfo *plugin_config)
{
  BodyData *pFound = nullptr;
  TSMutexLock(plugin_config->body_data_mutex);
  UintBodyMap::iterator pos = plugin_config->body_data->find(key_hash);
  if (pos != plugin_config->body_data->end()) {
    pFound = pos->second;
    ;
  }
  TSMutexUnlock(plugin_config->body_data_mutex);

  SRDBG(TAG, "[%s] {%u} pFound=%p", __FUNCTION__, key_hash, pFound);
  return pFound;
}

/*-----------------------------------------------------------------------------------------------*/
bool
async_check_and_add_active(uint32_t key_hash, ConfigInfo *plugin_config)
{
  bool isNew = false;
  TSMutexLock(plugin_config->body_data_mutex);
  UintBodyMap::iterator pos = plugin_config->body_data->find(key_hash);
  if (pos == plugin_config->body_data->end()) {
    BodyData *pNew        = new BodyData();
    pNew->key_hash        = key_hash;
    pNew->key_hash_active = true;
    plugin_config->body_data->insert(make_pair(key_hash, pNew));
    isNew = true;
  }
  int tempSize = plugin_config->body_data->size();
  TSMutexUnlock(plugin_config->body_data_mutex);

  SRDBG(TAG, "[%s] {%u} isNew=%d size=%d", __FUNCTION__, key_hash, isNew, tempSize);
  return isNew;
}

/*-----------------------------------------------------------------------------------------------*/
bool
add_header(TSMBuffer &reqp, TSMLoc &hdr_loc, string header, string value)
{
  bool bReturn = false;
  if (value.size() <= 0) {
    SRDBG(TAG, "\tWould set header %s to an empty value, skipping", header.c_str());
  } else {
    TSMLoc new_field;

    if (TS_SUCCESS == TSMimeHdrFieldCreateNamed(reqp, hdr_loc, header.data(), header.size(), &new_field)) {
      if (TS_SUCCESS == TSMimeHdrFieldValueStringInsert(reqp, hdr_loc, new_field, -1, value.data(), value.size())) {
        if (TS_SUCCESS == TSMimeHdrFieldAppend(reqp, hdr_loc, new_field)) {
          SRDBG(TAG, "\tAdded header %s: %s", header.c_str(), value.c_str());
          bReturn = true;
        }
      } else {
        TSMimeHdrFieldDestroy(reqp, hdr_loc, new_field);
      }
      TSHandleMLocRelease(reqp, hdr_loc, new_field);
    }
  }
  return bReturn;
}
/*-----------------------------------------------------------------------------------------------*/
bool
async_remove_active(uint32_t key_hash, ConfigInfo *plugin_config)
{
  bool wasActive = false;
  TSMutexLock(plugin_config->body_data_mutex);
  UintBodyMap::iterator pos = plugin_config->body_data->find(key_hash);
  if (pos != plugin_config->body_data->end()) {
    plugin_config->body_data_memory_usage -= (pos->second)->memory_accounted;
    if (plugin_config->body_data_memory_usage < 0) {
      plugin_config->body_data_memory_usage = 0;
    }
    (pos->second)->memory_accounted = 0;
    delete pos->second;
    plugin_config->body_data->erase(pos);
    wasActive = true;
  }
  int tempSize = plugin_config->body_data->size();
  TSMutexUnlock(plugin_config->body_data_mutex);

  SRDBG(TAG, "[%s] {%u} wasActive=%d size=%d", __FUNCTION__, key_hash, wasActive, tempSize);
  return wasActive;
}
/*-----------------------------------------------------------------------------------------------*/
bool
async_intercept_active(uint32_t key_hash, ConfigInfo *plugin_config)
{
  bool interceptActive = false;
  TSMutexLock(plugin_config->body_data_mutex);
  UintBodyMap::iterator pos = plugin_config->body_data->find(key_hash);
  if (pos != plugin_config->body_data->end()) {
    interceptActive = pos->second->intercept_active;
  }
  TSMutexUnlock(plugin_config->body_data_mutex);

  SRDBG(TAG, "[%s] {%u} interceptActive=%d", __FUNCTION__, key_hash, interceptActive);
  return interceptActive;
}

/*-----------------------------------------------------------------------------------------------*/
void
send_stale_response(StateInfo *state)
{
  // force to use age header
  if (TSHttpTxnConfigIntSet(state->txnp, TS_CONFIG_HTTP_INSERT_AGE_IN_RESPONSE, 1) != TS_SUCCESS) {
    SRDBG(TAG_BAD, "[%s] {%u} TSHttpTxnConfigIntSet(INSERT_AGE_IN_RESPONSE) failed", __FUNCTION__, state->req_info->key_hash);
  }
  // add send response header hook for warning header
  TSHttpTxnHookAdd(state->txnp, TS_HTTP_SEND_RESPONSE_HDR_HOOK, state->transaction_contp);
  // set cache as fresh
  if (TSHttpTxnCacheLookupStatusSet(state->txnp, TS_CACHE_LOOKUP_HIT_FRESH) != TS_SUCCESS) {
    SRDBG(TAG_BAD, "[%s] {%u} TSHttpTxnCacheLookupStatusSet failed", __FUNCTION__, state->req_info->key_hash);
  }
}

/*-----------------------------------------------------------------------------------------------*/
static CachedHeaderInfo *
get_cached_header_info(StateInfo *state)
{
  TSHttpTxn         txnp = state->txnp;
  CachedHeaderInfo *chi;
  TSMBuffer         cr_buf;
  TSMLoc            cr_hdr_loc, cr_date_loc, cr_cache_control_loc, cr_cache_control_dup_loc;
  int               cr_cache_control_count = 0;

  chi = static_cast<CachedHeaderInfo *>(TSmalloc(sizeof(CachedHeaderInfo)));

  chi->date    = 0;
  chi->max_age = 0;

  // -1 is used as a placeholder for the following two meaning that their
  // respective directives were not in the Cache-Control header.
  chi->stale_while_revalidate = -1;
  chi->stale_if_error         = -1;

  if (TSHttpTxnCachedRespGet(txnp, &cr_buf, &cr_hdr_loc) == TS_SUCCESS) {
    cr_date_loc = TSMimeHdrFieldFind(cr_buf, cr_hdr_loc, TS_MIME_FIELD_DATE, TS_MIME_LEN_DATE);
    if (cr_date_loc != TS_NULL_MLOC) {
      chi->date = TSMimeHdrFieldValueDateGet(cr_buf, cr_hdr_loc, cr_date_loc);
      TSHandleMLocRelease(cr_buf, cr_hdr_loc, cr_date_loc);
    }

    cr_cache_control_loc = TSMimeHdrFieldFind(cr_buf, cr_hdr_loc, TS_MIME_FIELD_CACHE_CONTROL, TS_MIME_LEN_CACHE_CONTROL);

    while (cr_cache_control_loc != TS_NULL_MLOC) {
      cr_cache_control_count = TSMimeHdrFieldValuesCount(cr_buf, cr_hdr_loc, cr_cache_control_loc);

      DirectiveParser directives;
      for (int i = 0; i < cr_cache_control_count; ++i) {
        int         val_len = 0;
        char const *v       = TSMimeHdrFieldValueStringGet(cr_buf, cr_hdr_loc, cr_cache_control_loc, i, &val_len);
        SRDBG(TAG, "Processing directives: %.*s", val_len, v);
        swoc::TextView cache_control_value{v, static_cast<size_t>(val_len)};
        directives.merge(DirectiveParser{cache_control_value});
      }
      SRDBG(TAG, "max-age: %ld, stale-while-revalidate: %ld, stale-if-error: %ld", directives.get_max_age(),
            directives.get_stale_while_revalidate(), directives.get_stale_if_error());
      if (directives.get_max_age() >= 0) {
        chi->max_age = directives.get_max_age();
      }
      if (directives.get_stale_while_revalidate() >= 0) {
        chi->stale_while_revalidate = directives.get_stale_while_revalidate();
      }
      if (directives.get_stale_if_error() >= 0) {
        chi->stale_if_error = directives.get_stale_if_error();
      }

      cr_cache_control_dup_loc = TSMimeHdrFieldNextDup(cr_buf, cr_hdr_loc, cr_cache_control_loc);
      TSHandleMLocRelease(cr_buf, cr_hdr_loc, cr_cache_control_loc);
      cr_cache_control_loc = cr_cache_control_dup_loc;
    }
    TSHandleMLocRelease(cr_buf, TS_NULL_MLOC, cr_hdr_loc);
  }

  SRDBG(TAG, "[%s] item_count=%d max_age=%ld swr=%ld sie=%ld", __FUNCTION__, cr_cache_control_count, chi->max_age,
        chi->stale_while_revalidate, chi->stale_if_error);

  // load the config mins/default
  if ((chi->stale_if_error == -1) && state->plugin_config->stale_if_error_default) {
    chi->stale_if_error = state->plugin_config->stale_if_error_default;
  }

  if (state->plugin_config->stale_if_error_override > chi->stale_if_error) {
    chi->stale_if_error = state->plugin_config->stale_if_error_override;
  }

  if ((chi->stale_while_revalidate == -1) && state->plugin_config->stale_while_revalidate_default) {
    chi->stale_while_revalidate = state->plugin_config->stale_while_revalidate_default;
  }

  if (state->plugin_config->stale_while_revalidate_override > chi->stale_while_revalidate) {
    chi->stale_while_revalidate = state->plugin_config->stale_while_revalidate_override;
  }

  // The callers use the stale-while-revalidate and stale-if-error values for
  // calulations and do not expect nor need -1 values for non-existent
  // directives as we did above. Now that we've handled the user configured
  // defaults, we can assume "not set" is a value of 0.
  chi->stale_while_revalidate = std::max(chi->stale_while_revalidate, 0l);
  chi->stale_if_error         = std::max(chi->stale_if_error, 0l);

  SRDBG(TAG, "[%s] after defaults item_count=%d max_age=%ld swr=%ld sie=%ld", __FUNCTION__, cr_cache_control_count, chi->max_age,
        chi->stale_while_revalidate, chi->stale_if_error);

  return chi;
}

/*-----------------------------------------------------------------------------------------------*/
/** Record that the current origin fetch exceeded the plugin body memory cap.
 *
 * This centralizes the transition into the over-memory state so callers do not
 * double-count the condition in the plugin statistic.
 *
 * @param[in,out] state Fetch state that should fall back instead of saving the
 * new origin response.
 */
static void
fetch_mark_over_max_memory(StateInfo *state)
{
  if (state->over_max_memory) {
    return;
  }

  state->over_max_memory = true;
  SRDBG(TAG, "[%s] {%u} Over memory usage %" PRId64, __FUNCTION__, state->req_info->key_hash,
        aync_memory_total_get(state->plugin_config));
  TSStatIntIncrement(state->plugin_config->rfc_stat_memory_over, 1);
}

/*-----------------------------------------------------------------------------------------------*/
/** Try to reserve plugin body memory for data about to be appended to a body.
 *
 * This keeps the plugin-wide memory total and the per-body accounting in sync:
 * the aggregate enforces the configured cap, while @a pBody records exactly how
 * much this object must release later.
 *
 * @param[in,out] plugin_config Plugin configuration that owns the shared memory
 * accounting state.
 * @param[in,out] pBody Body buffer receiving the reserved data.
 * @param[in] size Number of bytes to reserve.
 * @return @c true if the reservation fits within the cap, or @a size is zero or
 * negative; @c false if reserving @a size would exceed the cap.
 */
static bool
body_memory_reserve(ConfigInfo *plugin_config, BodyData *pBody, int64_t size)
{
  bool reserved = false;

  if (size <= 0) {
    return true;
  }

  TSMutexLock(plugin_config->body_data_mutex);
  if (size <= plugin_config->max_body_data_memory_usage - plugin_config->body_data_memory_usage) {
    plugin_config->body_data_memory_usage += size;
    pBody->memory_accounted               += size;
    reserved                               = true;
  }
  TSMutexUnlock(plugin_config->body_data_mutex);

  return reserved;
}

/*-----------------------------------------------------------------------------------------------*/
/** Determine how many origin response bytes an SIE/SWR fetch should read.
 *
 * This returns one byte more than the configured finite cap so the read path can
 * detect an oversized origin response. The returned value is passed to
 * @c TSVConnRead in @c fetch_resource(); any overflow byte then reaches
 * @c fetch_save_response(), where @c body_memory_reserve() rejects the chunk and
 * the fetch is marked over-memory instead of being treated as a successful,
 * exactly-at-cap response.
 *
 * @param[in] plugin_config Plugin configuration holding the body memory cap.
 * @return The VConn read limit to use for the origin fetch.
 */
static int64_t
fetch_read_limit(ConfigInfo *plugin_config)
{
  int64_t limit = plugin_config->max_body_data_memory_usage;

  if (limit < 0) {
    return 0;
  }
  if (limit == INT64_MAX) {
    return INT64_MAX;
  }
  // The `+ 1` is for a sentinel byte marking overflow. See the function comment above for details.
  return limit + 1;
}

/*-----------------------------------------------------------------------------------------------*/
static bool
fetch_save_response(StateInfo *state, BodyData *pBody)
{
  TSIOBufferBlock block;
  int64_t         avail;
  char const     *start;
  block = TSIOBufferReaderStart(state->resp_io_buf_reader);
  while (block != nullptr) {
    start = TSIOBufferBlockReadStart(block, state->resp_io_buf_reader, &avail);
    if (avail > 0) {
      if (!body_memory_reserve(state->plugin_config, pBody, avail)) {
        fetch_mark_over_max_memory(state);
        return false;
      }
      pBody->addChunk(start, avail);
    }
    block = TSIOBufferBlockNext(block);
  }

  return true;
}

/*-----------------------------------------------------------------------------------------------*/
static void
fetch_parse_response(StateInfo *state)
{
  TSIOBufferBlock block;
  TSParseResult   pr = TS_PARSE_CONT;
  int64_t         avail;
  char const     *start;

  block = TSIOBufferReaderStart(state->resp_io_buf_reader);

  while ((pr == TS_PARSE_CONT) && (block != nullptr)) {
    start = TSIOBufferBlockReadStart(block, state->resp_io_buf_reader, &avail);
    if (avail > 0) {
      pr = TSHttpHdrParseResp(state->resp_info->parser, state->resp_info->http_hdr_buf, state->resp_info->http_hdr_loc, &start,
                              (start + avail));
    }
    block = TSIOBufferBlockNext(block);
  }

  if (pr != TS_PARSE_CONT) {
    state->resp_info->status = TSHttpHdrStatusGet(state->resp_info->http_hdr_buf, state->resp_info->http_hdr_loc);
    state->resp_info->parsed = true;
    SRDBG(TAG, "[%s] {%u} HTTP Status: %d", __FUNCTION__, state->req_info->key_hash, state->resp_info->status);
  }
}

/*-----------------------------------------------------------------------------------------------*/
static bool
fetch_read_the_data(StateInfo *state)
{
  if (!state->resp_info->parsed) {
    fetch_parse_response(state);
  }

  int64_t avail = TSIOBufferReaderAvail(state->resp_io_buf_reader);
  if (avail == TS_ERROR) {
    TSError("[%s] Error while getting number of bytes available", __FUNCTION__);
    state->fetch_error = true;
    return false;
  }

  if (state->sie_active && state->resp_info->parsed && valid_sie_status(state->resp_info->status)) {
    TSIOBufferReaderConsume(state->resp_io_buf_reader, avail);
    TSVIONDoneSet(state->r_vio, TSVIONDoneGet(state->r_vio) + avail);
    return false;
  }

  if (state->cur_save_body) {
    if (!fetch_save_response(state, state->cur_save_body)) {
      TSIOBufferReaderConsume(state->resp_io_buf_reader, avail);
      TSVIONDoneSet(state->r_vio, TSVIONDoneGet(state->r_vio) + avail);
      return false;
    }
  } else {
    SRDBG(TAG_BAD, "[%s] no BodyData", __FUNCTION__);
  }

  TSIOBufferReaderConsume(state->resp_io_buf_reader, avail);
  TSVIONDoneSet(state->r_vio, TSVIONDoneGet(state->r_vio) + avail);
  return true;
}

/*-----------------------------------------------------------------------------------------------*/
static void
fetch_finish(StateInfo *state)
{
  bool const         response_header_parsed = state->resp_info && state->resp_info->parsed;
  TSHttpStatus const response_status        = response_header_parsed ? state->resp_info->status : TS_HTTP_STATUS_NONE;
  bool const         fetch_failed           = state->fetch_error || (!response_header_parsed && !state->over_max_memory);

  if (!response_header_parsed) {
    SRDBG(TAG_BAD, "[%s] {%u} origin response header was not parsed", __FUNCTION__, state->req_info->key_hash);
  }

  SRDBG(TAG, "[%s] {%u} swr=%d sie=%d", __FUNCTION__, state->req_info->key_hash, state->swr_active, state->sie_active);
  if (state->swr_active) {
    SRDBG(TAG, "[%s] {%u} SWR Unlock URL / Post request", __FUNCTION__, state->req_info->key_hash);
    if (fetch_failed) {
      SRDBG(TAG_BAD, "[%s] {%u} SWR fetch failed", __FUNCTION__, state->req_info->key_hash);
      if (!async_remove_active(state->req_info->key_hash, state->plugin_config)) {
        SRDBG(TAG_BAD, "[%s] {%u} didnt delete async active", __FUNCTION__, state->req_info->key_hash);
      }
    } else if (state->over_max_memory) {
      SRDBG(TAG, "[%s] {%u} SWR response exceeded memory limit", __FUNCTION__, state->req_info->key_hash);
      if (!async_remove_active(state->req_info->key_hash, state->plugin_config)) {
        SRDBG(TAG_BAD, "[%s] {%u} didnt delete async active", __FUNCTION__, state->req_info->key_hash);
      }
    } else if (state->sie_active && valid_sie_status(response_status)) {
      SRDBG(TAG, "[%s] {%u} SWR Bad Data skipping", __FUNCTION__, state->req_info->key_hash);
      if (!async_remove_active(state->req_info->key_hash, state->plugin_config)) {
        SRDBG(TAG_BAD, "[%s] {%u} didnt delete async active", __FUNCTION__, state->req_info->key_hash);
      }
    } else {
      // this will place the new data in cache by server intercept
      intercept_fetch_the_url(state);
    }
  } else // state->sie_active
  {
    SRDBG(TAG, "[%s] {%u} SIE in sync path Reenable %d", __FUNCTION__, state->req_info->key_hash, response_status);
    if (valid_sie_status(response_status)) {
      SRDBG(TAG, "[%s] {%u} SIE sending stale data", __FUNCTION__, state->req_info->key_hash);
      if (state->plugin_config->log_info.object &&
          (state->plugin_config->log_info.all || state->plugin_config->log_info.stale_if_error)) {
        CachedHeaderInfo *chi = get_cached_header_info(state);
        TSTextLogObjectWrite(state->plugin_config->log_info.object, "stale-if-error: %ld - %ld < %ld + %ld %s", state->txn_start,
                             chi->date, chi->max_age, chi->stale_if_error, state->req_info->effective_url);
        TSfree(chi);
      }
      // send out the stale data
      send_stale_response(state);
    } else if (fetch_failed) {
      SRDBG(TAG_BAD, "[%s] SIE {%u} fetch failed; sending stale data", __FUNCTION__, state->req_info->key_hash);
      send_stale_response(state);
    } else if (state->over_max_memory) {
      SRDBG(TAG, "[%s] SIE {%u} response exceeded memory limit; sending stale data", __FUNCTION__, state->req_info->key_hash);
      send_stale_response(state);
    } else {
      SRDBG(TAG, "[%s] SIE {%u} sending new data", __FUNCTION__, state->req_info->key_hash);
      // load the data as if we are OS by ServerIntercept
      BodyData *pBody = state->sie_body;
      state->sie_body = nullptr;
      // ServerIntercept will delete the body and send the data to the client
      // Add sie_server_intercept header.
      TSMBuffer buf;
      TSMLoc    hdr_loc;
      if (TSHttpTxnClientReqGet(state->txnp, &buf, &hdr_loc) != TS_SUCCESS) {
        SRDBG(TAG_BAD, "[%s] {%u} TSHttpTxnClientReqGet failed", __FUNCTION__, state->req_info->key_hash);
        TSError("stale_response [%s] error inserting header %s", __FUNCTION__, SIE_SERVER_INTERCEPT_HEADER);
      } else {
        if (!add_header(buf, hdr_loc, SIE_SERVER_INTERCEPT_HEADER, HTTP_VALUE_SERVER_INTERCEPT)) {
          TSError("stale_response [%s] error inserting header %s", __FUNCTION__, SIE_SERVER_INTERCEPT_HEADER);
        }
        TSHandleMLocRelease(buf, TS_NULL_MLOC, hdr_loc);
      }
      serverInterceptSetup(state->txnp, pBody, state->plugin_config);
      // This was TSHttpTxnNewCacheLookupDo -- now we just use the copy we have
    }
    TSHttpTxnReenable(state->txnp, TS_EVENT_HTTP_CONTINUE);
  }
}

/*-----------------------------------------------------------------------------------------------*/
static int
fetch_consume(TSCont contp, TSEvent event, void * /* edata ATS_UNUSED */)
{
  StateInfo *state;
  state = static_cast<StateInfo *>(TSContDataGet(contp));

  switch (event) {
  case TS_EVENT_VCONN_WRITE_READY:
    // We shouldn't get here because we specify the exact size of the buffer.
    SRDBG(TAG, "[%s] {%u} Write Ready", __FUNCTION__, state->req_info->key_hash);
    // fallthrough
  case TS_EVENT_VCONN_WRITE_COMPLETE:
    SRDBG(TAG, "[%s] {%u} Write Complete", __FUNCTION__, state->req_info->key_hash);
    break;

  case TS_EVENT_VCONN_READ_READY:
    // save the data and parse header if needed
    if (fetch_read_the_data(state)) {
      TSVIOReenable(state->r_vio);
    } else {
      TSVConnAbort(state->vconn, TS_VC_CLOSE_ABORT);
      fetch_finish(state);
      free_state_info(state);
      TSContDestroy(contp);
    }
    break;

  case TS_EVENT_VCONN_READ_COMPLETE:
  case TS_EVENT_VCONN_EOS:
  case TS_EVENT_VCONN_INACTIVITY_TIMEOUT:
  case TS_EVENT_ERROR:
    // Don't free the reference to the state object
    // The txnp object may already be freed at this point
    if (event == TS_EVENT_VCONN_INACTIVITY_TIMEOUT) {
      SRDBG(TAG, "[%s] {%u} Inactivity Timeout", __FUNCTION__, state->req_info->key_hash);
      TSVConnAbort(state->vconn, TS_VC_CLOSE_ABORT);
    } else {
      if (event == TS_EVENT_VCONN_READ_COMPLETE) {
        SRDBG(TAG, "[%s] {%u} Vconn Read Complete", __FUNCTION__, state->req_info->key_hash);
      } else if (event == TS_EVENT_VCONN_EOS) {
        SRDBG(TAG, "[%s] {%u} Vconn Eos", __FUNCTION__, state->req_info->key_hash);
      } else if (event == TS_EVENT_ERROR) {
        SRDBG(TAG, "[%s] {%u} Error Event", __FUNCTION__, state->req_info->key_hash);
      }
      TSVConnClose(state->vconn);
    }

    // I dont think we need this here but it should not hurt
    fetch_read_the_data(state);
    // we are done
    fetch_finish(state);
    // free state
    free_state_info(state);
    TSContDestroy(contp);
    break;

  default:
    SRDBG(TAG_BAD, "[%s] {%u} Unknown event %d.", __FUNCTION__, state->req_info->key_hash, event);
    break;
  }

  return 0;
}

/*-----------------------------------------------------------------------------------------------*/
static int
fetch_resource(TSCont contp, TSEvent, void *)
{
  StateInfo *state;
  TSCont     consume_contp;
  state = static_cast<StateInfo *>(TSContDataGet(contp));

  SRDBG(TAG, "[%s] {%u} Start swr=%d sie=%d ", __FUNCTION__, state->req_info->key_hash, state->swr_active, state->sie_active);
  consume_contp = TSContCreate(fetch_consume, TSMutexCreate());
  TSContDataSet(consume_contp, state);

  // create the response info swr may use this
  state->resp_info = create_response_info();
  // force a connection close header here seems to be needed
  fix_connection_close(state);
  // create some buffers
  state->req_io_buf         = TSIOBufferCreate();
  state->req_io_buf_reader  = TSIOBufferReaderAlloc(state->req_io_buf);
  state->resp_io_buf        = TSIOBufferCreate();
  state->resp_io_buf_reader = TSIOBufferReaderAlloc(state->resp_io_buf);
  // add in my trailing parameter -- stripped off post cache lookup
  add_trailing_parameter(state->req_info->http_hdr_buf, state->req_info->http_hdr_loc);
  // copy all the headers into a buffer
  TSHttpHdrPrint(state->req_info->http_hdr_buf, state->req_info->http_hdr_loc, state->req_io_buf);

  // setup place to store body data
  if (state->sie_body) {
    state->cur_save_body = state->sie_body;
  } else {
    state->cur_save_body = async_check_active(state->req_info->key_hash, state->plugin_config);
  }

  // connect , setup read , write
  assert(state->req_info->client_addr != nullptr);
  state->vconn = TSHttpConnect(state->req_info->client_addr);
  state->r_vio = TSVConnRead(state->vconn, consume_contp, state->resp_io_buf, fetch_read_limit(state->plugin_config));
  state->w_vio =
    TSVConnWrite(state->vconn, consume_contp, state->req_io_buf_reader, TSIOBufferReaderAvail(state->req_io_buf_reader));

  TSContDestroy(contp);

  return 0;
}

/*-----------------------------------------------------------------------------------------------*/
static void
fetch_start(StateInfo *state, TSCont contp)
{
  TSCont fetch_contp = nullptr;
  SRDBG(TAG, "[%s] {%u} Start swr=%d sie=%d ", __FUNCTION__, state->req_info->key_hash, state->swr_active, state->sie_active);

  ConfigInfo *plugin_config = static_cast<ConfigInfo *>(TSContDataGet(contp));

  if (state->swr_active) {
    bool isNew = async_check_and_add_active(state->req_info->key_hash, state->plugin_config);
    // If already doing async lookup lets just close shop and go home
    if (!isNew && !plugin_config->force_parallel_async) {
      SRDBG(TAG, "[%s] {%u} async in progress skip", __FUNCTION__, state->req_info->key_hash);
      TSStatIntIncrement(state->plugin_config->rfc_stat_swr_hit_skip, 1);
      // free state
      TSUserArgSet(state->txnp, state->plugin_config->txn_slot, nullptr);
      free_state_info(state);
    } else {
      // get the pristine url for the server intercept
      get_pristine_url(state);
      fetch_contp = TSContCreate(fetch_resource, TSMutexCreate());
      TSContDataSet(fetch_contp, state);
      TSContScheduleOnPool(fetch_contp, 0, TS_THREAD_POOL_NET);
    }
  } else // state->sie_active
  {
    state->sie_body = new BodyData();
    fetch_contp     = TSContCreate(fetch_resource, TSMutexCreate());
    TSContDataSet(fetch_contp, state);
    TSContScheduleOnPool(fetch_contp, 0, TS_THREAD_POOL_NET);
  }
}

/*-----------------------------------------------------------------------------------------------*/
static int
transaction_handler(TSCont contp, TSEvent event, void *edata)
{
  TSHttpStatus http_status = TS_HTTP_STATUS_NONE;
  int          status      = 0;
  StateInfo   *state       = nullptr;
  TSMBuffer    buf;
  TSMLoc       loc;

  TSHttpTxn const txnp          = static_cast<TSHttpTxn>(edata);
  ConfigInfo     *plugin_config = static_cast<ConfigInfo *>(TSContDataGet(contp));
  switch (event) {
  case TS_EVENT_HTTP_READ_REQUEST_HDR:
    SRDBG(TAG, "[%s] TS_EVENT_HTTP_READ_REQUEST_HDR", __FUNCTION__);
    assert(false);
    break;

  case TS_EVENT_HTTP_CACHE_LOOKUP_COMPLETE:
    state = static_cast<StateInfo *>(TSUserArgGet(txnp, plugin_config->txn_slot));

    // If the state has already gone, just move on
    if (!state) {
      TSHttpTxnReenable(txnp, TS_EVENT_HTTP_CONTINUE);
      break;
    }

    // get the cache status default to miss
    if (TSHttpTxnCacheLookupStatusGet(txnp, &status) != TS_SUCCESS) {
      status = TS_CACHE_LOOKUP_MISS;
      SRDBG(TAG_BAD, "[%s] TSHttpTxnCacheLookupStatusGet failed", __FUNCTION__);
    }

    if (TSHttpTxnIsInternal(txnp)) {
      bool cache_fresh = (status == TS_CACHE_LOOKUP_HIT_FRESH);
      SRDBG(TAG, "[%s] {%u} CacheLookupComplete Internal fresh=%d", __FUNCTION__, state->req_info->key_hash, cache_fresh);

      // We dont want our internal requests to ever hit cache
      if (cache_fresh && state->intercept_request) {
        SRDBG(TAG, "[%s] {%u} Set Cache to miss", __FUNCTION__, state->req_info->key_hash);
        if (TSHttpTxnCacheLookupStatusSet(txnp, TS_CACHE_LOOKUP_MISS) != TS_SUCCESS) {
          SRDBG(TAG_BAD, "[%s] {%u} TSHttpTxnCacheLookupStatusSet failed", __FUNCTION__, state->req_info->key_hash);
        }
      } else if (cache_fresh) // I dont think this can happen
      {
        SRDBG(TAG_BAD, "[%s] {%u} cache fresh not in stripped or intercept", __FUNCTION__, state->req_info->key_hash);
      }

      TSUserArgSet(state->txnp, state->plugin_config->txn_slot, nullptr);
      free_state_info(state);
      TSHttpTxnHookAdd(txnp, TS_HTTP_SEND_REQUEST_HDR_HOOK, contp);
      TSHttpTxnReenable(txnp, TS_EVENT_HTTP_CONTINUE);
    } else {
      if (status == TS_CACHE_LOOKUP_HIT_STALE) {
        // Get headers setup chi -- free chi when done
        CachedHeaderInfo *chi = get_cached_header_info(state);
        state->swr_active =
          ((((state->txn_start - chi->date) + 1) < (chi->max_age + chi->stale_while_revalidate)) && chi->stale_while_revalidate);
        state->sie_active = ((((state->txn_start - chi->date) + 1) < (chi->max_age + chi->stale_if_error)) && chi->stale_if_error);
        state->over_max_memory = (aync_memory_total_get(plugin_config) >= plugin_config->max_body_data_memory_usage);

        SRDBG(TAG, "[%s] {%u} CacheLookup Stale swr=%d sie=%d over=%d", __FUNCTION__, state->req_info->key_hash, state->swr_active,
              state->sie_active, state->over_max_memory);
        // see if we are using too much memory and if so do not swr/sie
        if (state->over_max_memory) {
          SRDBG(TAG, "[%s] {%u} Over memory usage %" PRId64, __FUNCTION__, state->req_info->key_hash,
                aync_memory_total_get(plugin_config));
          TSStatIntIncrement(state->plugin_config->rfc_stat_memory_over, 1);
        }

        if (state->swr_active) {
          SRDBG(TAG, "[%s] {%u} swr return stale - async refresh", __FUNCTION__, state->req_info->key_hash);
          TSStatIntIncrement(plugin_config->rfc_stat_swr_hit, 1);
          if (plugin_config->log_info.object && (plugin_config->log_info.all || plugin_config->log_info.stale_while_revalidate)) {
            TSTextLogObjectWrite(plugin_config->log_info.object, "stale-while-revalidate: %ld - %ld < %ld + %ld [%s]",
                                 state->txn_start, chi->date, chi->max_age, chi->stale_while_revalidate,
                                 state->req_info->effective_url);
          }
          // send the data to the client
          send_stale_response(state);
          // do async if we are not over max
          if (!state->over_max_memory) {
            fetch_start(state, contp);
          } else {
            // since no fetch clean up state
            TSUserArgSet(state->txnp, state->plugin_config->txn_slot, nullptr);
            free_state_info(state);
          }
          // reenable here
          TSHttpTxnReenable(txnp, TS_EVENT_HTTP_CONTINUE);
        } else if (state->sie_active) {
          SRDBG(TAG, "[%s] {%u} sie wait response - return stale if 50x", __FUNCTION__, state->req_info->key_hash);
          TSStatIntIncrement(plugin_config->rfc_stat_sie_hit, 1);
          // lookup sync
          if (!state->over_max_memory) {
            fetch_start(state, contp);
          } else // over max just send stale data reenable
          {
            send_stale_response(state);
            // since no fetch clean up state and reenable
            TSUserArgSet(state->txnp, state->plugin_config->txn_slot, nullptr);
            free_state_info(state);
            TSHttpTxnReenable(txnp, TS_EVENT_HTTP_CONTINUE);
          }
          // dont reenable here we are doing a sync call
        } else {
          // free state - reenable - had check
          TSUserArgSet(state->txnp, state->plugin_config->txn_slot, nullptr);
          free_state_info(state);
          TSHttpTxnReenable(txnp, TS_EVENT_HTTP_CONTINUE);
        }
        TSfree(chi);
      } else if (status != TS_CACHE_LOOKUP_HIT_FRESH) {
        SRDBG(TAG, "[%s] {%u} CacheLookup Miss/Skipped", __FUNCTION__, state->req_info->key_hash);

        // this is just for stats
        if (async_check_active(state->req_info->key_hash, plugin_config) != nullptr) {
          SRDBG(TAG, "[%s] {%u} not_stale aync in progress", __FUNCTION__, state->req_info->key_hash);
          TSStatIntIncrement(plugin_config->rfc_stat_swr_miss_locked, 1);
        }

        // strip the async if we missed the internal fake cache lookup -- ats just misses ?
        if (plugin_config->intercept_reroute) {
          TSMBuffer buf;
          TSMLoc    hdr_loc;
          if (TSHttpTxnClientReqGet(txnp, &buf, &hdr_loc) != TS_SUCCESS) {
            SRDBG(TAG_BAD, "[%s] {%u} TSHttpTxnClientReqGet failed", __FUNCTION__, state->req_info->key_hash);
          } else {
            if (strip_trailing_parameter(buf, hdr_loc)) {
              SRDBG(TAG_BAD, "[%s] {%u} missed fake internal cache lookup", __FUNCTION__, state->req_info->key_hash);
            }
            TSHandleMLocRelease(buf, TS_NULL_MLOC, hdr_loc);
          }
        }

        // free state - reenable - had check
        TSUserArgSet(state->txnp, state->plugin_config->txn_slot, nullptr);
        free_state_info(state);
        TSHttpTxnReenable(txnp, TS_EVENT_HTTP_CONTINUE);
      } else // TS_CACHE_LOOKUP_HIT_FRESH
      {
        SRDBG(TAG, "[%s] {%u} CacheLookup Fresh", __FUNCTION__, state->req_info->key_hash);

        // free state - reenable - had check
        TSUserArgSet(state->txnp, state->plugin_config->txn_slot, nullptr);
        free_state_info(state);
        TSHttpTxnReenable(txnp, TS_EVENT_HTTP_CONTINUE);
      }
    }
    break;

  case TS_EVENT_HTTP_SEND_REQUEST_HDR: {
    SRDBG(TAG, "[%s]: strip_trailing_parameter", __FUNCTION__);
    if (TSHttpTxnServerReqGet(txnp, &buf, &loc) != TS_SUCCESS) {
      SRDBG(TAG_BAD, "[%s] TSHttpTxnServerReqGet failed", __FUNCTION__);
    } else {
      strip_trailing_parameter(buf, loc);
      TSHandleMLocRelease(buf, TS_NULL_MLOC, loc);
    }

    // reenable
    TSHttpTxnReenable(txnp, TS_EVENT_HTTP_CONTINUE);
  }

  break;

  case TS_EVENT_HTTP_READ_RESPONSE_HDR:
    // this should be internal request dont cache if valid sie error code -- no state variable
    if (TSHttpTxnServerRespGet(txnp, &buf, &loc) != TS_SUCCESS) {
      SRDBG(TAG_BAD, "[%s] TSHttpTxnServerRespGet failed", __FUNCTION__);
    } else {
      http_status = TSHttpHdrStatusGet(buf, loc);
      if (valid_sie_status(http_status)) {
        TSHttpTxnServerRespNoStoreSet(txnp, 1);
        SRDBG(TAG, "[%s] Set non-cachable %d", __FUNCTION__, http_status);
      }
      TSHandleMLocRelease(buf, TS_NULL_MLOC, loc);
    }
    TSHttpTxnReenable(txnp, TS_EVENT_HTTP_CONTINUE);
    break;

  case TS_EVENT_HTTP_SEND_RESPONSE_HDR:
    // add in the stale warning header -- no state variable
    SRDBG(TAG, "[%s] set warning header", __FUNCTION__);
    if (TSHttpTxnClientRespGet(txnp, &buf, &loc) != TS_SUCCESS) {
      SRDBG(TAG_BAD, "[%s] TSHttpTxnClientRespGet failed", __FUNCTION__);
      TSError("stale_response [%s] error inserting header %s", __FUNCTION__, TS_MIME_FIELD_WARNING);
    } else {
      if (!add_header(buf, loc, TS_MIME_FIELD_WARNING, HTTP_VALUE_STALE_WARNING)) {
        TSError("stale_response [%s] error inserting header %s", __FUNCTION__, TS_MIME_FIELD_WARNING);
      }
      TSHandleMLocRelease(buf, TS_NULL_MLOC, loc);
    }
    TSHttpTxnReenable(txnp, TS_EVENT_HTTP_CONTINUE);
    break;

  default:
    TSHttpTxnReenable(txnp, TS_EVENT_HTTP_CONTINUE);
    break;
  }

  return 0;
}

ConfigInfo *
parse_args(int argc, char const *argv[])
{
  ConfigInfo *plugin_config = new ConfigInfo();
  int         c;
  optind                                = 1;
  static const struct option longopts[] = {
    {"log-all",                        no_argument,       nullptr, 'a'},
    {"log-stale-while-revalidate",     no_argument,       nullptr, 'b'},
    {"log-stale-if-error",             no_argument,       nullptr, 'c'},
    {"log-filename",                   required_argument, nullptr, 'd'},

    {"force-stale-if-error",           required_argument, nullptr, 'e'},
    {"force-stale-while-revalidate",   required_argument, nullptr, 'f'},
    {"stale-if-error-default",         required_argument, nullptr, 'g'},
    {"stale-while-revalidate-default", required_argument, nullptr, 'h'},

    {"intercept-reroute",              no_argument,       nullptr, 'i'},
    {"max-memory-usage",               required_argument, nullptr, 'j'},
    {"force-parallel-async",           no_argument,       nullptr, 'k'},

    //  released a version that used "_" by mistake
    {"force_stale_if_error",           required_argument, nullptr, 'E'},
    {"force_stale_while_revalidate",   required_argument, nullptr, 'F'},
    {"stale_if_error_default",         required_argument, nullptr, 'G'},
    {"stale_while_revalidate_default", required_argument, nullptr, 'H'},

    {nullptr,                          0,                 nullptr, 0  }
  };

  // With no arguments, use the defaults. A remap.yaml rule does not put a
  // null pointer after the last argument, so do not read argv[1].
  if (argc <= 1) {
    return plugin_config;
  }

  SRDBG(TAG, "[%s] [%s]", __FUNCTION__, argv[1]);
  while ((c = getopt_long(argc, const_cast<char *const *>(argv), "akref:EFGH:", longopts, nullptr)) != -1) {
    switch (c) {
    case 'a':
      plugin_config->log_info.all = true;
      break;
    case 'b':
      plugin_config->log_info.stale_while_revalidate = true;
      break;
    case 'c':
      plugin_config->log_info.stale_if_error = true;
      break;
    case 'd':
      // Assigning replaces any name from an earlier occurrence of this option.
      plugin_config->log_info.filename_override = optarg;
      break;

    case 'e':
    case 'E':
      plugin_config->stale_if_error_override = atoi(optarg);
      break;
    case 'f':
    case 'F':
      plugin_config->stale_while_revalidate_override = atoi(optarg);
      break;
    case 'g':
    case 'G':
      plugin_config->stale_if_error_default = atoi(optarg);
      break;
    case 'h':
    case 'H':
      plugin_config->stale_while_revalidate_default = atoi(optarg);
      break;

    case 'i':
      plugin_config->intercept_reroute = true;
      break;

    case 'j':
      plugin_config->max_body_data_memory_usage = atoi(optarg);
      break;

    case 'k':
      plugin_config->force_parallel_async = true;
      break;

    default:
      break;
    }
  }

  if (plugin_config->log_info.all || plugin_config->log_info.stale_while_revalidate || plugin_config->log_info.stale_if_error) {
    char const *const log_filename =
      plugin_config->log_info.filename_override.empty() ? PLUGIN_TAG : plugin_config->log_info.filename_override.c_str();
    SRDBG(TAG, "[%s] Logging to %s", __FUNCTION__, log_filename);
    if (TSTextLogObjectCreate(log_filename, TS_LOG_MODE_ADD_TIMESTAMP, &(plugin_config->log_info.object)) != TS_SUCCESS) {
      SRDBG(TAG_BAD, "[%s] TSTextLogObjectCreate failed for %s", __FUNCTION__, log_filename);
      TSError("stale_response [%s] failed to create log object %s", __FUNCTION__, log_filename);
    }
  }

  SRDBG(TAG, "[%s] global stale if error override = %" PRIdMAX, __FUNCTION__,
        static_cast<intmax_t>(plugin_config->stale_if_error_override));
  SRDBG(TAG, "[%s] global stale while revalidate override = %" PRIdMAX, __FUNCTION__,
        static_cast<intmax_t>(plugin_config->stale_while_revalidate_override));
  SRDBG(TAG, "[%s] global stale if error default = %" PRIdMAX, __FUNCTION__,
        static_cast<intmax_t>(plugin_config->stale_if_error_default));
  SRDBG(TAG, "[%s] global stale while revalidate default = %" PRIdMAX, __FUNCTION__,
        static_cast<intmax_t>(plugin_config->stale_while_revalidate_default));
  SRDBG(TAG, "[%s] global intercept reroute = %d", __FUNCTION__, (int)plugin_config->intercept_reroute);
  SRDBG(TAG, "[%s] global force parallel async = %d", __FUNCTION__, (int)plugin_config->force_parallel_async);
  SRDBG(TAG, "[%s] global max memory usage = %" PRId64, __FUNCTION__, plugin_config->max_body_data_memory_usage);

  return plugin_config;
}

static void
read_request_header_handler(TSHttpTxn const txnp, ConfigInfo *plugin_config)
{
  TSCont transaction_contp = TSContCreate(transaction_handler, nullptr);
  TSContDataSet(transaction_contp, plugin_config);
  // todo: move state create to not always happen -- issue: effective url string seems to change in dif states
  StateInfo *state = create_state_info(txnp, transaction_contp);
  if (state == nullptr) {
    SRDBG(TAG_BAD, "[%s] create_state_info failed, skipping this transaction", __FUNCTION__);
    TSContDestroy(transaction_contp);
    return;
  }
  TSUserArgSet(txnp, plugin_config->txn_slot, state);

  if (TSHttpTxnIsInternal(txnp)) {
    // This is insufficient if there are other plugins using TSHttpConnect
    SRDBG(TAG, "[%s] {%u} ReadRequestHdr Internal", __FUNCTION__, state->req_info->key_hash);
    BodyData *pBody = intercept_check_request(state);
    if (pBody) {
      SRDBG(TAG, "[%s] {%u} ReadRequestHdr Intercept", __FUNCTION__, state->req_info->key_hash);
      // key hash will have whats in header here
      serverInterceptSetup(txnp, pBody, plugin_config);
      state->intercept_request = true;
    } else {
      // not sure this is needed since we wont serve intercept in this case
      SRDBG(TAG, "[%s] {%u} ReadRequestHdr add response hook", __FUNCTION__, state->req_info->key_hash);
      // dont cache if valid sie status code to myself
      TSHttpTxnHookAdd(txnp, TS_HTTP_READ_RESPONSE_HDR_HOOK, transaction_contp);
    }
  } else {
    // should we use the data we just cached -- this doesnt seem to help
    if (plugin_config->intercept_reroute) {
      // see if we are in the middle of intercepting
      if (async_intercept_active(state->req_info->key_hash, plugin_config)) {
        // add the async to the end so we use the fake cached response
        TSMBuffer buf;
        TSMLoc    hdr_loc;
        if (TSHttpTxnClientReqGet(txnp, &buf, &hdr_loc) != TS_SUCCESS) {
          SRDBG(TAG_BAD, "[%s] {%u} TSHttpTxnClientReqGet failed", __FUNCTION__, state->req_info->key_hash);
        } else {
          add_trailing_parameter(buf, hdr_loc);
          TSHandleMLocRelease(buf, TS_NULL_MLOC, hdr_loc);
          SRDBG(TAG, "[%s] {%u} add async parm to get fake cached item", __FUNCTION__, state->req_info->key_hash);
        }
      }
    }
  }

  // always cache lookup
  TSHttpTxnHookAdd(txnp, TS_HTTP_CACHE_LOOKUP_COMPLETE_HOOK, transaction_contp);
}

/*-----------------------------------------------------------------------------------------------*/
static int
global_request_header_hook(TSCont contp, TSEvent /* event ATS_UNUSED */, void *edata)
{
  ConfigInfo     *plugin_config = static_cast<ConfigInfo *>(TSContDataGet(contp));
  TSHttpTxn const txnp          = static_cast<TSHttpTxn>(edata);
  read_request_header_handler(txnp, plugin_config);
  TSHttpTxnReenable(txnp, TS_EVENT_HTTP_CONTINUE);
  return TS_SUCCESS;
}

static void
create_plugin_stats(ConfigInfo *plugin_config)
{
  plugin_config->rfc_stat_swr_hit =
    TSStatCreate("stale_response.swr.hit", TS_RECORDDATATYPE_INT, TS_STAT_NON_PERSISTENT, TS_STAT_SYNC_SUM);
  plugin_config->rfc_stat_swr_hit_skip =
    TSStatCreate("stale_response.swr.hit.skip", TS_RECORDDATATYPE_INT, TS_STAT_NON_PERSISTENT, TS_STAT_SYNC_SUM);
  plugin_config->rfc_stat_swr_miss_locked =
    TSStatCreate("stale_response.swr.miss.locked", TS_RECORDDATATYPE_INT, TS_STAT_NON_PERSISTENT, TS_STAT_SYNC_SUM);
  plugin_config->rfc_stat_sie_hit =
    TSStatCreate("stale_response.sie.hit", TS_RECORDDATATYPE_INT, TS_STAT_NON_PERSISTENT, TS_STAT_SYNC_SUM);
  plugin_config->rfc_stat_memory_over =
    TSStatCreate("stale_response.memory.over", TS_RECORDDATATYPE_INT, TS_STAT_NON_PERSISTENT, TS_STAT_SYNC_SUM);
}

/*-----------------------------------------------------------------------------------------------*/
void
TSPluginInit(int argc, const char *argv[])
{
  TSPluginRegistrationInfo info;
  info.plugin_name   = const_cast<char *>(PLUGIN_TAG);
  info.vendor_name   = const_cast<char *>(VENDOR_NAME);
  info.support_email = const_cast<char *>(SUPPORT_EMAIL);

  if (TS_SUCCESS != TSPluginRegister(&info)) {
    TSError("Plugin registration failed.");
    return;
  }
  SRDBG(TAG, "Plugin registration succeeded.");

  TSMgmtString value = nullptr;
  // a failed get leaves value as nullptr, which the check below already treats as misconfigured
  static_cast<void>(TSMgmtStringGet("proxy.config.http.server_session_sharing.pool", &value));
  if (nullptr == value || 0 != strcasecmp(value, "global")) {
    TSError("[stale-response] Server session pool must be set to 'global'");
    assert(false);
  }
  TSfree(value);

  // create the default ConfigInfo
  ConfigInfo *plugin_config = parse_args(argc, argv);

  // proxy.config.http.insert_age_in_response
  if (TS_SUCCESS != TSUserArgIndexReserve(TS_USER_ARGS_TXN, PLUGIN_TAG, "reserve state info slot", &(plugin_config->txn_slot))) {
    TSError("stale_response [%s] failed to user argument data. Plugin registration failed.", PLUGIN_TAG);
    delete plugin_config;
    return;
  }
  TSCont main_contp = TSContCreate(global_request_header_hook, nullptr);
  TSContDataSet(main_contp, plugin_config);
  TSHttpHookAdd(TS_HTTP_READ_REQUEST_HDR_HOOK, main_contp);

  create_plugin_stats(plugin_config);

  SRDBG(TAG, "[%s] Plugin Init Complete", __FUNCTION__);
}

/*-----------------------------------------------------------------------------------------------*/
// Remap support.

/**
 * Remap initialization.
 */
TSReturnCode
TSRemapInit(TSRemapInterface *api_info, char *errbuf, int errbuf_size)
{
  CHECK_REMAP_API_COMPATIBILITY(api_info, errbuf, errbuf_size);
  SRDBG(TAG, "[%s] Plugin Remap Init Complete", __FUNCTION__);

  return TS_SUCCESS;
}

TSReturnCode
TSRemapNewInstance(int argc, char *argv[], void **ih, char * /*errbuf */, int /* errbuf_size */)
{
  // second arg poses as the program name
  --argc;
  ++argv;
  ConfigInfo *const plugin_config = parse_args(argc, const_cast<char const **>(argv));
  *ih                             = static_cast<void *>(plugin_config);
  if (TS_SUCCESS != TSUserArgIndexReserve(TS_USER_ARGS_TXN, PLUGIN_TAG, "reserve state info slot", &(plugin_config->txn_slot))) {
    TSError("stale_response [%s] failed to user argument data. Plugin registration failed.", PLUGIN_TAG);
    return TS_ERROR;
  }
  create_plugin_stats(plugin_config);
  SRDBG(TAG, "[%s] Plugin Remap New Instance Complete", __FUNCTION__);
  return TS_SUCCESS;
}

void
TSRemapDeleteInstance(void *ih)
{
  ConfigInfo *const plugin_config = static_cast<ConfigInfo *>(ih);
  delete plugin_config;
  SRDBG(TAG, "[%s] Plugin Remap Delete Instance Complete", __FUNCTION__);
}

/**
 * Remap entry point.
 */
TSRemapStatus
TSRemapDoRemap(void *ih, TSHttpTxn txnp, TSRemapRequestInfo * /* rri */)
{
  ConfigInfo *plugin_config = static_cast<ConfigInfo *>(ih);
  read_request_header_handler(txnp, plugin_config);
  return TSREMAP_NO_REMAP;
}
/*-----------------------------------------------------------------------------------------------*/
