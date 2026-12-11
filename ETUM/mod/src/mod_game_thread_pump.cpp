#include "mod_game_thread_pump.h"
#include "mod_logger.h"
#include "mod_config.h"

#include <mutex>
#include <deque>
#include <windows.h>

namespace ETUM { extern InjConfig g_cfg; }

namespace ETUM {

namespace {
    std::mutex g_mtx;
    std::deque<std::function<void()>> g_queue;

    // Caps how much can pile up if the drain point somehow stalls (e.g. a
    // long stretch with zero world spawns, which would be unusual on a
    // populated server but not impossible right after a restart). Oldest
    // work is dropped rather than the queue growing without bound — a lost
    // notification is far better than an unbounded allocation.
    // (the limit is config.ini [threading] game_thread_max_queued)

    // SEH-only wrapper, no C++ objects needing unwind inside the guarded
    // block — same convention as mod_hooks.cpp's CallConvStringToText_SEH
    // and mod_chat_hook.cpp's ReadFTextAsString: mixing __try/__except with
    // C++ objects requiring destruction in the SAME function needs /EHa,
    // so the guarded call is isolated in its own noinline function instead.
    __declspec(noinline) bool CallQueuedFn_SEH(const std::function<void()>& fn)
    {
        __try {
            fn();
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }
}

void EnqueueGameThreadWork(std::function<void()> fn)
{
    std::lock_guard<std::mutex> lk(g_mtx);
    if (g_queue.size() >= (size_t)g_cfg.gameThreadMaxQueued) {
        LOG_WARN("[GameThreadPump] Queue full (%zu) — dropping the oldest queued item. Either "
            "the drain point (HookedAddSpawnRequest) isn't firing, or work is being enqueued "
            "faster than it can drain.", (size_t)g_cfg.gameThreadMaxQueued);
        g_queue.pop_front();
    }
    g_queue.push_back(std::move(fn));
}

void DrainGameThreadWork()
{
    // Swap out under the lock, run the actual calls outside it — a queued
    // item enqueuing MORE work (not expected today, but not forbidden
    // either) must not try to re-acquire g_mtx and deadlock.
    std::deque<std::function<void()>> work;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        if (g_queue.empty()) return;
        work.swap(g_queue);
    }

    for (auto& fn : work) {
        if (!CallQueuedFn_SEH(fn)) {
            LOG_WARN("[GameThreadPump] SEH fault running a queued game-thread call — skipped, "
                "drain loop continues with whatever else was queued.");
        }
    }

    // [Diagnostic] Only logged when there was actually something to run,
    // so this stays quiet on the (very frequent) empty-drain path. If this
    // line NEVER appears while "[Notifications] Queued" does, the drain
    // point itself isn't firing — see mod_game_thread_pump.h.
    LOG_DIAG("[GameThreadPump] Drained %zu queued game-thread call(s).", work.size());
}

} // namespace ETUM
