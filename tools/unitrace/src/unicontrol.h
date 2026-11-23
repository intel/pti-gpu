
//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#ifndef PTI_TOOLS_UNITRACE_UNICONTROL_H_
#define PTI_TOOLS_UNITRACE_UNICONTROL_H_

#include "shared_memory.h"
#ifndef _WIN32
#include <stdlib.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <linux/futex.h>
#include <unistd.h>
#include <csignal>
#include <climits>
#include <pthread.h>
#else  /* _WIN32 */
#include <windows.h>
#endif /* _WIN32 */
#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <thread>

extern char **environ;

// The metric sampling/flush control segments are private to one launcher and
// the processes it starts. Their names carry a per-run random id: the launcher
// generates it (never reusing one inherited from an enclosing run) and hands it
// to the collector through UNITRACE_ControlId, so the names are neither
// predictable (another local user cannot pre-create them in the sticky
// /dev/shm) nor shared between concurrent or nested runs. The collector only
// reads the id; without one it has no metric control channel.
#define UNITRACE_METRIC_SAMPLING_CONTROL "unitrace_metric_sampling_control"
#define UNITRACE_METRIC_FLUSH_CONTROL "unitrace_metric_flush_control"
#define UNITRACE_METRIC_CONTROL_PREFIX "unitrace_metric_"
#define UNITRACE_CONTROL_ID_ENV "UNITRACE_ControlId"

#ifdef _WIN32
// Signaled by the collector when initialization finishes; the target PID is appended.
#define UNITRACE_INIT_DONE_EVENT_PREFIX "unitrace_init_done_"
#endif /* _WIN32 */

enum TemporalControlState {
  TEMPORAL_RESUMED = 0,
  TEMPORAL_PAUSED = 1,
  TEMPORAL_STOPPED = 2
};

struct TemporalControl {
  TemporalControlState state_;
  // Count of transitions into TEMPORAL_RESUMED. Never reset; readers detect
  // a resume by comparing with the value they last saw.
  std::atomic<uint32_t> resume_epoch_;
  char padding_[1024 - sizeof(TemporalControlState) - sizeof(std::atomic<uint32_t>)];
};

// Collection state a sampling thread saw at its previous metric drain.
struct MetricSamplingWindow {
  uint32_t resume_epoch_ = 0;
  bool resumed_ = true;
};

// Shared-memory control used by the parent unitrace process to know when its
// instrumented child processes have flushed their metric data, using a simple
// pair of counters instead of a per-PID slot table:
//
//   flush_started_   monotonic count of children that have BEGUN flushing since
//                    the session stopped (only ever incremented). It opens the
//                    readiness gate: until at least one child has started there
//                    is nothing to wait for.
//   flush_completed_ number of children that have COMPLETED flushing
//
// A child only touches these counters when it actually flushes: on observing
// the session stop it increments flush_started_(SignalChildFlushStarted), and
// decrements flush_completed_ (SignalChildDataReady) after the flushing is
// completed. A child that never observes the stop (e.g. a non-GPU process 
// that inherited the tool via LD_PRELOAD but issues no L0/CL calls
// never touches the counters, so it is naturally invisible and cannot
// stall the parent -- no registration or per-PID bookkeeping is needed.
//
// Readiness: flush_started_ == flush_completed_ (see CheckChildDataReadyState).
// Because a child observes the stop only on its next collection check, the
// parent applies a short start-of-flush grace (kChildFlushStartGraceMs_) before
// trusting an early ready result, so a fast sibling that already finished does
// not cause the parent to skip a child that has not begun flushing yet (see
// IsChildDataReadyTrusted).
//
// Tradeoff vs. the per-PID slot table: a child killed mid-flush increments
// flush_started_ but never increments flush_completed_, so readiness never goes
// true and // the parent falls back to its bounded timeout. The counters carry
// no per-PID identity, so there is no liveness-based reaping to recover such a
// child early; this simplicity is the intended cost.
struct MetricFlushControl {
  std::atomic<int32_t> flush_started_;
  std::atomic<int32_t> flush_completed_;
};


class UniController{
  public:
    typedef void (*SessionStoppedCallback)(void);

    static void SetSessionStoppedCallback(SessionStoppedCallback callback) {
      session_stopped_callback_ = callback;
    }

