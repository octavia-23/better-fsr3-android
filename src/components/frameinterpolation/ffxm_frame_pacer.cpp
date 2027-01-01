// Copyright © 2026 Arm Limited.
// SPDX-License-Identifier: MIT

#include <host/ffxm_frame_pacer.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace arm
{

struct FfxmFramePacer {
    FfxmFramePacerDescription desc = {};
    uint64_t defaultRefreshPeriodNs = 8333333ull;
    uint32_t maxQueueDepth = 2;

    mutable std::mutex mutex;
    std::condition_variable cvHasWork;
    std::condition_variable cvHasSpace;
    std::condition_variable cvDrained;

    std::deque<FfxmFramePacerItem> queue;
    bool stopping = false;
    bool activePresent = false;
    std::thread presentThread;

    uint64_t lastPresentTimeNs = 0;
    uint64_t intervalCount = 0;
    double intervalSumMs = 0.0;
    FfxmErrorCode lastPresentError = FFXM_OK;
    FfxmFramePacerStats stats = {};

    uint64_t nowNs() const
    {
        if (desc.callbacks.getMonotonicTimeNs) {
            return desc.callbacks.getMonotonicTimeNs(desc.callbacks.callbackUserData);
        }
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    uint64_t queryRefreshPeriodNs() const
    {
        if (desc.callbacks.getRefreshPeriodNs) {
            uint64_t period = desc.callbacks.getRefreshPeriodNs(desc.callbacks.callbackUserData);
            if (period > 0) {
                return period;
            }
        }
        return defaultRefreshPeriodNs;
    }

    uint64_t computeDesiredPresentTimeNs(uint64_t currentNowNs, uint64_t refreshPeriodNs)
    {
        uint64_t anchorNs = lastPresentTimeNs;
        if (desc.mode == FFXM_FRAME_PACING_MODE_DISPLAY_TIMING && desc.callbacks.getLastPresentTimestampNs) {
            uint64_t actualNs = desc.callbacks.getLastPresentTimestampNs(desc.callbacks.callbackUserData);
            if (actualNs > 0) {
                anchorNs = actualNs;
            }
        }

        if (anchorNs == 0) {
            return currentNowNs;
        }

        uint64_t desiredNs = anchorNs + refreshPeriodNs;
        if (desiredNs < currentNowNs) {
            // Catch up cleanly to the next refresh-aligned slot without accumulating debt.
            uint64_t behind = currentNowNs - anchorNs;
            uint64_t steps = (behind + refreshPeriodNs - 1) / refreshPeriodNs;
            desiredNs = anchorNs + steps * refreshPeriodNs;
        }
        return desiredNs;
    }

    void waitUntil(uint64_t targetPresentTimeNs, uint64_t currentNowNs)
    {
        if (desc.mode == FFXM_FRAME_PACING_MODE_CHOREOGRAPHER && desc.callbacks.waitForVsync) {
            desc.callbacks.waitForVsync(targetPresentTimeNs, desc.callbacks.callbackUserData);
            return;
        }
        if (targetPresentTimeNs > currentNowNs) {
            std::this_thread::sleep_for(std::chrono::nanoseconds(targetPresentTimeNs - currentNowNs));
        }
    }

    FfxmErrorCode executePresent(const FfxmFramePacerItem& item)
    {
        const uint64_t refreshPeriodNs = queryRefreshPeriodNs();
        const uint64_t currentNowNs = nowNs();

        uint64_t desiredNs = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            desiredNs = computeDesiredPresentTimeNs(currentNowNs, refreshPeriodNs);
            stats.lastDesiredPresentTimeNs = desiredNs;
        }

        waitUntil(desiredNs, currentNowNs);

        const FfxmErrorCode presentErr =
            desc.callbacks.presentFrame(&item, desiredNs, desc.callbacks.callbackUserData);
        if (presentErr != FFXM_OK) {
            std::lock_guard<std::mutex> lock(mutex);
            if (lastPresentError == FFXM_OK) {
                lastPresentError = presentErr;
            }
            return presentErr;
        }

        const uint64_t completedNs = nowNs();
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (lastPresentTimeNs > 0 && completedNs >= lastPresentTimeNs) {
                const double deltaMs = static_cast<double>(completedNs - lastPresentTimeNs) * 1e-6;
                const double targetMs = static_cast<double>(refreshPeriodNs) * 1e-6;
                const double jitterMs = std::fabs(deltaMs - targetMs);
                intervalSumMs += deltaMs;
                intervalCount++;
                stats.meanPresentIntervalMs = intervalSumMs / static_cast<double>(intervalCount);
                if (jitterMs > stats.maxJitterMs) {
                    stats.maxJitterMs = jitterMs;
                }
            }
            lastPresentTimeNs = completedNs;
            if (item.isInterpolated) {
                stats.presentedInterpolated++;
            } else {
                stats.presentedReal++;
            }
        }
        return FFXM_OK;
    }

    void workerLoop()
    {
        for (;;) {
            FfxmFramePacerItem item = {};
            {
                std::unique_lock<std::mutex> lock(mutex);
                cvHasWork.wait(lock, [this]() { return stopping || !queue.empty(); });
                if (queue.empty() && stopping) {
                    break;
                }
                item = queue.front();
                queue.pop_front();
                stats.pendingQueueDepth = static_cast<uint32_t>(queue.size());
                activePresent = true;
                cvHasSpace.notify_one();
            }

            executePresent(item);

            {
                std::lock_guard<std::mutex> lock(mutex);
                activePresent = false;
                if (queue.empty()) {
                    cvDrained.notify_all();
                }
            }
        }
    }
};

