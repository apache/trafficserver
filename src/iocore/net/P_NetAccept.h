/** @file

  A brief file description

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

/****************************************************************************

  NetAccept.h


   NetAccept is a generalized facility which allows
   Connections of different classes to be accepted either
   from a blockable thread or by adaptive polling.

   It is used by the NetProcessor and the ClusterProcessor
   and should be considered PRIVATE to processor implementations.



 ****************************************************************************/
#pragma once

#include "iocore/net/Net.h"
#include "iocore/net/NetProcessor.h"
#include "iocore/net/NetAcceptEventIO.h"
#include "Server.h"

#include <atomic>
#include <memory>
#include <vector>

struct NetAccept;
struct HttpProxyPort;
class Event;
class SSLNextProtocolAccept;
//
// Default accept function
//   Accepts as many connections as possible, returning the number accepted
//   or -1 to stop accepting.
//
using AcceptFunction    = int(NetAccept *, void *, bool);
using AcceptFunctionPtr = AcceptFunction *;
AcceptFunction net_accept;

class UnixNetVConnection;

struct NetAcceptAction : public Action, public RefCountObjInHeap {
  NetAcceptAction(Continuation *cont, Server *s)
  {
    continuation = cont;
    if (cont != nullptr) {
      mutex = cont->mutex;
    }
    _server.store(s, std::memory_order_release);
    _close_finished.store(s == nullptr, std::memory_order_release);
  }

  /** Whether this action still owns an open listening socket.

    Accept paths must consult this before dispatching EVENT_ERROR. It is
    cleared by cancel() before Action::cancel() sets @c cancelled, so it goes
    false no later than the cancellation the continuation is aware of, and it
    is safe to read from any thread. Reading @c cancelled instead is too
    late: accept() reports EBADF as soon as the socket closes, which is
    before @c cancelled is set.

  */
  bool
  is_listening() const
  {
    return _server.load(std::memory_order_acquire) != nullptr;
  }

  void
  cancel(Continuation *cont = nullptr) override
  {
    // Use atomic exchange so only one thread closes the server, preventing
    // use-after-free races between cancel() and acceptEvent() cleanup. This
    // must stay ahead of Action::cancel(), see is_listening().
    Server *s = _server.exchange(nullptr, std::memory_order_acq_rel);
    if (s != nullptr) {
      s->close();
    }
    if (!cancelled) {
      Action::cancel(cont);
    }
    if (s != nullptr) {
      // The last access to the server or to this action by the thread that closed the socket, see close_finished().
      _close_finished.store(true, std::memory_order_release);
    }
  }

  /** Whether the cancel() call that closed the listening socket has returned.

    An acceptor whose action is no longer listening must wait for this before
    deleting itself. Clearing @c _server is the first thing cancel() does, so
    another thread can still be closing the socket embedded in the acceptor:
    accept() reports EBADF once the descriptor is closed, before close()
    returns. Safe to read from any thread.
  */
  bool
  close_finished() const
  {
    return _close_finished.load(std::memory_order_acquire);
  }

  ~NetAcceptAction() override
  {
    static DbgCtl dbg_ctl{"net_accept"};
    Dbg(dbg_ctl, "NetAcceptAction dying");
  }

private:
  /// Cleared exactly once, by cancel(). Private so the ordering above is the
  /// only way this transitions to null.
  std::atomic<Server *> _server{nullptr};

  /// Set by the cancel() call that took @c _server, once it is done with the server and this action.
  std::atomic<bool> _close_finished{true};
};

//
// NetAccept
// Handles accepting connections.
//
struct NetAccept : public Continuation {
  ink_hrtime             period = 0;
  Server                 server;
  int                    ifd = NO_FD;
  int                    id  = -1;
  Ptr<NetAcceptAction>   action_;
  SSLNextProtocolAccept *snpa = nullptr;
  NetAcceptEventIO       ep;

  HttpProxyPort *proxyPort = nullptr;
  AcceptOptions  opt;

  /** Listen backlog scale currently applied to @a server, in permille.

      Tracks @c Watchdog::backlog_scale_permille() so the accept paths can re-listen only on a change rather
      than on every pass. Shared by acceptors cloned onto one listening socket, so whichever of them
      resizes it is seen by the rest; an acceptor that opens its own socket gets its own value (see
      @c accept_per_thread). The watchdog publishes the target and never touches the socket itself,
      which keeps it clear of the event system's locks.
  */
  std::shared_ptr<std::atomic<int>> applied_backlog_permille = std::make_shared<std::atomic<int>>(1000);