    // Idle-process fix: a stop is normally only seen from collector callbacks,
    // so an idle process never flushes. This watcher blocks on the named
    // session's shm state and fires the flush itself, holding no collector lock.
    static void StartSessionStopWatcher() {
      if (utils::GetEnv("UNITRACE_Session").empty()) {
        return;
      }
      if (session_stopped_callback_ == nullptr) {
        return;  // nothing to flush to; do not spin a thread
      }
      if (session_watcher_running_.exchange(true)) {
        return;  // already started
      }

#ifndef _WIN32
      // Spawn the watcher with all signals blocked (a new thread copies the
      // creator's mask) so a signal handler never runs on it and self-joins
      // in Teardown -> StopSessionStopWatcher (EDEADLK -> std::terminate).
      sigset_t all_signals, prev_mask;
      sigfillset(&all_signals);
      pthread_sigmask(SIG_SETMASK, &all_signals, &prev_mask);
#endif /* _WIN32 */

      // Heap-allocated so a forked child can drop the inherited handle without
      // touching its stale pthread descriptor (see RearmSessionWatcherAfterFork).
      bool started = false;
      try {
        session_watcher_thread_ = new std::thread(SessionWatcherLoop);
        started = true;
      }
      catch (...) {
        // Runs from a library constructor / fork handler: never let the
        // exception escape. Degrade to passive stop detection instead.
        session_watcher_thread_ = nullptr;
      }

#ifndef _WIN32
      pthread_sigmask(SIG_SETMASK, &prev_mask, nullptr);
#endif /* _WIN32 */

      if (!started) {
        // Release the guard so a later attempt (e.g. a forked child) can retry.
        session_watcher_running_.store(false, std::memory_order_release);
      }
    }

    // Stop and join the watcher. MUST run before the tracer is destroyed so a
    // mid-flush watcher finishes first. Idempotent; safe with no watcher.
    static void StopSessionStopWatcher() {
      if (!session_watcher_running_.load(std::memory_order_acquire)) {
        return;
      }
      session_watcher_stop_.store(true, std::memory_order_release);
      // Wake a parked watcher so it sees the stop flag now. The state word is
      // unchanged (teardown is not a session stop), so it exits without flushing.
      WakeSessionWaiters();
      std::thread* watcher = session_watcher_thread_;
      session_watcher_thread_ = nullptr;
      if (watcher != nullptr) {
        if (watcher->joinable()) {
          // Signal masking makes a self-join unreachable for async signals;
          // guard anyway: on the watcher thread detach instead (EDEADLK).
          if (watcher->get_id() == std::this_thread::get_id()) {
            watcher->detach();
          } else {
            watcher->join();
          }
        }
        delete watcher;
      }
      session_watcher_running_.store(false, std::memory_order_release);
    }

#ifndef _WIN32
    // Fork child: the watcher thread was not duplicated by fork(), so start a
    // new one. Runs inside the atfork child handler: single-threaded, no app
    // code has resumed yet, so no locking is needed and no stop can be missed.
    static void RearmSessionWatcherAfterFork() {
      if (temporal_control_stopped_.load(std::memory_order_acquire)) {
        return;  // session already stopped before the fork; nothing to watch
      }
      // The inherited handle names a thread that does not exist here: drop it
      // without join()/detach() (leaks a tiny std::thread object). Reset both
      // guards copied from the parent so StartSessionStopWatcher() proceeds.
      session_watcher_thread_ = nullptr;
      session_watcher_running_.store(false, std::memory_order_release);
      session_watcher_stop_.store(false, std::memory_order_release);
      // session_shm_ is MAP_SHARED, so the new watcher parks on the same state
      // word as the parent: one FUTEX_WAKE from --stop releases every process.
      StartSessionStopWatcher();
    }
#endif /* _WIN32 */

    static void CreateTemporalControl(const char* session) {
      SharedMemoryReturnStatus ret = session_shm_.Create(session, sizeof(TemporalControl));
      if (ret == SHM_FAILED) {
        exit(-1);
      }
      if (ret == SHM_ALREADY_EXISTS) {
        // The mapping already existed (Windows: named mapping still held by
        // another process).  Only warn if it wasn't properly stopped.
        if (((TemporalControl*)session_shm_.GetPtr())->state_ != TEMPORAL_STOPPED) {
          std::cerr << "[WARNING] Session " << session << " was not stopped before reusing" << std::endl;
        }
      }
      SetTemporalState((TemporalControl*)session_shm_.GetPtr(), TEMPORAL_RESUMED);
    }

    static void AttachTemporalControlWrite(const char *session) {
      if (session_shm_.AttachWrite(session, sizeof(TemporalControl)) == SHM_FAILED) {
        exit(-1);
      }
    }

