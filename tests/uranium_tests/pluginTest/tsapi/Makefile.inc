#  Licensed to the Apache Software Foundation (ASF) under one
#  or more contributor license agreements.  See the NOTICE file
#  distributed with this work for additional information
#  regarding copyright ownership.  The ASF licenses this file
#  to you under the Apache License, Version 2.0 (the
#  "License"); you may not use this file except in compliance
#  with the License.  You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
#  Unless required by applicable law or agreed to in writing, software
#  distributed under the License is distributed on an "AS IS" BASIS,
#  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#  See the License for the specific language governing permissions and
#  limitations under the License.

noinst_LTLIBRARIES += uranium_tests/pluginTest/tsapi/test_tsapi.la
uranium_tests_pluginTest_tsapi_test_tsapi_la_SOURCES = uranium_tests/pluginTest/tsapi/test_tsapi.cc

noinst_LTLIBRARIES += uranium_tests/pluginTest/tsapi/test_TSHttpTxnOutgoingAddr.la
uranium_tests_pluginTest_tsapi_test_TSHttpTxnOutgoingAddr_la_SOURCES = uranium_tests/pluginTest/tsapi/test_TSHttpTxnOutgoingAddr.cc

noinst_LTLIBRARIES += uranium_tests/pluginTest/tsapi/test_TSHttpSchedule.la
uranium_tests_pluginTest_tsapi_test_TSHttpSchedule_la_SOURCES = uranium_tests/pluginTest/tsapi/test_TSHttpSchedule.cc