  /** Pending retry timer for an @c acceptFastEvent pass that refused under watchdog backpressure.

      Every arrival on the edge-triggered listen fd wakes the acceptor, so without this each refused
      pass would start its own timer chain. At most one is kept outstanding per acceptor.
  */
  Event *refuse_retry = nullptr;

  /** True only for acceptors driven by @c acceptFastEvent, the sole place @c refuse_retry is armed.

      Only these acceptors run on a shared NetHandler mutex that is released between events. An acceptor on a dedicated
      accept thread holds that thread's mutex for the thread's lifetime, so @c retire() must never wait on it.
  */
  bool uses_fast_accept = false;

  /** True for acceptors run by @c acceptLoopEvent on their own thread. That thread deletes the acceptor when it leaves its
      loop, so @c retire() must leave it alone or the acceptor would be freed under a thread still using it.
  */
  bool owned_by_accept_thread = false;

  /** Two-party handoff that decides who deletes an @c owned_by_accept_thread acceptor registered in @c naVec.

      Both the accept thread (on leaving its loop) and the stopping thread (in @c retire(), after it has finished with the
      acceptor) call @c release_dedicated(); the second caller deletes, so neither has to wait on the other. Null for the extra
      accept-thread copies, which nothing else references and which delete themselves.
  */
  std::shared_ptr<std::atomic<int>> dedicated_release;

  /** Called once by each of the two parties; deletes this acceptor on the second call. Do not touch the acceptor afterwards. */
  void release_dedicated();

  /** True when this acceptor opened a listening socket of its own (@c proxy.config.exec_thread.listen), as opposed to
      sharing the original's. Cancelling the shared action closes only the original's socket, so these must be
      closed by their owning thread.
  */
  bool owns_listen_socket = false;

  /** Per-thread copies made by @c init_accept_per_thread(), kept on the original so @c retire() can reach them. */
  std::vector<NetAccept *> per_thread_clones;

  /** True for dedicated accept threads that wait in @c poll before each @c accept4 so that watchdog refusal is evaluated
      immediately ahead of it. Set only when the watchdog is enabled; the listen socket is then non-blocking.
  */
  bool poll_before_accept = false;

  /** Event thread whose NetHandler mutex serializes this acceptor, set alongside @c uses_fast_accept. */
  EThread *accept_thread = nullptr;

  virtual NetProcessor *getNetProcessor() const;

  virtual void init_accept(EThread *t = nullptr);
  bool         init_accept_loop();
  bool         init_accept_per_thread();
  virtual void stop_accept();

  /** Disposes of an acceptor already passed through @c stop_accept(), in place of @c delete.

      Acceptors owned by a dedicated accept thread are released through @c release_dedicated(): that thread exits once it
      sees the action cancelled, and whichever of it and this call finishes second deletes the acceptor.

      The retry timer must be cancelled under the owning thread's mutex, and that thread may be wedged holding it, so the
      caller must not wait. The cancel and the delete are handed to the owning thread instead.
  */
  void               retire();
  virtual NetAccept *clone() const;

  /** Listen without blocking.
   *
   * For a blocking listen, use do_blocking_listen.
   *
   * @see do_blocking_listen
   */
  int do_listen();
  int do_blocking_listen();
  int do_blocking_accept(EThread *t);

  virtual int acceptEvent(int event, void *e);

  /** Deletes this @c acceptEvent acceptor once its action is cancelled and the cancel() that closed its socket has returned.

      @param[in] e The periodic accept event, cancelled along with the acceptor.
      @return EVENT_DONE if the acceptor was deleted, EVENT_CONT if @a e should bring it back to try again.
  */
  int         retire_after_cancel(Event *e);
  virtual int acceptFastEvent(int event, void *e);
  virtual int accept_per_thread(int event, void *e);
  int         acceptLoopEvent(int event, Event *e);
  void        cancel();

  explicit NetAccept(const NetProcessor::AcceptOptions &);
  ~NetAccept() override { action_ = nullptr; }

private:
  int do_listen_impl(bool non_blocking);
};

extern Ptr<ProxyMutex>          naVecMutex;
extern std::vector<NetAccept *> naVec;

// Reads the accept policy that every acceptor shares, and keeps it current as its records change.
// Call once per process, before any acceptor starts.
void initialize_accept_policy();