    // Runs inside the profiled application. A segment that is gone means the
    // session was stopped: no collection. A segment that cannot be mapped or
    // must not be trusted (reported by AttachRead) leaves session_shm_
    // unmapped, so IsCollectionEnabled() behaves as in a run without a
    // session: collection on (or governed by --start-paused and the ITT /
    // environment controls), but --pause/--resume/--stop cannot reach this
    // process. It never terminates the application.
    static void AttachTemporalControlRead(const char *session) {
      SharedMemoryReturnStatus ret = session_shm_.AttachRead(session, sizeof(TemporalControl));
      if (ret == SHM_STOPPED) {
        temporal_control_stopped_ = true;
      } else if (ret == SHM_FAILED) {
        std::cerr << "[WARNING] Session " << session << " control is unavailable in this process; collecting without pause/resume/stop control" << std::endl;
      }
    }

    static void ReleaseTemporalControl(void) {
      if (session_shm_.Release() == SHM_FAILED) {
        std::cerr << "[WARNING] ReleaseTemporalControl Failed" << std::endl;
      }
    }

    static void TemporalPause(const char *session) {
      AttachTemporalControlWrite(session);
      if (session_shm_.GetPtr() != nullptr) {
        if (((TemporalControl*)session_shm_.GetPtr())->state_ == TEMPORAL_STOPPED) {
          return;
        }
        SetTemporalState((TemporalControl*)session_shm_.GetPtr(), TEMPORAL_PAUSED);
        std::cerr << "[INFO] Session " << session << " is paused" << std::endl;
      }
    }

    static void TemporalResume(const char *session) {
      AttachTemporalControlWrite(session);
      if (session_shm_.GetPtr() != nullptr) {
        if (((TemporalControl*)session_shm_.GetPtr())->state_ == TEMPORAL_STOPPED) {
          return;
        }
        SetTemporalState((TemporalControl*)session_shm_.GetPtr(), TEMPORAL_RESUMED);
        std::cerr << "[INFO] Session " << session << " is resumed" << std::endl;
      }
    }

    static void TemporalStop(const char *session) {
      AttachTemporalControlWrite(session);
      if (session_shm_.GetPtr() != nullptr) {
        SetTemporalState((TemporalControl*)session_shm_.GetPtr(), TEMPORAL_STOPPED);
        // Wake every traced process parked on this session's state word. The
        // futex keys on the shared page, so this write mapping reaches all
        // read-mapped waiters. Must happen before Release() unmaps the page.
        WakeSessionWaiters();
        std::cerr << "[INFO] Session " << session << " is stopped and can no longer be paused or resumed" << std::endl;
      }
      // Release (unmap + unlink) the shared memory so a new session with the
      // same name can be created immediately.  The profiled process already has
      // the TEMPORAL_STOPPED value; its mapping remains valid until it munmaps.
      session_shm_.Release();
    }

    // Launcher side: the id for this run (generated by the launcher, never an
    // inherited one), exported for the collector, and the segment names
    // derived from it. Called once, early in the launcher, before any metric
    // control segment is created; also removes segments of dead launchers.
    static void SetMetricControlId(const std::string& id) {
      metric_control_id_ = id;
      metric_control_id_generated_ = true;
      utils::SetEnv(UNITRACE_CONTROL_ID_ENV, metric_control_id_.c_str());
      metric_sampling_control_name_ = std::string(UNITRACE_METRIC_SAMPLING_CONTROL) + "_" + metric_control_id_;
      metric_flush_control_name_ = std::string(UNITRACE_METRIC_FLUSH_CONTROL) + "_" + metric_control_id_;
#ifndef _WIN32
      SharedMemory::SweepOrphans(UNITRACE_METRIC_CONTROL_PREFIX);
#endif /* _WIN32 */
    }

    // The metric control segments are created by the launcher only, after it
    // set its own id; creating them with an inherited id would join an
    // enclosing run's segments.
    static void RequireMetricControlId() {
      if (!metric_control_id_generated_) {
        std::cerr << "[ERROR] Internal error: metric control id not set by the launcher" << std::endl;
        exit(-1);
      }
    }

    // Collector side (and launcher after SetMetricControlId): attach to the
    // run's metric control segments. Quietly false when this process has no
    // id, i.e. it was not started by a launcher that created them.
    static bool AttachMetricSampleWrite() {
      return !metric_control_id_.empty() &&
             metric_sample_shm_.AttachWrite(metric_sampling_control_name_.c_str(), sizeof(TemporalControl)) == SHM_SUCCESS;
    }
    static bool AttachMetricFlushWrite() {
      return !metric_control_id_.empty() &&
             metric_flush_shm_.AttachWrite(metric_flush_control_name_.c_str(), sizeof(MetricFlushControl)) == SHM_SUCCESS;
    }
    static bool AttachMetricFlushRead() {
      return !metric_control_id_.empty() &&
             metric_flush_shm_.AttachRead(metric_flush_control_name_.c_str(), sizeof(MetricFlushControl)) == SHM_SUCCESS;
    }

