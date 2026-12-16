/** @file

  A plugin that calls TSFatal() from TSPluginInit, after it logs whether the
  file named by its first argument exists.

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

#include <unistd.h>

#include <ts/ts.h>

static char plugin_name[]   = "fatal_plugin_init";
static char vendor_name[]   = "apache";
static char support_email[] = "dev@trafficserver.apache.org";

void
TSPluginInit(int argc, const char *argv[])
{
  TSPluginRegistrationInfo info;

  info.plugin_name   = plugin_name;
  info.vendor_name   = vendor_name;
  info.support_email = support_email;

  if (TSPluginRegister(&info) != TS_SUCCESS) {
    TSEmergency("[%s] plugin registration failed", plugin_name);
  }

  if (argc > 1) {
    TSError("[%s] argument %s %s", plugin_name, argv[1], access(argv[1], F_OK) == 0 ? "exists" : "is missing");
  }
  TSFatal("[%s] stopping in TSPluginInit", plugin_name);
}
