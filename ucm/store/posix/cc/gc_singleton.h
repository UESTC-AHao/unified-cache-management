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
#ifndef UNIFIEDCACHE_POSIX_STORE_CC_GC_SINGLETON_H
#define UNIFIEDCACHE_POSIX_STORE_CC_GC_SINGLETON_H

#include <atomic>
#include <string>
#include <vector>
#include "backend_manager.h"
#include "gc_liveness.h"
#include "status/status.h"

namespace UC::PosixStore {

// Admits exactly one GC service per backend directory.
//
// Reshaped from GcConfigGuard, which kept the same membership bookkeeping but used it to
// enforce that every instance sharing a backend had an identical GC config. That agreement gate
// is what made tuning so painful (change one threshold, stop every instance on the backend,
// restart them all), so it is gone -- and with in-instance GC removed entirely, so is
// GcConfigGuard itself; the bookkeeping underneath it is what we actually wanted.
//
// Mechanism, and why each piece is the way it is:
//
//  - A mkdir'd gate directory serializes the check-then-register window. mkdir is atomic and
//    exclusive even on NFS, unlike flock, whose guarantees degrade to host-local under some
//    mount options -- which rules flock out, since the common deployment is a shared remote
//    filesystem spanning machines.
//  - Liveness is a heartbeat file per member, refreshed in the background. Staleness is judged
//    against a timestamp the server produces (GcClock::Touch stamps a file and reads its mtime
//    back), so a client clock skewed against the server cannot make a live owner look dead or
//    a dead one look live.
//  - A member that dies takes no action: its heartbeat simply stops, the registration expires
//    after staleThresholdSec, and the next process to start sweeps it away. This is what makes
//    SIGKILL, OOM and power loss recoverable with no operator cleanup -- the property a plain
//    lock file cannot offer, because a lock file has no way to expire on its own.
class GcSingleton {
public:
    GcSingleton() = default;
    GcSingleton(const GcSingleton&) = delete;
    GcSingleton& operator=(const GcSingleton&) = delete;
    ~GcSingleton();

    // Claims this backend, or fails when another GC service holds it.
    //
    // `backend` is the root to guard; for a daemon watching several targets under one root, it
    // is that root, so one process takes one claim. It must end with '/'.
    //
    // Returns InvalidParam when a live member is already registered, with a message naming the
    // holder and how long until a dead holder's claim expires. Both are what an operator needs:
    // the holder to find the other process, the expiry to know whether waiting will help.
    Status Setup(const BackendManager* backendMgr, const std::string& backend,
                 size_t heartbeatIntervalSec, size_t staleThresholdSec);

    // Drops this claim so another GC service can start immediately. Safe to call more than
    // once, and safe to call from a signal-driven shutdown path: it stops the heartbeat thread
    // and unlinks one file.
    void Release();

    const std::string& Identity() const { return identity_; }

private:
    Status Claim();
    Status AcquireGate();
    void ReleaseGate();
    // Live members other than this one, cleaning up any whose heartbeat has expired.
    Expected<std::vector<std::string>> LiveMembers() const;
    Status RegisterMember();
    void UnregisterMember() const;

    const BackendManager* backendMgr_{nullptr};
    std::string backend_;
    std::string gateDir_;
    std::string membersDir_;
    std::string checkTimePath_;
    std::string identity_;
    std::string memberPath_;
    size_t heartbeatIntervalSec_{0};
    size_t staleThresholdSec_{0};
    bool gateHeld_{false};
    std::atomic<bool> registered_{false};
    GcHeartbeat heartbeat_;
};

}  // namespace UC::PosixStore

#endif