    static void CreateMetricSamplingControl() {
      RequireMetricControlId();
      if (metric_sample_shm_.Create(metric_sampling_control_name_.c_str(), sizeof(TemporalControl)) == SHM_FAILED) {
        exit(-1);
      }

      // Static init ran before main() parsed --start-paused; refresh it.
      start_paused_ = (utils::GetEnv("UNITRACE_StartPaused") == "1");
      if (start_paused_) {
        SetTemporalState((TemporalControl*)metric_sample_shm_.GetPtr(), TEMPORAL_PAUSED);
      } else {
        SetTemporalState((TemporalControl*)metric_sample_shm_.GetPtr(), TEMPORAL_RESUMED);
      }
    }

    static void ReleaseMetricSamplingControl() {
      if (metric_sample_shm_.GetPtr() != nullptr) {
        metric_sample_shm_.Release();
      }
    }

    static void CreateMetricFlushControl() {
      RequireMetricControlId();
      if (metric_flush_shm_.Create(metric_flush_control_name_.c_str(), sizeof(MetricFlushControl)) == SHM_FAILED) {
        exit(-1);
      }
      auto* ctl = (MetricFlushControl*)metric_flush_shm_.GetPtr();
      ctl->flush_started_.store(0, std::memory_order_release);
      ctl->flush_completed_.store(0, std::memory_order_release);
    }

    static void ReleaseMetricFlushControl() {
      if (metric_flush_shm_.GetPtr() != nullptr) {
        metric_flush_shm_.Release();
      }
    }

    // Called by the in-process tool (child) when it observes the session stop
    // and is about to flush its metric data, BEFORE the flush runs. Increments
    // flush_started_ (monotonic; opens the readiness gate) 
    // The matching increment of flush_completed_
    // happens in SignalChildDataReady() once the flush completes. A child that
    // never observes the stop never calls this, so it stays invisible to the
    // parent's readiness check.
    static void SignalChildFlushStarted() {
      auto* ctl = (MetricFlushControl*)metric_flush_shm_.GetPtr();
      if (ctl == nullptr) {
        if (!AttachMetricFlushWrite()) {
          return;
        }
        ctl = (MetricFlushControl*)metric_flush_shm_.GetPtr();
      }
      ctl->flush_started_.fetch_add(1, std::memory_order_acq_rel);
    }

    // Called by the in-process tool (child) when its session stops and metric
    // data has been flushed. Increments flush_completed_, balancing the
    // increment done by SignalChildFlushStarted().
    static void SignalChildDataReady() {
      auto* ctl = (MetricFlushControl*)metric_flush_shm_.GetPtr();
      if (ctl == nullptr) {
        if (!AttachMetricFlushWrite()) {
          return;
        }
        ctl = (MetricFlushControl*)metric_flush_shm_.GetPtr();
      }
      ctl->flush_completed_.fetch_add(1, std::memory_order_acq_rel);
    }

    // Returns:
    //   -1 : no child has started flushing
    //    0 : one or more children have started flusheing but not all of them
    //        have finished flushing. 
    //    1 : one or more children have started flusheing and all of them have
    //        finished flushing
    // If a child is killed mid-flush, flush_completed_ will not be bumped and 0
    // is returned and the parent falls back to its bounded timeout.
    // 
    static int CheckChildDataReadyState() {
      auto* ctl = (MetricFlushControl*)metric_flush_shm_.GetPtr();
      if (ctl == nullptr) {
        if (!AttachMetricFlushRead()) {
          return false;
        }
        ctl = (MetricFlushControl*)metric_flush_shm_.GetPtr();
      }
      
      auto started = ctl->flush_started_.load(std::memory_order_acquire);
      auto completed = ctl->flush_completed_.load(std::memory_order_acquire);
      if (started == 0) {
        return -1;
      }
      if (started == completed) {
        return 1;
      }
      return 0; 
    }

    // Grace period (ms) the parent waits after a session stop before it trusts
    // an CheckChildDataReady(State) == 1 result. This closes the start-of-flush race:
    // with multiple GPU children, a fast child can begin and finish flushing
    // (flush_started_ == 1, flush_completed_ == 0) before a slower sibling has
    // observed the stop and incremented the counters. Because the counters carry
    // no notion of "how many children will participate", the parent cannot tell
    // the slow child apart from "all done"; waiting out the grace gives every
    // child time to begin flushing (and thus raise flush_completed_) first.
    static constexpr int kChildFlushStartGraceMs_ = 500;

