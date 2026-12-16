/**
   @par License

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

#include "mgmt/rpc/jsonrpc/JsonRPC.h"

// Admin API Implementation headers.
#include "mgmt/rpc/handlers/cache/Cache.h"
#include "mgmt/rpc/handlers/config/Configuration.h"
#include "mgmt/rpc/handlers/hostdb/HostDB.h"
#include "mgmt/rpc/handlers/records/Records.h"
#include "mgmt/rpc/handlers/storage/Storage.h"
#include "mgmt/rpc/handlers/server/Server.h"
#include "mgmt/rpc/handlers/plugins/Plugins.h"

#include "RpcAdminPubHandlers.h"
namespace rpc::admin
{
void
register_admin_jsonrpc_handlers()
{
  // Cache
  using namespace rpc::handlers::cache;
  rpc::add_method_handler("admin_cache_clear", &clear_cache, &core_ats_rpc_service_provider_handle, {{rpc::RESTRICTED_API}});

  // Config
  using namespace rpc::handlers::config;
  rpc::add_method_handler("admin_config_set_records", &set_config_records, &core_ats_rpc_service_provider_handle,
                          {{rpc::RESTRICTED_API}});
  // Unified reload handler - supports both file-based and rpc-supplied modes.
  rpc::add_method_handler("admin_config_reload", &reload_config, &core_ats_rpc_service_provider_handle, {{rpc::RESTRICTED_API}});
  rpc::add_method_handler("get_reload_config_status", &get_reload_config_status, &core_ats_rpc_service_provider_handle,
                          {{rpc::RESTRICTED_API}});

  // HostDB
  using namespace rpc::handlers::hostdb;
  rpc::add_method_handler("get_hostdb_status", &get_hostdb_status, &core_ats_rpc_service_provider_handle, {{rpc::RESTRICTED_API}});
  rpc::add_method_handler("admin_hostdb_clear", &clear_hostdb, &core_ats_rpc_service_provider_handle, {{rpc::RESTRICTED_API}});

  // Records
  using namespace rpc::handlers::records;
  // Registered with a budget: one element can match the whole record store, so the response size is driven by the request.
  rpc::add_method_handler_with_budget("admin_lookup_records", &lookup_records, &core_ats_rpc_service_provider_handle,
                                      {{rpc::NON_RESTRICTED_API}});

  // plugin
  using namespace rpc::handlers::plugins;
  rpc::add_method_handler("admin_plugin_send_basic_msg", &plugin_send_basic_msg, &core_ats_rpc_service_provider_handle,
                          {{rpc::RESTRICTED_API}});
  rpc::add_method_handler("admin_plugin_get_list", &get_plugin_list, &core_ats_rpc_service_provider_handle,
                          {{rpc::NON_RESTRICTED_API}});

  // server
  using namespace rpc::handlers::server;
  rpc::add_method_handler("admin_server_start_drain", &server_start_drain, &core_ats_rpc_service_provider_handle,
                          {{rpc::RESTRICTED_API}});
  rpc::add_method_handler("admin_server_stop_drain", &server_stop_drain, &core_ats_rpc_service_provider_handle,
                          {{rpc::RESTRICTED_API}});
  rpc::add_method_handler("get_server_status", &get_server_status, &core_ats_rpc_service_provider_handle,
                          {{rpc::NON_RESTRICTED_API}});
  rpc::add_method_handler("get_connection_tracker_info", &get_connection_tracker_info, &core_ats_rpc_service_provider_handle,
                          {{rpc::NON_RESTRICTED_API}});
  // storage
  using namespace rpc::handlers::storage;
  rpc::add_method_handler("admin_storage_set_device_offline", &set_storage_offline, &core_ats_rpc_service_provider_handle,
                          {{rpc::RESTRICTED_API}});
  rpc::add_method_handler("admin_storage_get_device_status", &get_storage_status, &core_ats_rpc_service_provider_handle,
                          {{rpc::NON_RESTRICTED_API}});
}
} // namespace rpc::admin
