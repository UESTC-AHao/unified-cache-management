/**
 * MIT License
 *
 * Copyright (c) 2026 Huawei Technologies Co., Ltd. All rights reserved.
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
#ifndef UNIFIEDCACHE_POSIX_STORE_CC_GCD_GC_METRICS_SERVER_H
#define UNIFIEDCACHE_POSIX_STORE_CC_GCD_GC_METRICS_SERVER_H

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
#include <vector>
#include "shard_gc.h"
#include "status/status.h"

namespace UC::PosixStore::Gcd {
struct GcTargetSample {
    std::string backend;
    uint64_t blockSize{0};
    GcStats stats;
};

struct GcProcessSample {
    std::string root;
    std::string identity;
    double startTimeSeconds{0.0};
    std::vector<GcTargetSample> targets;
};

std::string RenderPrometheus(const GcProcessSample& sample);

class GcMetricsServer {
public:
    using Collect = std::function<GcProcessSample()>;

    GcMetricsServer() = default;
    GcMetricsServer(const GcMetricsServer&) = delete;
    GcMetricsServer& operator=(const GcMetricsServer&) = delete;
    ~GcMetricsServer();

    Status Start(const std::string& host, uint16_t port, Collect collect);
    void Stop() noexcept;
    uint16_t BoundPort() const { return boundPort_; }

private:
    void Run() noexcept;
    void HandleClient(int clientSocket) noexcept;

    Collect collect_;
    std::atomic_bool stopping_{true};
    int listenSocket_{-1};
    uint16_t boundPort_{0};
    std::thread worker_;
};
}

#endif