    // Combines CheckChildDataReadyState() with the start-of-flush grace: readiness is
    // trusted only when it holds AND the grace has elapsed since the parent
    // began waiting (elapsed_ms). 
    static bool IsChildDataReadyTrusted(int elapsed_ms) {
      auto state = CheckChildDataReadyState();
      if ((state != -1) && (state == 0)) {
        return false;
      }
      // No child ever flushed or all children completed flushing in elapsed_time
      return (elapsed_ms >= kChildFlushStartGraceMs_);
    }

    // Read-only check of the named session's state. Returns true if the
    // session shared memory is mapped and currently TEMPORAL_STOPPED. Unlike
    // IsMetricSamplingEnabled()/IsCollectionEnabled() this does NOT fire the
    // session-stopped callback, so it is safe to poll from the parent process.
    static bool IsSessionStopped(void) {
      if (metric_sample_shm_.GetPtr() != nullptr) {
        if (((TemporalControl*)metric_sample_shm_.GetPtr())->state_ == TEMPORAL_STOPPED) {
          return true;
        }
      }
      if (session_shm_.GetPtr() == nullptr) {
        return false;
      }
      return (((TemporalControl*)session_shm_.GetPtr())->state_ == TEMPORAL_STOPPED);
    }

    // Called once per sampling thread before its first IsMetricSamplingEnabled().
    static MetricSamplingWindow BeginMetricSamplingWindow(void) {
      MetricSamplingWindow window;
      const TemporalControl* ctl = MetricSamplingControl();
      if (ctl != nullptr) {
        window.resume_epoch_ = ctl->resume_epoch_.load(std::memory_order_acquire);
        window.resumed_ = (ctl->state_ == TEMPORAL_RESUMED);
      }
      return window;
    }

    // True if collection was resumed at any point since the previous call on
    // this window, i.e. the data drained since then may hold resumed samples.
    static bool IsMetricSamplingEnabled(MetricSamplingWindow& window) {
      const TemporalControl* ctl = MetricSamplingControl();
      if (ctl == nullptr) {
        return true;
      }

      // Epoch before state, so a racing resume is seen now or on the next call.
      const uint32_t epoch = ctl->resume_epoch_.load(std::memory_order_acquire);
      const TemporalControlState state = ctl->state_;

      if ((state == TEMPORAL_STOPPED) && (ctl == (TemporalControl*)session_shm_.GetPtr())) {
        // Named session was stopped. Fire the session-stopped callback once
        // so the owner of the metric sampling thread (the parent process)
        // can react to the stop. The callback is invoked at most once across
        // all sampling threads via the atomic exchange guard.
        if (session_stopped_callback_) {
          if (!session_stopped_notified_.exchange(true)) {
            session_stopped_callback_();
          }
        }
      }

      const bool resumed = (state == TEMPORAL_RESUMED);
      const bool save = window.resumed_ || resumed || (epoch != window.resume_epoch_);
      window.resume_epoch_ = epoch;
      window.resumed_ = resumed;
      return save;
    }

    // defer_callback: when true, report the stopped state WITHOUT synchronously
    // firing the session-stopped callback (and without consuming the one-shot
    // notify guard, so the notification stays armed). Pass true when calling
    // from code that already holds the collector's processing locks: firing
    // OnSessionStopped() there re-enters the collector (Flush ->
    // ProcessAllCommandsSubmitted) and deadlocks on the non-recursive
    // global_device_submissions_mutex_ (std::system_error / EDEADLK). With the
    // notification deferred, it fires later from a safe top-level call site
    // (e.g. the next OnEnter*Append* callback) where no collector lock is held.
    static bool IsCollectionEnabled(bool defer_callback = false) {
      // __itt_detach() is a permanent, one-way stop (see IttStop()). Once it
      // has been called, collection stays off for the rest of the process, so
      // short-circuit here before any of the pause/session/env-var checks
      // below. The flush is fired by IttStop() itself, not from here, so this
      // path does not need to touch session_stopped_notified_.
      if (itt_stopped_) {
        return false;
      }

      if (temporal_control_stopped_) {
        // Session is stopped. The very first detection may have happened in a
        // deferred context (under a collector lock, where firing the callback
        // synchronously would re-enter and deadlock), which set
        // temporal_control_stopped_ but skipped the notification. If the
        // notification is still pending and this is a safe (non-deferred)
        // top-level call site, fire it now -- otherwise the deferred callback
        // would be lost forever because every later call short-circuits here.
        if (session_stopped_callback_) {
          if (!defer_callback && !session_stopped_notified_.exchange(true)) {
            session_stopped_callback_();
          }
        }
        return false;
      }

      if (session_shm_.GetPtr() != nullptr) {
        TemporalControlState state = ((TemporalControl*)session_shm_.GetPtr())->state_;
        if (state == TEMPORAL_STOPPED) {
          temporal_control_stopped_ = true;
          if (session_stopped_callback_) {
            if (!defer_callback && !session_stopped_notified_.exchange(true)) {
              session_stopped_callback_();
            }
          }
          return false;
        }
        return (state == TEMPORAL_RESUMED);
      }

      if (start_paused_) {
        if (itt_paused_) {
          return false;
        }

        // Consult PTI_ENABLE_COLLECTION on every check rather than returning a
        // cached metric-sampling shm state: the application may toggle the env
        // var at any point to gate collection. IsCollectionEnabledByEnv() also
        // pushes the resulting state into the metric-sampling shared memory so
        // the parent's sampling thread -- which cannot see this child's
        // environment -- tracks the change.
        return IsCollectionEnabledByEnv(defer_callback);
      }
      return true;
    }

