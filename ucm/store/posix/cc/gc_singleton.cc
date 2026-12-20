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
#include "gc_singleton.h"
#include <algorithm>
#include <fmt/ranges.h>
#include <sys/stat.h>
#include <unistd.h>
#include "logger/logger.h"
#include "posix_file.h"

namespace UC::PosixStore {
namespace {
constexpr const char* kGateDirName = ".ucm_gc.gate";
constexpr const char* kMembersDirName = ".ucm_gc.owner";
constexpr const char* kCheckTimeName = ".ucm_gc.checktime";
constexpr const char* kMemberPrefix = "own.";
constexpr size_t kGateRetries = 60;
constexpr size_t kGateRetryDelayMs = 100;
}

GcSingleton::~GcSingleton() { Release(); }

Status GcSingleton::AcquireGate()
{
    PosixFile dir{gateDir_};
    for (size_t attempt = 0; attempt < kGateRetries; attempt++) {
        auto s = dir.MkDir();
        if (s.Success()) {
            gateHeld_ = true;
            return Status::OK();
        }
        if (s != Status::DuplicateKey()) { return s; }

        struct stat st{};
        if (stat(gateDir_.c_str(), &st) == 0) {
            time_t now = 0;
            auto ts = GcClock::Touch(checkTimePath_, now, true);
            if (ts.Success() && now > st.st_mtime &&
                static_cast<size_t>(now - st.st_mtime) >= staleThresholdSec_) {
                UC_WARN("GC gate({}) looks abandoned for {}s; removing it.", gateDir_,
                        static_cast<size_t>(now - st.st_mtime));
                PosixFile{gateDir_}.RmDir();
                continue;
            }
        }
        usleep(kGateRetryDelayMs * 1000);
    }
    return Status::Timeout();
}

void GcSingleton::ReleaseGate()
{
    if (!gateHeld_) { return; }
    gateHeld_ = false;
    auto s = PosixFile{gateDir_}.RmDir();
    if (s.Failure()) { UC_WARN("Failed({}) to release GC gate({}).", s, gateDir_); }
}

Expected<std::vector<std::string>> GcSingleton::LiveMembers() const
{
    auto scan = ScanMembers(membersDir_, kMemberPrefix, checkTimePath_);
    if (!scan) { return scan.Error(); }

    std::vector<std::string> live;
    for (const auto& member : scan.Value()) {
        if (member.name == identity_) { continue; }
        if (member.lag < staleThresholdSec_) {
            live.emplace_back(member.name);
            continue;
        }
        UC_WARN("GC member({}) has not refreshed for {}s; treating it as dead.", member.name,
                member.lag);
        PosixFile{membersDir_ + "/" + member.name}.Remove();
    }
    return live;
}

Status GcSingleton::RegisterMember()
{
    PosixFile dir{membersDir_};
    auto s = dir.MkDir();
    if (s == Status::DuplicateKey()) { s = Status::OK(); }
    if (s.Failure()) { return s; }

    time_t ignored = 0;
    s = GcClock::Touch(memberPath_, ignored, true);
    if (s.Failure()) { return s; }
    registered_.store(true);
    return Status::OK();
}

void GcSingleton::UnregisterMember() const { PosixFile{memberPath_}.Remove(); }

Status GcSingleton::Claim()
{
    auto live = LiveMembers();
    if (!live) { return live.Error(); }
    if (!live.Value().empty()) {
        return Status::InvalidParam(
            "another ucm-gc already owns backend({}); holder(s): {}. Only one GC service is "
            "allowed per directory. If that process was killed, its claim expires within {}s "
            "and a retry after that will succeed",
            backend_, fmt::join(live.Value(), ", "), staleThresholdSec_);
    }
    return RegisterMember();
}

size_t GcSingleton::RefreshTimeoutSec(size_t staleThresholdSec)
{
    return std::max<size_t>(1, staleThresholdSec / 6);
}

Status GcSingleton::Setup(const std::string& backend, size_t heartbeatIntervalSec,
                          size_t staleThresholdSec)
{
    if (backend.empty()) { return Status::InvalidParam("empty backend path"); }
    if (staleThresholdSec == 0) { return Status::InvalidParam("stale threshold must be positive"); }
    backend_ = backend.back() == '/' ? backend : backend + '/';
    gateDir_ = backend_ + kGateDirName;
    membersDir_ = backend_ + kMembersDirName;
    checkTimePath_ = backend_ + kCheckTimeName;
    identity_ = fmt::format("{}{}.{}.{:08x}", kMemberPrefix, GcClock::LocalHostName(),
                            static_cast<long>(getpid()), GcClock::Nonce());
    memberPath_ = membersDir_ + "/" + identity_;
    heartbeatIntervalSec_ = heartbeatIntervalSec == 0 ? 1 : heartbeatIntervalSec;
    staleThresholdSec_ = staleThresholdSec;

    auto s = AcquireGate();
    if (s.Failure()) {
        UC_ERROR("Failed({}) to acquire GC gate({}).", s, gateDir_);
        return s;
    }
    s = Claim();
    ReleaseGate();
    if (s.Failure()) { return s; }

    heartbeat_.Setup(memberPath_, heartbeatIntervalSec_, RefreshTimeoutSec(staleThresholdSec_),
                     "ucm_posix_gcown");
    s = heartbeat_.Start();
    if (s.Failure()) {
        if (registered_.exchange(false)) { UnregisterMember(); }
        return s;
    }
    UC_INFO("Claimed backend({}) for GC as {}; heartbeat every {}s, claim expires after {}s.",
            backend_, identity_, heartbeatIntervalSec_, staleThresholdSec_);
    return Status::OK();
}

void GcSingleton::Release()
{
    heartbeat_.Stop();
    if (registered_.exchange(false)) {
        UnregisterMember();
        if (!heartbeat_.Lost()) {
            UC_INFO("Released the GC claim on backend({}) held as {}.", backend_, identity_);
        }
    }
    ReleaseGate();
}
}
