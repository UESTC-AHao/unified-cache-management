/**
 * MIT License
 *
 * Copyright (c) 2025 Huawei Technologies Co., Ltd. All rights reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 * */
#ifndef UNIFIEDCACHE_POSIX_STORE_CC_HOTNESS_TRACKER_H
#define UNIFIEDCACHE_POSIX_STORE_CC_HOTNESS_TRACKER_H

#include <atomic>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>
#include "backend_manager.h"
#include "thread/thread_pool.h"
#include "type/types.h"

namespace UC::PosixStore {

// How the tracker treats repeated touches of one block. Chosen by posix_hotness_dedup_mode.
enum class HotnessDedupMode {
    // "none": every touch becomes one utime, as before dedup existed.
    None,
    // "dispatch_set": the dispatcher keeps the blocks waiting for a utime in a per-backend set and
    // hands a backend its next batch only when the backend's worker is free. A repeat of a waiting
    // block is merged into it.
    DispatchSet,
    // "dispatch_unordered": like dispatch_set, but the waiting blocks sit in the set alone, with no
    // FIFO order. A batch takes whichever blocks the set yields first, so under a long backlog some
    // blocks may wait much longer than others.
    DispatchUnordered,
    // "inflight_set": a block that sits in a batch that has not finished is skipped.
    InflightSet,
};

// Returns false for an unknown name. The names are none, dispatch_set, dispatch_unordered and
// inflight_set.
bool ParseHotnessDedupMode(const std::string& name, HotnessDedupMode& mode);

class HotnessTracker {
public:
    HotnessTracker() = default;
    HotnessTracker(const HotnessTracker&) = delete;
    HotnessTracker& operator=(const HotnessTracker&) = delete;
    ~HotnessTracker();
    Status Setup(const SpaceLayout* layout, const BackendManager* backendMgr,
                 HotnessDedupMode mode);
    void Touch(const Detail::BlockId& blockId);

private:
    struct Batch {
        BackendManager::BackendAttempt attempt;
        std::vector<Detail::BlockId> blocks;
    };
    // dispatch_set and dispatch_unordered: blocks of one backend that still need a utime and are
    // not in any batch yet. Only the dispatcher touches it. members holds every waiting block and
    // drops repeats; order keeps them FIFO and is used by dispatch_set only.
    struct BackendQueue {
        // Backend state seen by the latest block routed here, carried by the next batch.
        BackendManager::BackendAttempt attempt;
        std::deque<Detail::BlockId> order;
        std::unordered_set<Detail::BlockId, Detail::BlockIdHasher> members;
    };
    // inflight_set: blocks of one backend that sit in a batch not yet finished. The dispatcher adds
    // them, the worker removes them when the batch is done.
    struct InFlight {
        std::mutex mtx;
        std::unordered_set<Detail::BlockId, Detail::BlockIdHasher> blocks;
    };

    static void Register(const HotnessTracker* tracker);
    static void Unregister(const HotnessTracker* tracker);
    void DispatchLoop();
    // none and inflight_set: groups the blocks by backend and pushes one batch per backend.
    void Dispatch(std::deque<Detail::BlockId>& blocks);
    // Removes the blocks of the batch that are already in flight and returns how many.
    size_t SkipInFlight(size_t index, Batch& batch);
    // dispatch_set and dispatch_unordered: the blocks wait in per-backend queues until the
    // backend's worker is free.
    bool UsesBackendQueues() const;
    // Routes the blocks to the backend queues, merging repeats.
    void Enqueue(std::deque<Detail::BlockId>& blocks);
    // Takes up to n waiting blocks out of the queue, in FIFO order for dispatch_set.
    void TakeBlocks(BackendQueue& queue, size_t n, std::vector<Detail::BlockId>& out);
    bool PushBatches();
    void DropUnhealthy();
    // Accounts for the blocks that left the pipeline before reaching a worker.
    void Settle(size_t noBackend, size_t deduped);
    void ReportGauges();
    void TouchBatch(const Batch& batch);
    const SpaceLayout* layout_{nullptr};
    const BackendManager* backendMgr_{nullptr};
    HotnessDedupMode mode_{HotnessDedupMode::None};
    std::deque<Detail::BlockId> produceQueue_;
    std::mutex queueMtx_;
    // Blocks in produceQueue_, in the backend queues, and in batches not yet finished. Bounded by
    // kMaxPendingBlocks.
    std::atomic<size_t> pendingBlocks_{0};
    // Blocks in batches a worker is running, including workers the pool detached on timeout.
    std::atomic<size_t> runningBlocks_{0};
    // Blocks that still need a utime: the backend queues plus unfinished batches. Distinct blocks
    // when a dedup mode is on.
    std::atomic<size_t> toTouchBlocks_{0};
    std::atomic<size_t> droppedBlocks_{0};
    std::atomic<bool> stop_{false};
    // dispatch_set and dispatch_unordered only. Declared before utimeSrv_ so they outlive the workers.
    std::vector<BackendQueue> backendQueues_;
    // Batches pushed to the pool that no worker has picked up yet, per backend. A deque because
    // an atomic cannot move.
    std::deque<std::atomic<size_t>> waitingBatches_;
    // inflight_set only. A deque because InFlight holds a mutex and cannot move.
    std::deque<InFlight> inFlight_;
    ThreadPool<Batch> utimeSrv_;
    std::thread dispatcher_;
};

}  // namespace UC::PosixStore

#endif
