#######################
#
#  Licensed to the Apache Software Foundation (ASF) under one or more contributor license
#  agreements.  See the NOTICE file distributed with this work for additional information regarding
#  copyright ownership.  The ASF licenses this file to you under the Apache License, Version 2.0
#  (the "License"); you may not use this file except in compliance with the License.  You may obtain
#  a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
#  Unless required by applicable law or agreed to in writing, software distributed under the License
#  is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
#  or implied. See the License for the specific language governing permissions and limitations under
#  the License.
#
#######################

add_urtest_plugin(client_packet_mark client_packet_mark.cc packet_mark_common.cc)
add_urtest_plugin(conf_remap_stripped conf_remap_stripped.cc)
add_urtest_plugin(continuations_verify continuations_verify.cc)
add_urtest_plugin(cont_schedule cont_schedule.cc)
add_urtest_plugin(custom204plugin custom204plugin.cc)
add_urtest_plugin(delay_txn_start delay_txn_start.cc)
add_urtest_plugin(emergency_shutdown emergency_shutdown.cc)
add_urtest_plugin(fatal_plugin_init fatal_plugin_init.cc)
add_urtest_plugin(fatal_shutdown fatal_shutdown.cc)
add_urtest_plugin(hook_add_plugin hook_add_plugin.cc)
add_urtest_plugin(hold_txn_mutex hold_txn_mutex.cc)
add_urtest_plugin(http_alt_info_quality http_alt_info_quality.cc)
add_urtest_plugin(http_alt_info_readonly http_alt_info_readonly.cc)
add_urtest_plugin(log_string_field log_string_field.cc)
add_urtest_plugin(missing_mangled_definition missing_mangled_definition_c.c missing_mangled_definition_cpp.cc)
add_urtest_plugin(missing_ts_plugin_init missing_ts_plugin_init.cc)
add_urtest_plugin(net_accept_stop net_accept_stop.cc)
add_urtest_plugin(net_poll_event net_poll_event.cc)
add_urtest_plugin(port_descriptor port_descriptor.cc)
add_urtest_plugin(server_packet_mark server_packet_mark.cc packet_mark_common.cc)
add_urtest_plugin(ssl_client_verify_test ssl_client_verify_test.cc)
add_urtest_plugin(ssl_hook_test ssl_hook_test.cc)
add_urtest_plugin(ssl_peer_cert_release ssl_peer_cert_release.cc)
add_urtest_plugin(ssl_secret_load_test ssl_secret_load_test.cc)
add_urtest_plugin(ssl_verify_test ssl_verify_test.cc)
add_urtest_plugin(ssntxnorder_verify ssntxnorder_verify.cc)
add_urtest_plugin(test_cppapi test_cppapi.cc)
target_link_libraries(test_cppapi PRIVATE ts::tscppapi)
add_urtest_plugin(test_metrics test_metrics.cc)
add_urtest_plugin(tls_hook_reject tls_hook_reject.cc)
add_urtest_plugin(test_hooks test_hooks.cc)
add_urtest_plugin(test_log_interface test_log_interface.cc)
add_urtest_plugin(user_args user_args.cc)
add_urtest_plugin(watchdog_stall watchdog_stall.cc)
add_urtest_plugin(hook_tunnel_plugin hook_tunnel_plugin.cc)
add_urtest_plugin(tunnel_transform tunnel_transform.cc)
add_urtest_plugin(http2_close_connection http2_close_connection.cc)
add_urtest_plugin(redirect_rearm redirect_rearm.cc)

target_link_libraries(continuations_verify PRIVATE OpenSSL::SSL)
target_link_libraries(ssl_client_verify_test PRIVATE OpenSSL::SSL)
target_link_libraries(ssl_hook_test PRIVATE OpenSSL::SSL)
target_link_libraries(ssl_peer_cert_release PRIVATE OpenSSL::SSL)
target_link_libraries(ssl_secret_load_test PRIVATE OpenSSL::SSL)
target_link_libraries(ssl_verify_test PRIVATE OpenSSL::SSL)
if(TS_USE_TLS_ASYNC)
  add_urtest_plugin(async_handshake async_handshake.cc)
  target_link_libraries(async_handshake PRIVATE OpenSSL::SSL)
endif()
