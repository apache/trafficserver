/** @file

  Optional Landlock filesystem sandbox for traffic_server (Linux).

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

#pragma once

/**
  Restrict the filesystem access of this process with Landlock when
  proxy.config.sandbox.landlock is 1.

  Call it after the switch to proxy.config.admin.user_id and before any
  thread is started, so that every thread inherits the restriction. It
  does nothing when the setting is 0, and it is fatal when the setting is
  1 but the sandbox cannot be applied.

  @a accept_port_descriptor is the port descriptor given on the command
  line, if any; it overrides proxy.config.http.server_ports when the
  sandbox looks for Unix domain listeners.
 */
void sandbox_init(const char *accept_port_descriptor);
