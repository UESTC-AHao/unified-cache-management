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
#ifndef UNIFIEDCACHE_POSIX_STORE_CC_GCD_GC_LAUNCH_CONFIG_H
#define UNIFIEDCACHE_POSIX_STORE_CC_GCD_GC_LAUNCH_CONFIG_H

#include <cstddef>
#include <string>
#include "global_config.h"
#include "status/status.h"

namespace UC::PosixStore::Gcd {
struct GcLaunchConfig {
    std::string backend;
    size_t capacityGb{0};

    double triggerThresholdRatio{0.7};
    size_t checkIntervalSec{30};
    double recyclePercent{0.1};
    bool preciseMode{true};
    double candidateExtraPercent{0.1};
    size_t concurrency{16};
    size_t maxRecycleCountPerShard{50000};
    double shardSampleRatio{0.1};
    size_t taskTimeoutMs{300000};

    size_t blockSize{0};
    bool blockSizeSet{false};
    size_t dataDirShardBytes{0};
    bool dataDirShardBytesSet{false};

    bool ioDirect{false};
    std::string logDir{"./log"};
    size_t logMaxFiles{3};
    size_t logMaxSizeMb{64};
    std::string metricsHost{"0.0.0.0"};
    size_t metricsPort{9479};

    bool helpRequested{false};
    bool versionRequested{false};

    size_t HeartbeatIntervalSec() const;
    size_t StaleThresholdSec() const;

    Config ToStoreConfig(const std::string& targetBackend, size_t targetCapacityGb,
                         size_t targetBlockSize, size_t targetShardBytes) const;
};

Status ParseCommandLine(int argc, char** argv, GcLaunchConfig& config);

std::string BuildUsage(const char* program);

std::string BuildVersion();
}

#endif
