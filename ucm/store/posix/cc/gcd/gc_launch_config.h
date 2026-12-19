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

// Everything ucm-gc takes from its command line.
//
// Defaults mirror the in-instance GC's Config field for field, so moving a deployment to the
// daemon without passing any tuning flag reproduces the behaviour it had before.
struct GcLaunchConfig {
    // Required.
    std::string backend;
    size_t capacityGb{0};

    // Reclaim policy.
    double triggerThresholdRatio{0.7};
    size_t checkIntervalSec{30};
    double recyclePercent{0.1};
    bool preciseMode{true};
    double candidateExtraPercent{0.1};
    size_t concurrency{16};
    size_t maxRecycleCountPerShard{50000};
    double shardSampleRatio{0.1};
    size_t taskTimeoutMs{300000};

    // Layout overrides. Zero/absent means "take it from .ucm_gc.meta", which is the normal
    // path; these exist for recovery when the metadata is lost or wrong.
    size_t blockSize{0};
    bool blockSizeSet{false};
    size_t dataDirShardBytes{0};
    bool dataDirShardBytesSet{false};

    // Runtime.
    //
    // ioDirect defaults to false, unlike the store's own default of true: the daemon performs
    // no data I/O, so O_DIRECT only affects the startup health probe, where requiring it would
    // turn an unsupported filesystem into a startup failure for no benefit.
    bool ioDirect{false};
    std::string logDir{"./log"};
    size_t logMaxFiles{3};
    size_t logMaxSizeMb{64};

    // Set when --help or --version was given; the caller prints and exits successfully.
    bool helpRequested{false};
    bool versionRequested{false};

    // Derived from checkIntervalSec rather than exposed as flags. They are fully determined by
    // the check interval, so letting an operator set them independently would only create ways
    // to misconfigure liveness (a heartbeat slower than the expiry evicts a running daemon).
    size_t HeartbeatIntervalSec() const;
    size_t StaleThresholdSec() const;

    // Translates into the store's Config for one GC target. `blockSize` and `shardBytes` come
    // from that target's metadata, or from the overrides above; `capacityGb` is this target's
    // share after splitting the budget across discovered targets.
    Config ToStoreConfig(const std::string& targetBackend, size_t targetCapacityGb,
                         size_t targetBlockSize, size_t targetShardBytes) const;
};

// Parses argv into `config`, fully validating as it goes: an unknown flag, a repeated flag, a
// malformed value or an out-of-range one all fail here rather than surfacing as odd behaviour
// once GC is running. The returned Status carries a message naming the offending option.
Status ParseCommandLine(int argc, char** argv, GcLaunchConfig& config);

std::string BuildUsage(const char* program);

std::string BuildVersion();

}  // namespace UC::PosixStore::Gcd

#endif
