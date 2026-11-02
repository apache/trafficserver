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

pkglib_LTLIBRARIES += experimental/mp4/mp4.la

experimental_mp4_mp4_la_SOURCES = \
  experimental/mp4/mp4.cc \
  experimental/mp4/mp4_common.h \
  experimental/mp4/mp4_meta.cc \
  experimental/mp4/mp4_meta.h \
  experimental/mp4/mp4_query.cc \
  experimental/mp4/mp4_query.h

check_PROGRAMS += experimental/mp4/test_mp4_query

experimental_mp4_test_mp4_query_CPPFLAGS = $(AM_CPPFLAGS) -I$(abs_top_srcdir)/tests/include

experimental_mp4_test_mp4_query_SOURCES = \
  experimental/mp4/unit_tests/test_mp4_query.cc \
  experimental/mp4/mp4_query.cc \
  experimental/mp4/mp4_query.h
