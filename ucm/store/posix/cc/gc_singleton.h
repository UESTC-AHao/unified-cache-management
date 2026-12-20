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
#include "gc_liveness.h"
#include "status/status.h"

namespace UC::PosixStore {
class GcSingleton {
public:
    GcSingleton() = default;
    GcSingleton(const GcSingleton&) = delete;
    GcSingleton& operator=(const GcSingleton&) = delete;
    ~GcSingleton();

    Status Setup(const std::string& backend, size_t heartbeatIntervalSec,
                 size_t staleThresholdSec);

    static size_t RefreshTimeoutSec(size_t staleThresholdSec);

    void Release();

    const std::string& Identity() const { return identity_; }

    bool Lost() const { return heartbeat_.Lost(); }

private:
    Status Claim();
    Status AcquireGate();
    void ReleaseGate();
    Expected<std::vector<std::string>> LiveMembers() const;
    Status RegisterMember();
    void UnregisterMember() const;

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
}

#endif
