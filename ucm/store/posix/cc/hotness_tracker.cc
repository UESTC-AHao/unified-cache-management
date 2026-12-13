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
#include "hotness_tracker.h"
#include <algorithm>
#include <chrono>
#include <string>
#include <utility>
#include <utime.h>
#include "logger/logger.h"
#include "metrics_api.h"
#include "thread/cpu_affinity.h"

namespace UC::PosixStore {

namespace {

// Keeps memory bounded when a backend hangs. Touches over this limit are dropped.
constexpr size_t kMaxPendingBlocks = 655360;
// dispatch_set: most blocks in one batch. Blocks stay in the backend queue, where repeats are
// merged, until a worker is about to be free, so smaller batches merge more repeats.
constexpr size_t kBatchBlocks = 1024;
// dispatch_set: batches per backend that may wait in the pool for a worker. One keeps the
// backend's worker busy without moving blocks out of the backend queue early.
constexpr size_t kMaxWaitingBatches = 1;
// How often the dispatcher reports the gauges.
constexpr auto kReportInterval = std::chrono::seconds(1);

// Every tracker in the process. PP schedulers run one Posix store, and so one tracker, per stage,
// and they all write the same gauges, so each report sums all trackers instead of letting an idle
// stage overwrite a busy one.
struct Registry {
    std::mutex mtx;
    std::vector<const HotnessTracker*> trackers;
};

// Never destroyed, so a tracker torn down during process exit still finds it.
Registry& TheRegistry()
{
    static auto* registry = new Registry;
    return *registry;
}

const char* ModeName(HotnessDedupMode mode)
{
    switch (mode) {
        case HotnessDedupMode::DispatchSet: return "dispatch_set";
        case HotnessDedupMode::DispatchUnordered: return "dispatch_unordered";
        case HotnessDedupMode::InflightSet: return "inflight_set";
        default: return "none";
    }
}

}  // namespace

bool ParseHotnessDedupMode(const std::string& name, HotnessDedupMode& mode)
{
    if (name == "none") {
        mode = HotnessDedupMode::None;
    } else if (name == "dispatch_set") {
        mode = HotnessDedupMode::DispatchSet;
    } else if (name == "dispatch_unordered") {
        mode = HotnessDedupMode::DispatchUnordered;
    } else if (name == "inflight_set") {
        mode = HotnessDedupMode::InflightSet;
    } else {
        return false;
    }
    return true;
}

void HotnessTracker::Register(const HotnessTracker* tracker)
{
    auto& r = TheRegistry();
    std::lock_guard<std::mutex> lock(r.mtx);
    r.trackers.push_back(tracker);
}

void HotnessTracker::Unregister(const HotnessTracker* tracker)
{
    auto& r = TheRegistry();
    std::lock_guard<std::mutex> lock(r.mtx);
    r.trackers.erase(std::remove(r.trackers.begin(), r.trackers.end(), tracker),
                     r.trackers.end());
}

HotnessTracker::~HotnessTracker()
{
    Unregister(this);
    stop_.store(true);
    if (dispatcher_.joinable()) { dispatcher_.join(); }
}

Status HotnessTracker::Setup(const SpaceLayout* layout, const BackendManager* backendMgr,
                             HotnessDedupMode mode)
{
    layout_ = layout;
    backendMgr_ = backendMgr;
    mode_ = mode;
    const auto count = backendMgr_->BackendCount();
    if (UsesBackendQueues()) {
        backendQueues_ =std::vector<BackendQueue>(count);
        for (size_t i = 0; i < count; ++i) { waitingBatches_.emplace_back(0); }
    } else if (mode_ == HotnessDedupMode::InflightSet) {
        for (size_t i = 0; i < count; ++i) { inFlight_.emplace_back(); }
    }
    const auto success =
        utimeSrv_.SetWorkerFn([this](Batch& batch, auto&) { TouchBatch(batch); })
            .SetWorkerTimeoutFn(
                [this](Batch& batch, auto) {
                    backendMgr_->RecordResult(batch.attempt, Status::Timeout());
                    UC_WARN(
                        "Hotness batch of {} block(s) in backend({}:{}) timed out; a new worker "
                        "takes over.",
                        batch.blocks.size(), batch.attempt.index,
                        backendMgr_->Backends()[batch.attempt.index]);
                },
                backendMgr_->IoTimeoutMs())
            .SetNWorker(count)
            .Run();
    if (!success) { return Status::Error("failed to run hotness utime thread pool"); }
    Register(this);
    try {
        dispatcher_ = std::thread(&HotnessTracker::DispatchLoop, this);
    } catch (const std::exception& e) {
        UC_ERROR("Failed({}) to create hotness dispatcher thread.", e.what());
        return Status::OutOfMemory();
    }
    UC_INFO("Hotness tracker started with dedup mode {}.", ModeName(mode_));
    return Status::OK();
}

void HotnessTracker::Touch(const Detail::BlockId& blockId)
{
    if (pendingBlocks_.fetch_add(1, std::memory_order_relaxed) < kMaxPendingBlocks) {
        std::lock_guard<std::mutex> lock(queueMtx_);
        produceQueue_.push_back(blockId);
    } else {
        pendingBlocks_.fetch_sub(1, std::memory_order_relaxed);
        droppedBlocks_.fetch_add(1, std::memory_order_relaxed);
    }
}

void HotnessTracker::DispatchLoop()
{
    auto nameStatus = CpuAffinity::SetCurrentThreadName("ucm_posix_hot");
    if (nameStatus.Failure()) {
        UC_WARN("Failed({}) to set UCM posix hotness worker name.", nameStatus);
    }
    std::deque<Detail::BlockId> consumeQueue;
    constexpr size_t kSpinLimit = 16;
    size_t spinCount = 0;
    auto lastReport = std::chrono::steady_clock::time_point{};
    while (!stop_.load()) {
        const auto dropped = droppedBlocks_.exchange(0, std::memory_order_relaxed);
        if (dropped > 0) {
            UC_WARN("Dropped {} hotness touch(es) because the utime queue is full.", dropped);
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - lastReport >= kReportInterval) {
            ReportGauges();
            lastReport = now;
        }
        {
            std::lock_guard<std::mutex> lock(queueMtx_);
            consumeQueue.swap(produceQueue_);
        }
        bool busy = !consumeQueue.empty();
        if (UsesBackendQueues()) {
            if (busy){ Enqueue(consumeQueue); }
            DropUnhealthy();
            busy = PushBatches() || busy;
        } else if (busy) {
            Dispatch(consumeQueue);
        }
        if (busy) {
            spinCount = 0;
            continue;
        }
        if (++spinCount < kSpinLimit) {
            std::this_thread::yield();
        } else {
            std::this_thread::sleep_for(std::chrono::microseconds(100));
            spinCount = 0;
        }
    }
}

// Groups the blocks by backend so a hung backend only holds up its own batch.
void HotnessTracker::Dispatch(std::deque<Detail::BlockId>& blocks)
{
    std::vector<Batch> batches(backendMgr_->BackendCount());
    size_t noBackend = 0;
    for (const auto& block : blocks) {
        std::vector<std::string> attempted;
        auto attempt = backendMgr_->SelectNextBackend(block, attempted);
        if (attempt) {
            auto& batch = batches[attempt.Value().index];
            batch.attempt = attempt.Value();
            batch.blocks.push_back(block);
        } else {
            ++noBackend;
        }
    }
    blocks.clear();
    size_t deduped = 0;
    for (size_t index = 0; index < batches.size(); ++index) {
        auto& batch = batches[index];
        if (mode_ == HotnessDedupMode::InflightSet) { deduped += SkipInFlight(index, batch); }
        if (batch.blocks.empty()) { continue; }
        toTouchBlocks_.fetch_add(batch.blocks.size(), std::memory_order_relaxed);
        utimeSrv_.Push(std::move(batch));
    }
    Settle(noBackend, deduped);
}

// A block already in an unfinished batch is skipped. If that batch has not reached the block yet,
// its utime still lands after this touch; if it has, the block's mtime lags by at most one batch.
size_t HotnessTracker::SkipInFlight(size_t index, Batch& batch)
{
    const auto before = batch.blocks.size();
    auto& inFlight = inFlight_[index];
    std::lock_guard<std::mutex> lock(inFlight.mtx);
    auto kept = batch.blocks.begin();
    for (auto& block : batch.blocks) {
        if (inFlight.blocks.insert(block).second) { *kept++ = std::move(block); }
    }
    batch.blocks.erase(kept, batch.blocks.end());
    return before - batch.blocks.size();
}

bool HotnessTracker::UsesBackendQueues() const
{
    return mode_ == HotnessDedupMode::DispatchSet || mode_ == HotnessDedupMode::DispatchUnordered;
}

// Routes each block to its backend queue. A block already waiting there is merged into it: the
// waiting utime runs later than this touch, so the touch adds nothing. insert fails only for a
// block that is already in members, so a block that is not waiting is always queued.
void HotnessTracker::Enqueue(std::deque<Detail::BlockId>& blocks)
{
    size_t noBackend = 0;
    size_t deduped = 0;
    size_t added = 0;
    for (const auto& block : blocks) {
        std::vector<std::string> attempted;
        auto attempt = backendMgr_->SelectNextBackend(block, attempted);
        if (!attempt) {
            ++noBackend;
            continue;
        }
        auto& queue = backendQueues_[attempt.Value().index];
        queue.attempt = attempt.Value();
        if (queue.members.insert(block).second) {
            if (mode_ == HotnessDedupMode::DispatchSet) { queue.order.push_back(block); }
            ++added;
        } else {
            ++deduped;
        }
    }
    blocks.clear();
    toTouchBlocks_.fetch_add(added, std::memory_order_relaxed);
    Settle(noBackend, deduped);
}

// Hands each backend the next batch from its queue, but only while fewer than
// kMaxWaitingBatches of its batches wait for a worker. The rest stays in the queue, where later
// repeats are still merged. Returns whether any batch was pushed.
bool HotnessTracker::PushBatches()
{
    bool pushed = false;
    for (size_t index = 0; index < backendQueues_.size(); ++index) {
        auto& queue = backendQueues_[index];
        if (queue.members.empty()) { continue; }
        if (waitingBatches_[index].load(std::memory_order_acquire) >= kMaxWaitingBatches) {
            continue;
        }
        Batch batch;
        batch.attempt = queue.attempt;
        TakeBlocks(queue, std::min(kBatchBlocks, queue.members.size()), batch.blocks);
        waitingBatches_[index].fetch_add(1, std::memory_order_release);
        utimeSrv_.Push(std::move(batch));
        pushed = true;
    }
    return pushed;
}

void HotnessTracker::TakeBlocks(BackendQueue& queue, size_t n, std::vector<Detail::BlockId>& out)
{
    out.reserve(n);
    if (mode_ == HotnessDedupMode::DispatchSet) {
        for (size_t i = 0; i < n; ++i) {
            queue.members.erase(queue.order.front());
            out.push_back(std::move(queue.order.front()));
            queue.order.pop_front();
        }
        return;
    }
    // dispatch_unordered: whichever blocks the set yields first.
    auto it = queue.members.begin();
    for (size_t i = 0; i < n; ++i) {
        out.push_back(*it);
        it = queue.members.erase(it);
    }
}

// A backend that turned unhealthy may not come back soon, and its queue would sit there holding
// the backlog. Hotness is best effort, so those blocks are dropped.
void HotnessTracker::DropUnhealthy()
{
    for (size_t index = 0; index < backendQueues_.size(); ++index) {
        auto& queue = backendQueues_[index];
        if (queue.members.empty() || backendMgr_->Healthy(index)) { continue; }
        const auto n = queue.members.size();
        queue.order.clear();
        queue.members.clear();
        toTouchBlocks_.fetch_sub(n, std::memory_order_relaxed);
        pendingBlocks_.fetch_sub(n, std::memory_order_relaxed);
        UC_WARN("Dropped {} hotness touch(es) because backend({}:{}) is unhealthy.", n, index,
                backendMgr_->Backends()[index]);
    }
}

void HotnessTracker::Settle(size_t noBackend, size_t deduped)
{
    if (noBackend + deduped > 0) {
        pendingBlocks_.fetch_sub(noBackend + deduped, std::memory_order_relaxed);
    }
    if (deduped > 0) {
        UC::Metrics::UpdateStats(NAME_TO_METRIC_ID("posix_hotness_deduped_blocks_total"),
                                 static_cast<double>(deduped));
    }
    if (noBackend > 0) {
        UC_WARN("Skipped {} hotness touch(es) because no backend is available.", noBackend);
    }
}

// Reports the gauges summed over every tracker in the process. The backlog is what no worker has
// started on yet: pending blocks minus the ones in running batches.
void HotnessTracker::ReportGauges()
{
    size_t backlog = 0;
    size_t toTouch = 0;
    {
        auto& r = TheRegistry();
        std::lock_guard<std::mutex> lock(r.mtx);
        for (const auto* t : r.trackers) {
            const auto pending = t->pendingBlocks_.load(std::memory_order_relaxed);
            const auto running = t->runningBlocks_.load(std::memory_order_relaxed);
            // The two loads are not one snapshot, so running may briefly exceed pending.
            backlog += pending > running ? pending - running : 0;
            toTouch += t->toTouchBlocks_.load(std::memory_order_relaxed);
        }
    }
    UC::Metrics::UpdateStats(NAME_TO_METRIC_ID("posix_hotness_backlog_blocks"),
                             static_cast<double>(backlog));
    UC::Metrics::UpdateStats(NAME_TO_METRIC_ID("posix_hotness_to_touch_blocks"),
                             static_cast<double>(toTouch));
    // Adds nothing, but keeps the counter exported as 0 when the mode never dedups, so a
    // dashboard can tell "no dedup" from "no data".
    UC::Metrics::UpdateStats(NAME_TO_METRIC_ID("posix_hotness_deduped_blocks_total"), 0.0);
}

// Touches every block on the batch's backend. A failed touch is not retried on another backend,
// since hotness is best effort.
void HotnessTracker::TouchBatch(const Batch& batch)
{
    const auto index = batch.attempt.index;
    if (UsesBackendQueues()) {
        // Released as soon as a worker owns the batch, so a worker that later hangs and gets
        // detached by the pool does not keep its backend from getting the next batch.
        waitingBatches_[index].fetch_sub(1, std::memory_order_release);
    }
    runningBlocks_.fetch_add(batch.blocks.size(), std::memory_order_relaxed);
    const auto& backend = backendMgr_->Backends()[index];
    for (const auto& block : batch.blocks) {
        const auto path = layout_->ArchivedFilePath(backend, block);
        utime(path.c_str(), nullptr);
    }
    if (mode_ == HotnessDedupMode::InflightSet) {
        // The blocks leave the in-flight set only now, with one lock for the whole batch. A touch
        // that arrives after a block's utime but before the batch ends is dropped, so the block's
        // mtime can lag by up to one batch. A worker the pool detached keeps its blocks in the
        // set until it really returns.
        auto& inFlight = inFlight_[index];
        std::lock_guard<std::mutex> lock(inFlight.mtx);
        for (const auto& block : batch.blocks) { inFlight.blocks.erase(block); }
    }
    toTouchBlocks_.fetch_sub(batch.blocks.size(), std::memory_order_relaxed);
    pendingBlocks_.fetch_sub(batch.blocks.size(), std::memory_order_relaxed);
    runningBlocks_.fetch_sub(batch.blocks.size(), std::memory_order_relaxed);
    UC::Metrics::UpdateStats(NAME_TO_METRIC_ID("posix_hotness_touched_blocks_total"),
                             static_cast<double>(batch.blocks.size()));
}

}  // namespace UC::PosixStore
