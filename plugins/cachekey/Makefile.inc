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

pkglib_LTLIBRARIES += cachekey/cachekey.la
cachekey_cachekey_la_SOURCES = \
  cachekey/cachekey.cc \
  cachekey/common.cc \
  cachekey/configs.cc \
  cachekey/pattern.cc \
  cachekey/plugin.cc

check_PROGRAMS += cachekey/pattern_test

cachekey_pattern_test_CPPFLAGS = $(AM_CPPFLAGS) -I$(srcdir)/cachekey -I$(abs_top_srcdir)/tests/include -DCACHEKEY_UNIT_TEST
cachekey_pattern_test_SOURCES = \
  cachekey/unit_tests/pattern_test.cc \
  cachekey/pattern.cc \
  cachekey/common.cc

cachekey_pattern_test_LDADD = @LIBPCRE@

check_PROGRAMS += cachekey/canonical_url_test

cachekey_canonical_url_test_CPPFLAGS = $(AM_CPPFLAGS) -I$(srcdir)/cachekey -I$(abs_top_srcdir)/tests/include -DCACHEKEY_UNIT_TEST
cachekey_canonical_url_test_SOURCES = \
  cachekey/unit_tests/canonical_url_test.cc \
  cachekey/common.cc
