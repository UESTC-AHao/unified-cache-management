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
#include <fmt/ranges.h>
#include <sys/stat.h>
#include <unistd.h>
#include "logger/logger.h"
#include "posix_file.h"

namespace UC::PosixStore {

namespace {

// These names deliberately do not collide with any bookkeeping a store instance writes: a
// daemon sharing its namespace with instance-side registrations would refuse to start because
// an instance had registered, reported as "another ucm-gc owns this". (The removed in-instance
// guard used ".ucm_gc.members" with an "mb." prefix; directories from that era are simply inert.)
constexpr const char* kGateDirName = ".ucm_gc.gate";
constexpr const char* kMembersDirName = ".ucm_gc.owner";
constexpr const char* kCheckTimeName = ".ucm_gc.checktime";
constexpr const char* kMemberPrefix = "own.";
constexpr size_t kGateRetries = 60;
constexpr size_t kGateRetryDelayMs = 100;

}  // namespace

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

        // Someone holds the gate. It is only held across a directory scan and one file
        // creation, so a gate older than the stale threshold belongs to a process that died
        // inside that window; reclaim it rather than blocking every future start.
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
        // Our own registration, if any, is not competition.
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
        // Name the holders and the expiry: the first tells the operator which process or host
        // to look at, the second whether retrying later can succeed on its own.
        return Status::InvalidParam(
            "another ucm-gc already owns backend({}); holder(s): {}. Only one GC service is "
            "allowed per directory. If that process was killed, its claim expires within {}s "
            "and a retry after that will succeed",
            backend_, fmt::join(live.Value(), ", "), staleThresholdSec_);
    }
    return RegisterMember();
}

Status GcSingleton::Setup(const BackendManager* backendMgr, const std::string& backend,
                          size_t heartbeatIntervalSec, size_t staleThresholdSec)
{
    if (backendMgr == nullptr) { return Status::InvalidParam("no backend manager"); }
    if (backend.empty()) { return Status::InvalidParam("empty backend path"); }
    if (staleThresholdSec == 0) { return Status::InvalidParam("stale threshold must be positive"); }
    backendMgr_ = backendMgr;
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

    // Recreate on missing: nothing takes this claim away while we hold it, so a heartbeat file
    // that disappears (an operator clearing state, a backend remount) should be restored rather
    // than treated as eviction. The old lease used Stop here because a peer could seize the
    // lock; with one service per directory there is no peer to yield to.
    // The claim lives at a fixed path under the guarded root, so the heartbeat must refresh
    // exactly that path and ignore the backend it is handed. Deriving the path from the handed
    // backend would be wrong for a daemon guarding a root while its BackendManagers sit in
    // subdirectories: it would refresh a path inside a subdirectory and let the real claim
    // expire.
    //
    // Going through the heartbeat (rather than touching the file here) keeps the refresh under
    // RunGcOp's time limit, so a hung backend cannot wedge the heartbeat thread and get a live
    // owner declared dead.
    heartbeat_.Setup(
        backendMgr_, [path = memberPath_](const std::string&) { return path; },
        heartbeatIntervalSec_, GcHeartbeat::OnMissing::Recreate, "ucm_posix_gcown");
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
        UC_INFO("Released the GC claim on backend({}) held as {}.", backend_, identity_);
    }
    ReleaseGate();
}

}  // namespace UC::PosixStore