    static void IttPause(void) {
      itt_paused_ = true;
      utils::SetEnv("PTI_ENABLE_COLLECTION", "0");
      // shared memory for metric sampling created by parent process
      // we always need to check in child process if it still exist
      if (utils::GetEnv("UNITRACE_KernelMetrics") == "1") {
        if (AttachMetricSampleWrite()) {
          SetTemporalState((TemporalControl*)metric_sample_shm_.GetPtr(), TEMPORAL_PAUSED);
        }
      }
    }

    static void IttResume(void) {
      itt_paused_ = false;
      utils::SetEnv("PTI_ENABLE_COLLECTION", "1");
      // shared memory for metric sampling created by parent process
      // we always need to check in child process if it still exist
      if (utils::GetEnv("UNITRACE_KernelMetrics") == "1") {
        if (AttachMetricSampleWrite()) {
          SetTemporalState((TemporalControl*)metric_sample_shm_.GetPtr(), TEMPORAL_RESUMED);
        }
      }
    }

    // Handles __itt_detach(): a permanent, one-way stop of collection, as
    // opposed to the reversible IttPause()/IttResume() pair. Unlike pause,
    // this takes effect regardless of --start-paused and cannot be undone --
    // there is no "itt resume" that clears itt_stopped_. It models an
    // application that profiles a phase and then detaches the tool for good.
    static void IttStop(void) {
      itt_stopped_ = true;
      utils::SetEnv("PTI_ENABLE_COLLECTION", "-1");
      // shared memory for metric sampling created by parent process
      // we always need to check in child process if it still exist
      if (utils::GetEnv("UNITRACE_KernelMetrics") == "1") {
        if (AttachMetricSampleWrite()) {
          SetTemporalState((TemporalControl*)metric_sample_shm_.GetPtr(), TEMPORAL_STOPPED);
        }
      }
      // Flush the data collected so far, now. This is the purpose of detach:
      // get the profile out at stop time rather than waiting for process
      // teardown. Firing synchronously here is safe (no deadlock): __itt_detach()
      // runs on the application thread and the ITT path holds no collector lock,
      // so OnSessionStopped() -> Flush() -> ProcessAllCommandsSubmitted() can
      // take global_device_submissions_mutex_ without re-entering it. (This is
      // why the deferred-callback hazard documented on IsCollectionEnabled()
      // does not apply here.) FlushData() itself suppresses tracing of its own
      // API calls. The session_stopped_notified_ one-shot guard is shared with
      // those deferred sites, so the flush runs at most once.
      if (session_stopped_callback_ && !session_stopped_notified_.exchange(true)) {
        session_stopped_callback_();
      }
    }

  private:
    // All state_ writes go through here so each transition into
    // TEMPORAL_RESUMED bumps resume_epoch_.
    static void SetTemporalState(TemporalControl* ctl, TemporalControlState state) {
      if ((state == TEMPORAL_RESUMED) && (ctl->state_ != TEMPORAL_RESUMED)) {
        ctl->resume_epoch_.fetch_add(1, std::memory_order_release);
      }
      ctl->state_ = state;
    }

    // State gating metric sampling: the named session's, else (with
    // --start-paused) the one the application updates. nullptr if not gated.
    static const TemporalControl* MetricSamplingControl(void) {
      if (session_shm_.GetPtr() != nullptr) {
        return (const TemporalControl*)session_shm_.GetPtr();
      }
      if (start_paused_) {
        return (const TemporalControl*)metric_sample_shm_.GetPtr();
      }
      return nullptr;
    }

    // Body of the session-stop watcher thread (see StartSessionStopWatcher).
    static void SessionWatcherLoop() {
      while (!session_watcher_stop_.load(std::memory_order_acquire)) {
        if (IsSessionStopped()) {
          NotifySessionStopped();
          return;  // stop observed and flushed -- the watcher's job is done
        }
        // Block until the state word changes instead of polling: idle workers
        // cost no periodic wakeups; the bounded timeout is only a safety
        // backstop. Returns false (no futex / no word) -> exit, never poll.
        if (!WaitForSessionStateChange()) {
          return;
        }
      }
    }

