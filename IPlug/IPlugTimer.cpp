/*
 ==============================================================================
 
 This file is part of the iPlug 2 library. Copyright (C) the iPlug 2 developers. 
 
 See LICENSE.txt for  more info.
 
 ==============================================================================
*/

/**
 * @file
 * @brief Timer implementation
 */

#include "IPlugTimer.h"

using namespace iplug;

#if defined OS_MAC || defined OS_IOS

Timer* Timer::Create(ITimerFunction func, uint32_t intervalMs)
{
  return new Timer_impl(func, intervalMs);
}

Timer_impl::Timer_impl(ITimerFunction func, uint32_t intervalMs)
: mTimerFunc(func)
, mIntervalMs(intervalMs)
{
  CFRunLoopTimerContext context;
  context.version = 0;
  context.info = this;
  context.retain = nullptr;
  context.release = nullptr;
  context.copyDescription = nullptr;
  CFTimeInterval interval = intervalMs / 1000.0;
  CFRunLoopRef runLoop = CFRunLoopGetMain();
  mOSTimer = CFRunLoopTimerCreate(kCFAllocatorDefault, CFAbsoluteTimeGetCurrent(), interval, 0, 0, TimerProc, &context);
  CFRunLoopAddTimer(runLoop, mOSTimer, kCFRunLoopCommonModes);
}

Timer_impl::~Timer_impl()
{
  Stop();
}

void Timer_impl::Stop()
{
  if (mOSTimer)
  {
    CFRunLoopTimerInvalidate(mOSTimer);
    CFRelease(mOSTimer);
    mOSTimer = nullptr;
  }
}

void Timer_impl::TimerProc(CFRunLoopTimerRef timer, void *info)
{
  Timer_impl* itimer = (Timer_impl*) info;
  itimer->mTimerFunc(*itimer);
}

#elif defined OS_WIN

Timer* Timer::Create(ITimerFunction func, uint32_t intervalMs)
{
  return new Timer_impl(func, intervalMs);
}

WDL_Mutex Timer_impl::sMutex;
WDL_PtrList<Timer_impl> Timer_impl::sTimers;

Timer_impl::Timer_impl(ITimerFunction func, uint32_t intervalMs)
: mTimerFunc(func)
, mIntervalMs(intervalMs)

{
  ID = SetTimer(0, 0, intervalMs, TimerProc); //TODO: timer ID correct?
  
  if (ID)
  {
    WDL_MutexLock lock(&sMutex);
    sTimers.Add(this);
  }
}

Timer_impl::~Timer_impl()
{
  Stop();
}

void Timer_impl::Stop()
{
  if (ID)
  {
    KillTimer(0, ID);
    WDL_MutexLock lock(&sMutex);
    sTimers.DeletePtr(this);
    ID = 0;
  }
}

void CALLBACK Timer_impl::TimerProc(HWND hwnd, UINT uMsg, UINT_PTR idEvent, DWORD dwTime)
{
  WDL_MutexLock lock(&sMutex);

  for (auto i = 0; i < sTimers.GetSize(); i++)
  {
    Timer_impl* pTimer = sTimers.Get(i);
    
    if (pTimer->ID == idEvent)
    {
      pTimer->mTimerFunc(*pTimer);
      return;
    }
  }
}
#elif defined OS_WEB
Timer* Timer::Create(ITimerFunction func, uint32_t intervalMs)
{
  return new Timer_impl(func, intervalMs);
}

Timer_impl::Timer_impl(ITimerFunction func, uint32_t intervalMs)
: mTimerFunc(func)
{
  ID = emscripten_set_interval(TimerProc, intervalMs, this);
}

Timer_impl::~Timer_impl()
{
  Stop();
}

void Timer_impl::Stop()
{
  emscripten_clear_interval(ID);
}

void Timer_impl::TimerProc(void* userData)
{
  Timer_impl* itimer = (Timer_impl*) userData;
  itimer->mTimerFunc(*itimer);
}
#elif defined OS_LINUX

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <thread>

namespace
{
std::mutex sDispatcherMutex;
std::function<void(std::function<void()>)> sDispatcher;

/** How many recent tick costs the gate remembers. 60 fps is 60 samples a second, so the
 * window covers a little over two seconds of behaviour. */
constexpr size_t kTickWindow = 128;

/** A tick that only just answers does not mean the UI thread keeps up: the slowest
 * single tick is scheduler noise, the p99 is sustained load. The gate compares the p99
 * with the period, not with the worst case, so one outlier tick never starves the idle
 * path (the worst-case policy would have skipped every wake after one). */
uint32_t TickP99Us(const std::array<uint32_t, kTickWindow>& samples, size_t count)
{
  if (count == 0)
    return 0;

  std::array<uint32_t, kTickWindow> sorted = samples;
  const size_t idx = std::min(count - 1, (count * 99) / 100);
  std::nth_element(sorted.begin(), sorted.begin() + idx, sorted.begin() + count);
  return sorted[idx];
}

/** Test instrumentation: an artificial per-tick cost, so a harness can push the p99 over
 * the period and watch the gate hold without a real overload. 0 in normal builds. */
long SlowTickUs()
{
  static const long value = [] {
    if (const char* s = getenv("VOLUM_TIMER_SLOW_US"))
      return strtol(s, nullptr, 10);

    return 0L;
  }();
  return value;
}

bool GateLogWanted()
{
  static const bool value = getenv("VOLUM_TIMER_GATE_LOG") != nullptr;
  return value;
}
} // namespace