extern "C" {

FFXM_API FfxmErrorCode ffxmFramePacerCreate(
    const FfxmFramePacerDescription* desc,
    FfxmFramePacer** outPacer)
{
    if (!desc || !outPacer || !desc->callbacks.presentFrame) {
        return FFXM_ERROR_INVALID_POINTER;
    }
    if (desc->mode == FFXM_FRAME_PACING_MODE_CHOREOGRAPHER && !desc->callbacks.waitForVsync) {
        return FFXM_ERROR_INVALID_ARGUMENT;
    }

    FfxmFramePacer* pacer = new FfxmFramePacer();
    pacer->desc = *desc;

    const uint32_t fps = desc->targetDisplayFps > 0 ? desc->targetDisplayFps : 120u;
    pacer->defaultRefreshPeriodNs = 1000000000ull / static_cast<uint64_t>(fps);

    uint32_t qDepth = desc->maxQueueDepth == 0 ? 2u : desc->maxQueueDepth;
    if (qDepth > 8u) {
        qDepth = 8u;
    }
    pacer->maxQueueDepth = qDepth;

    if (pacer->desc.decoupledThread) {
        pacer->presentThread = std::thread([pacer]() { pacer->workerLoop(); });
    }

    *outPacer = pacer;
    return FFXM_OK;
}

FFXM_API FfxmErrorCode ffxmFramePacerDestroy(FfxmFramePacer* pacer)
{
    if (!pacer) {
        return FFXM_OK;
    }

    if (pacer->presentThread.joinable()) {
        {
            std::lock_guard<std::mutex> lock(pacer->mutex);
            pacer->stopping = true;
            pacer->cvHasWork.notify_all();
            pacer->cvHasSpace.notify_all();
        }
        pacer->presentThread.join();
    }

    delete pacer;
    return FFXM_OK;
}

FFXM_API FfxmErrorCode ffxmFramePacerSubmit(
    FfxmFramePacer* pacer,
    const FfxmFramePacerItem* item)
{
    if (!pacer || !item) {
        return FFXM_ERROR_INVALID_POINTER;
    }

    if (!pacer->desc.decoupledThread) {
        {
            std::lock_guard<std::mutex> lock(pacer->mutex);
            if (item->isInterpolated) {
                pacer->stats.submittedInterpolated++;
            } else {
                pacer->stats.submittedReal++;
            }
        }
        return pacer->executePresent(*item);
    }

    std::unique_lock<std::mutex> lock(pacer->mutex);
    if (pacer->stopping) {
        return FFXM_ERROR_INVALID_ARGUMENT;
    }

    if (pacer->queue.size() >= pacer->maxQueueDepth) {
        if (pacer->desc.dropWhenFull) {
            if (item->isInterpolated) {
                pacer->stats.droppedFrames++;
                pacer->stats.submittedInterpolated++;
                return FFXM_OK;
            }
            // Prefer evicting a queued interpolated frame rather than dropping a real frame.
            auto it = std::find_if(pacer->queue.begin(), pacer->queue.end(),
                [](const FfxmFramePacerItem& queued) { return queued.isInterpolated; });
            if (it != pacer->queue.end()) {
                pacer->queue.erase(it);
                pacer->stats.droppedFrames++;
            } else {
                pacer->stats.droppedFrames++;
                pacer->stats.submittedReal++;
                return FFXM_OK;
            }
        } else {
            pacer->cvHasSpace.wait(lock, [pacer]() {
                return pacer->stopping || pacer->queue.size() < pacer->maxQueueDepth;
            });
            if (pacer->stopping) {
                return FFXM_ERROR_INVALID_ARGUMENT;
            }
        }
    }

    if (item->isInterpolated) {
        pacer->stats.submittedInterpolated++;
    } else {
        pacer->stats.submittedReal++;
    }
    pacer->queue.push_back(*item);
    pacer->stats.pendingQueueDepth = static_cast<uint32_t>(pacer->queue.size());
    pacer->cvHasWork.notify_one();
    return FFXM_OK;
}

FFXM_API FfxmErrorCode ffxmFramePacerFlush(FfxmFramePacer* pacer)
{
    if (!pacer) {
        return FFXM_ERROR_INVALID_POINTER;
    }
    if (!pacer->desc.decoupledThread) {
        return FFXM_OK;
    }

    std::unique_lock<std::mutex> lock(pacer->mutex);
    pacer->cvDrained.wait(lock, [pacer]() {
        return pacer->queue.empty() && !pacer->activePresent;
    });
    const FfxmErrorCode err = pacer->lastPresentError;
    pacer->lastPresentError = FFXM_OK;
    return err;
}

FFXM_API FfxmErrorCode ffxmFramePacerGetStats(
    const FfxmFramePacer* pacer,
    FfxmFramePacerStats* outStats)
{
    if (!pacer || !outStats) {
        return FFXM_ERROR_INVALID_POINTER;
    }
    std::lock_guard<std::mutex> lock(pacer->mutex);
    *outStats = pacer->stats;
    return FFXM_OK;
}

} // extern "C"

} // namespace arm