    // Latch the stopped state and fire the one-shot flush. Shared by the
    // watcher and the collection-state call sites; the atomic exchange
    // guarantees the flush runs at most once whichever thread detects first.
    static void NotifySessionStopped() {
      temporal_control_stopped_ = true;
      if (session_stopped_callback_ &&
          !session_stopped_notified_.exchange(true)) {
        session_stopped_callback_();
      }
    }

    // Address of the named session's state word the watcher blocks on, or
    // null if session_shm_ is not mapped (already stopped+unlinked, or unnamed).
    static TemporalControlState* SessionStatePtr() {
      void* p = session_shm_.GetPtr();
      if (p == nullptr) {
        return nullptr;
      }
      return &((TemporalControl*)p)->state_;
    }

    // Park the watcher until the state word changes, a wake arrives, or the
    // safety timeout elapses; the caller re-checks what happened. Returns false
    // when no blocking wait is possible (no word, or Windows: no futex) -> exit.
    static bool WaitForSessionStateChange() {
#ifndef _WIN32
      TemporalControlState* state = SessionStatePtr();
      if (state == nullptr) {
        return false;  // nothing to wait on -> caller exits; never poll
      }
      // Volatile read forces a fresh load of the cross-process word and matches
      // what FUTEX_WAIT compares against, so "expected" is never stale.
      const uint32_t observed =
          *reinterpret_cast<volatile uint32_t*>(state);
      struct timespec ts;
      ts.tv_sec = kSessionWatchTimeoutMs_ / 1000;
      ts.tv_nsec = (kSessionWatchTimeoutMs_ % 1000) * 1000000L;
      // FUTEX_WAIT returns immediately (EAGAIN) if *state already differs from
      // observed, so a change that already happened is never missed; otherwise
      // it parks until FUTEX_WAKE, the timeout, or a signal (EINTR -> re-check).
      syscall(SYS_futex, reinterpret_cast<uint32_t*>(state), FUTEX_WAIT,
              observed, &ts, nullptr, 0);
      return true;
#else  /* _WIN32 */
      // No futex on Windows. Do NOT poll as a fallback -- exit the watcher.
      return false;
#endif /* _WIN32 */
    }

    // Wake any watcher parked on this process's session state word. Called
    // after a stop and on teardown. No-op without a futex (timeout re-checks).
    static void WakeSessionWaiters() {
#ifndef _WIN32
      TemporalControlState* state = SessionStatePtr();
      if (state == nullptr) {
        return;
      }
      syscall(SYS_futex, reinterpret_cast<uint32_t*>(state), FUTEX_WAKE,
              INT_MAX, nullptr, nullptr, 0);
#endif /* _WIN32 */
    }

    // Propagate the env-derived start-paused state into the
    // metric-sampling shared memory so the parent process (which owns the
    // sampling thread and cannot see this child's PTI_ENABLE_COLLECTION) can
    // pause/resume/stop sampling in step with the application. Only relevant
    // when kernel-metric sampling is active. Mirrors the shm writes done by
    // IttPause()/IttResume()/IttStop(); the child attaches lazily on first use
    // and only stores on subsequent calls, so this stays cheap on the hot path.
    static void PropagateCollectionStateToMetricSampling(TemporalControlState state) {
      if (utils::GetEnv("UNITRACE_KernelMetrics") != "1") {
        return;
      }
      if (metric_sample_shm_.GetPtr() == nullptr) {
        if (!AttachMetricSampleWrite()) {
          return;
        }
      }
      SetTemporalState((TemporalControl*)metric_sample_shm_.GetPtr(), state);
    }

