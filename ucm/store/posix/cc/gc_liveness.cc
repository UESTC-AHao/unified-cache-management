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
#include "gc_liveness.h"
#include <fmt/format.h>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstring>
#include <dirent.h>
#include <random>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>
#include "logger/logger.h"
#include "posix_file.h"
#include "thread/cpu_affinity.h"

namespace UC::PosixStore {
namespace GcClock {
Status Touch(const std::string& path, time_t& stamp, bool create)
{
    if (utime(path.c_str(), nullptr) != 0) {
        auto eno = errno;
        if (eno != ENOENT) { return Status::OsApiError(std::to_string(eno)); }
        if (!create) { return Status::NotFound(); }
        PosixFile file{path};
        auto s = file.Open(PosixFile::OpenFlag::CREATE | PosixFile::OpenFlag::WRITE_ONLY);
        if (s.Failure()) { return s; }
        file.Close();
        if (utime(path.c_str(), nullptr) != 0) { return Status::OsApiError(std::to_string(errno)); }
    }
    struct stat st{};
    if (stat(path.c_str(), &st) != 0) { return Status::OsApiError(std::to_string(errno)); }
    stamp = st.st_mtime;
    return Status::OK();
}

std::string LocalHostName()
{
    char buffer[HOST_NAME_MAX + 1] = {};
    if (gethostname(buffer, sizeof(buffer) - 1) != 0) { return "unknown"; }
    std::string name{buffer};
    for (auto& c : name) {
        if (c == '/' || c == '.') { c = '_'; }
    }
    return name.empty() ? "unknown" : name;
}

uint32_t Nonce()
{
    std::random_device rd;
    return std::uniform_int_distribution<uint32_t>{}(rd);
}
}  // namespace GcClock

Expected<std::vector<GcMemberInfo>> ScanMembers(const std::string& dir, const std::string& prefix,
                                                const std::string& checkTimePath)
{
    std::vector<GcMemberInfo> members;
    DIR* handle = opendir(dir.c_str());
    if (!handle) {
        auto eno = errno;
        if (eno == ENOENT) { return members; }
        auto s = Status::OsApiError(std::to_string(eno));
        UC_WARN("Failed({}) to open GC member dir({}).", s, dir);
        return s;
    }

    std::vector<std::string> names;
    struct dirent* entry = nullptr;
    while ((entry = readdir(handle)) != nullptr) {
        if (strncmp(entry->d_name, prefix.c_str(), prefix.size()) == 0) {
            names.emplace_back(entry->d_name);
        }
    }
    closedir(handle);
    if (names.empty()) { return members; }

    time_t now = 0;
    auto s = GcClock::Touch(checkTimePath, now, true);
    if (s.Failure()) {
        UC_WARN("Failed({}) to stamp GC check time({}).", s, checkTimePath);
        return s;
    }

    members.reserve(names.size());
    for (const auto& name : names) {
        struct stat st{};
        if (stat((dir + "/" + name).c_str(), &st) != 0) { continue; }
        GcMemberInfo info;
        info.name = name;
        info.lag = now > st.st_mtime ? static_cast<size_t>(now - st.st_mtime) : 0;
        members.push_back(std::move(info));
    }
    return members;
}

GcHeartbeat::~GcHeartbeat() { Stop(); }

void GcHeartbeat::Setup(std::string path, size_t intervalSec, size_t opTimeoutSec,
                        std::string threadName, TouchFn touch)
{
    path_ = std::move(path);
    threadName_ = std::move(threadName);
    intervalSec_ = intervalSec == 0 ? 1 : intervalSec;
    opTimeoutSec_ = opTimeoutSec == 0 ? 1 : opTimeoutSec;
    touch_ = touch ? std::move(touch) : [](const std::string& p) {
        time_t ignored = 0;
        return GcClock::Touch(p, ignored, false);
    };
}

Status GcHeartbeat::Start()
{
    {
        std::lock_guard<std::mutex> lock(mtx_);
        stop_ = false;
    }
    stopFlag_.store(false);
    lost_.store(false, std::memory_order_release);
    try {
        worker_ = std::thread(&GcHeartbeat::Loop, this);
    } catch (const std::exception& e) {
        UC_ERROR("Failed({}) to start GC heartbeat thread.", e.what());
        return Status::OutOfMemory();
    }
    return Status::OK();
}

void GcHeartbeat::RequestStop()
{
    stopFlag_.store(true);
    std::shared_ptr<Call> pending;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        stop_ = true;
        pending = pending_;
    }
    cv_.notify_all();
    if (pending) {
        { std::lock_guard<std::mutex> lock(pending->mtx); }
        pending->cv.notify_all();
    }
}