/** Held by shared_ptr so a tick that is already queued on the UI thread stays valid if
 * the timer - or the plug-in - goes away before that queue is drained. */
struct Timer_impl::State
{
  std::mutex mMutex;
  std::condition_variable mCv;
  bool mStopRequested = false;
  bool mAlive = true;
  Timer* mTimer = nullptr;
  Timer::ITimerFunction mFunc;

  // Recent tick costs, microseconds, a ring the runTick wrapper fills and the timer
  // thread reads for the gate. Guarded by mMutex, cheap: one array write per tick.
  std::array<uint32_t, kTickWindow> mTickCostsUs {};
  size_t mTickCostsCount = 0;
  size_t mTickCostsNext = 0;
};

Timer* Timer::Create(ITimerFunction func, uint32_t intervalMs)
{
  return new Timer_impl(func, intervalMs);
}

void Timer_impl::SetThreadDispatcher(std::function<void(std::function<void()>)> dispatcher)
{
  std::lock_guard<std::mutex> lock(sDispatcherMutex);
  sDispatcher = std::move(dispatcher);
}

Timer_impl::Timer_impl(ITimerFunction func, uint32_t intervalMs)
: mState(std::make_shared<State>())
{
  mState->mFunc = std::move(func);
  mState->mTimer = this;

  if (intervalMs == 0)
    intervalMs = 1;

  mThread = std::thread([state = mState, intervalMs] {
    int skipRun = 0;

    for (;;)
    {
      {
        std::unique_lock<std::mutex> lock(state->mMutex);
        state->mCv.wait_for(lock, std::chrono::milliseconds(intervalMs),
                            [state] { return state->mStopRequested; });

        if (state->mStopRequested)
          break;
      }

      auto runTick = [state] {
        // The measurement covers the whole tick, the injected test cost included: it is
        // the cost the UI thread actually paid that the gate reasons about.
        const auto tickStart = std::chrono::steady_clock::now();

        if (const long slowUs = SlowTickUs(); slowUs > 0)
          std::this_thread::sleep_for(std::chrono::microseconds(slowUs));

        {
          std::lock_guard<std::mutex> lock(state->mMutex);

          if (state->mAlive && state->mTimer)
            state->mFunc(*state->mTimer);
        }

        const uint32_t costUs = static_cast<uint32_t>(
          std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - tickStart).count());
        std::lock_guard<std::mutex> lock(state->mMutex);
        state->mTickCostsUs[state->mTickCostsNext] = costUs;
        state->mTickCostsNext = (state->mTickCostsNext + 1) % kTickWindow;

        if (state->mTickCostsCount < kTickWindow)
          ++state->mTickCostsCount;
      };

      // The gate, before dispatching: when the p99 of recent ticks costs more than the
      // whole period, the UI thread cannot keep up with one tick per wake, and queueing
      // another would only grow the backlog. Skip this wake; the p99 is a rolling
      // window, so ticks resume as soon as the load drops back under the period. A few
      // samples are needed first - an editor's first ticks always look slow.
      bool skip = false;
      {
        std::lock_guard<std::mutex> lock(state->mMutex);

        if (state->mTickCostsCount >= 16)
        {
          const uint32_t periodUs = intervalMs * 1000u;
          const uint32_t p99Us = TickP99Us(state->mTickCostsUs, state->mTickCostsCount);

          if (p99Us > periodUs)
          {
            // A skipped tick records no cost, so the window would stay stale above the
            // period forever and the gate would latch. Let one tick through every few
            // skips to re-measure: if the load is still there the gate holds, if it
            // dropped the fresh samples pull the p99 back under and ticks resume.
            if (skipRun >= 8)
            {
              skipRun = 0;

              if (GateLogWanted())
                fprintf(stderr, "[timer-gate] tick d'essai apres 8 reports\n");
            }
            else
            {
              skip = true;
              ++skipRun;

              if (GateLogWanted())
                fprintf(stderr, "[timer-gate] p99=%u us > periode=%u us : tick ignore\n", p99Us, periodUs);
            }
          }
          else
          {
            skipRun = 0;
          }
        }
      }

      // The dispatcher is called under its own mutex, so a platform layer that
      // replaces it (an editor closing, IGraphicsLinux::RegisterTimerDispatcher)
      // waits for the call in flight instead of leaving the timer thread holding
      // a stale dispatcher whose captured editor was already destroyed.
      std::lock_guard<std::mutex> lock(sDispatcherMutex);

      if (skip)
        continue;

      if (sDispatcher)
        sDispatcher(runTick);
      else
        runTick();
    }
  });
}

Timer_impl::~Timer_impl()
{
  Stop();
}

void Timer_impl::Stop()
{
  {
    std::lock_guard<std::mutex> lock(mState->mMutex);
    mState->mStopRequested = true;
    mState->mAlive = false;
    mState->mTimer = nullptr;
    mState->mCv.notify_all();
  }

  if (mThread.joinable())
  {
    // A timer stopped from inside its own callback must not wait for itself.
    if (std::this_thread::get_id() == mThread.get_id())
      mThread.detach();
    else
      mThread.join();
  }
}
#endif