    // Shared by IsCollectionEnabled() and IsMetricSamplingEnabled() under
    // --start-paused: consult the
    // PTI_ENABLE_COLLECTION environment variable, which the application (or
    // an outside controller that exported it) uses to gate collection, and
    // mirror the resulting state into the metric-sampling shared memory.
    //   "-1" -> permanent stop: latch temporal_control_stopped_ and fire the
    //           one-shot session-stopped flush (the env-var form of __itt_detach;
    //           IttStop() writes it and child processes inherit it).
    //   "0" / unset -> collection currently disabled.
    //   anything else -> enabled.
    // defer_callback follows the same contract as IsCollectionEnabled(): when
    // true, report the stopped state without firing the callback or consuming
    // the notify guard (used by callers holding a collector lock).
    static bool IsCollectionEnabledByEnv(bool defer_callback = false) {
      if (environ == nullptr) {
        return true;
      }

      char *env;
      char *value = nullptr;
      constexpr int len = sizeof("PTI_ENABLE_COLLECTION") - 1;  // do not count trailing '\0'
      char **cursor = environ;
      // PTI_ENABLE_COLLECTION is likely at the end if it is set
      while (*cursor) {
        cursor++;
      }
      cursor--;
      for (; (cursor != environ - 1) && ((env = *cursor) != nullptr); cursor--) {
        if ((env[0] == 'P') && (env[1] == 'T') && (env[2] == 'I') && (strncmp(env + 3, "_ENABLE_COLLECTION", len - 3) == 0) && (env[len] == '=')) {
          value = (env + len + 1);
          break;
        }
      }

      // Map the env-var value to a collection state and propagate it into the
      // metric-sampling shared memory. PTI_ENABLE_COLLECTION is process-local,
      // so a value set inside this (child) process is invisible to the parent
      // process that owns the metric sampling thread; pushing the state here
      // lets the parent's IsMetricSamplingEnabled() react to in-application
      // PTI_ENABLE_COLLECTION changes.
      //   "-1"        -> permanent stop
      //   "0" / unset -> paused (collection currently disabled)
      //   otherwise   -> resumed (collection enabled)
      const bool stopped = (value != nullptr) && (value[0] == '-') && (value[1] == '1');
      const bool disabled = (value == nullptr) || (*value == '0');
      PropagateCollectionStateToMetricSampling(
          stopped ? TEMPORAL_STOPPED : (disabled ? TEMPORAL_PAUSED : TEMPORAL_RESUMED));

      // "-1": env-var form of a permanent stop. Treat like a stopped session --
      // latch the stopped state and fire the one-shot flush callback so the data
      // is flushed once and every later check short-circuits at the top.
      if (stopped) {
        temporal_control_stopped_ = true;
        if (session_stopped_callback_) {
          if (!defer_callback && !session_stopped_notified_.exchange(true)) {
            session_stopped_callback_();
          }
        }
        return false;
      }

      if (disabled) {
        return false;
      }
      return true;
    }

    inline static bool start_paused_ = (utils::GetEnv("UNITRACE_StartPaused") == "1") ? true : false;
    // Inherited from the launcher (collector); replaced by SetMetricControlId() in the launcher.
    inline static std::string metric_control_id_ = utils::GetEnv(UNITRACE_CONTROL_ID_ENV);
    inline static bool metric_control_id_generated_ = false;
    inline static std::string metric_sampling_control_name_ =
        metric_control_id_.empty() ? std::string() : std::string(UNITRACE_METRIC_SAMPLING_CONTROL) + "_" + metric_control_id_;
    inline static std::string metric_flush_control_name_ =
        metric_control_id_.empty() ? std::string() : std::string(UNITRACE_METRIC_FLUSH_CONTROL) + "_" + metric_control_id_;
    inline static bool itt_paused_ = false;
    inline static bool itt_stopped_ = false;
    // when the session is stopped, the shared memory will be removed so processes started afterwards
    // gets null value for session_shm_.GetPtr()
    // but session_shm_.GetPtr() can also be null if the session is unnamed
    // this flag is true when session_shm_.GetPtr() is null but the named session is stopped
    // so subsequent processes are not profiled
    // Atomic: written by app threads and the watcher. Monotonic false->true
    // latch; the actual flush is gated by session_stopped_notified_.
    inline static std::atomic<bool> temporal_control_stopped_{false};
    inline static SessionStoppedCallback session_stopped_callback_ = nullptr;
    inline static std::atomic<bool> session_stopped_notified_{false};

    // Safety backstop for the watcher's blocking futex wait: bounds teardown
    // latency and covers a wake racing the wait arming. Stop-to-flush latency
    // on Linux comes from the cross-process wake, not this timeout.
    static constexpr int kSessionWatchTimeoutMs_ = 250;
    // Heap-allocated so a forked child can abandon the inherited handle by
    // nulling the pointer, never join()/detach() on a stale pthread descriptor.
    inline static std::thread* session_watcher_thread_ = nullptr;
    inline static std::atomic<bool> session_watcher_running_{false};
    inline static std::atomic<bool> session_watcher_stop_{false};

    inline static SharedMemory session_shm_;
    // shared memory to interact between child and parent process for metric sampling.
    // In application control can't be done using environment variable for metric sampling.
    // the sampling thread is owned by the parent process.
    inline static SharedMemory metric_sample_shm_;
    // shared memory for metric flush handshake between parent and child.
    // Used when -k is present to coordinate flushing metric data and computing metrics.
    inline static SharedMemory metric_flush_shm_;
};

#endif // PTI_TOOLS_UNITRACE_UNICONTROL_H_