void GcHeartbeat::Stop()
{
    RequestStop();
    if (worker_.joinable()) { worker_.join(); }
}

GcHeartbeat::Outcome GcHeartbeat::Refresh(std::string& why)
{
    if (inflight_) {
        std::lock_guard<std::mutex> lock(inflight_->mtx);
        if (!inflight_->done) {
            why = "the previous refresh is still blocked on the backend";
            return Outcome::Failed;
        }
    }
    inflight_.reset();

    auto call = std::make_shared<Call>();
    try {
        std::thread([call, touch = touch_, path = path_] {
            Status s = Status::OK();
            try {
                s = touch(path);
            } catch (const std::exception& e) {
                s = Status::Error(std::string{"heartbeat touch threw: "} + e.what());
            } catch (...) {
                s = Status::Error("heartbeat touch threw an unknown exception");
            }
            std::lock_guard<std::mutex> lock(call->mtx);
            call->status = std::move(s);
            call->done = true;
            call->cv.notify_all();
        }).detach();
    } catch (const std::exception& e) {
        why = std::string{"cannot start a refresh thread: "} + e.what();
        return Outcome::Failed;
    }

    {
        std::lock_guard<std::mutex> lock(mtx_);
        pending_ = call;
    }
    std::unique_lock<std::mutex> lock(call->mtx);
    call->cv.wait_for(lock, std::chrono::seconds(opTimeoutSec_),
                      [&] { return call->done || stopFlag_.load(); });
    const bool done = call->done;
    const auto status = call->status;
    lock.unlock();
    {
        std::lock_guard<std::mutex> guard(mtx_);
        pending_.reset();
    }

    if (!done) {
        if (!stopFlag_.load()) {
            why = fmt::format("the refresh did not finish within {}s", opTimeoutSec_);
        }
        inflight_ = std::move(call);
        return Outcome::Failed;
    }
    if (status == Status::NotFound()) { return Outcome::Gone; }
    if (status.Failure()) {
        why = status.ToString();
        return Outcome::Failed;
    }
    return Outcome::Ok;
}

void GcHeartbeat::Loop()
{
    if (!threadName_.empty()) {
        auto nameStatus = CpuAffinity::SetCurrentThreadName(threadName_.c_str());
        if (nameStatus.Failure()) {
            UC_WARN("Failed({}) to set GC heartbeat thread name({}).", nameStatus, threadName_);
        }
    }
    constexpr size_t kLogEvery = 10;
    std::unique_lock<std::mutex> lock(mtx_);
    const auto interval = std::chrono::seconds(intervalSec_);
    while (!cv_.wait_for(lock, interval, [this] { return stop_; })) {
        lock.unlock();
        std::string why;
        const auto outcome = Refresh(why);
        const auto now = std::chrono::steady_clock::now();
        if (outcome == Outcome::Gone) {
            if (!stopFlag_.load()) {
                lost_.store(true, std::memory_order_release);
                UC_ERROR("GC heartbeat({}) is gone: the claim was released or taken over. "
                         "Heartbeat stopped.",
                         path_);
            }
            return;
        }
        if (outcome == Outcome::Ok) {
            if (failures_ > 0) {
                UC_INFO("GC heartbeat({}) recovered after {} failed refresh(es).", path_, failures_);
            }
            failures_ = 0;
            lastOk_ = now;
        } else if (!stopFlag_.load()) {
            if (failures_++ % kLogEvery == 0) {
                const auto quiet = std::chrono::duration_cast<std::chrono::seconds>(now - lastOk_);
                UC_WARN("Failed to refresh GC heartbeat({}): {}. Last success {}s ago; the claim "
                        "expires if this lasts past the stale threshold.",
                        path_, why, quiet.count());
            }
        }
        lock.lock();
    }
}
}  // namespace UC::PosixStore
