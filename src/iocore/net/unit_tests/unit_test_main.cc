/** @file

  Catch based unit tests for libinknet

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

#include "iocore/eventsystem/EventSystem.h"
#include "../P_SSLConfig.h"
#include "../P_SSLUtils.h"
#include "../SSLStats.h"
#include "iocore/net/Net.h"
#include "iocore/net/NetProcessor.h"
#include "iocore/net/SSLSNIConfig.h"
#include "api/LifecycleAPIHooks.h"
#include "records/RecCore.h"
#include "records/RecordsConfig.h"
#include "tscore/BaseLogFile.h"
#include "tscore/Diags.h"
#include "tscore/Layout.h"
#include "tscore/TSSystemState.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/reporters/catch_reporter_event_listener.hpp>
#include <catch2/reporters/catch_reporter_registrars.hpp>
#include <catch2/interfaces/catch_interfaces_config.hpp>

#include <csignal>

inline static constexpr int test_threads{1};

class EventProcessorListener final : public Catch::EventListenerBase
{
public:
  using EventListenerBase::EventListenerBase;

  void
  testRunStarting(Catch::TestRunInfo const &testRunInfo) override
  {
    Layout::create();
    BaseLogFile *base_log_file = new BaseLogFile("stderr");
    DiagsPtr::set(new Diags(std::string_view{testRunInfo.name.data(), testRunInfo.name.size()}, "" /* tags */, "" /* actions */,
                            base_log_file));

    diags()->activate_taglist("sni", DiagsTagType_Debug);
    diags()->config.enabled(DiagsTagType_Debug, 0); // set 1 if you want to see debug log
    diags()->show_location = SHOW_LOCATION_DEBUG;

    RecProcessInit();
    LibRecordsConfigInit();

    // SSLSecret::loadSecret consults the global lifecycle hooks for the
    // SSL_SECRET hook, so they must be allocated before any secret is loaded.
    init_global_lifecycle_hooks();

    // As in traffic_server, a write to a socket the peer has closed must fail with EPIPE instead of ending the process.
    signal(SIGPIPE, SIG_IGN);

    ink_event_system_init(EVENT_SYSTEM_MODULE_PUBLIC_VERSION);
    ink_net_init(NET_SYSTEM_MODULE_PUBLIC_VERSION);
    netProcessor.init();
    eventProcessor.start(test_threads);

    EThread *main_thread = new EThread;
    main_thread->set_specific();

    netProcessor.init_socks();
    SSLInitializeLibrary();
    SSLConfig::startup();
    // An installed sni.yaml could fail to load, ending the suite, or match the loopback destinations and change the
    // client TLS context, so the suite starts from an empty SNI configuration.
    RecSetRecordString("proxy.config.ssl.servername.filename", "/dev/null", REC_SOURCE_EXPLICIT);
    SNIConfig::startup();
    SSLInitializeStatistics();
  }

  // The ET_NET threads keep polling and touching network state until stopped, so they must finish before static
  // destruction frees the globals they read.
  void
  testRunEnded(Catch::TestRunStats const & /* testRunStats */) override
  {
    TSSystemState::shut_down_event_system();
    for (EThread *ethread : eventProcessor.active_ethreads()) {
      if (ethread->tid != ink_thread_null()) {
        ink_thread_join(ethread->tid);
      }
    }
  }
};

CATCH_REGISTER_LISTENER(EventProcessorListener);
