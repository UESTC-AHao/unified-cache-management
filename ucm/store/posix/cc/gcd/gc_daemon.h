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
#ifndef UNIFIEDCACHE_POSIX_STORE_CC_GCD_GC_DAEMON_H
#define UNIFIEDCACHE_POSIX_STORE_CC_GCD_GC_DAEMON_H

#include <atomic>
#include <memory>
#include <string>
#include <vector>
#include "backend_manager.h"
#include "gc_launch_config.h"
#include "gc_meta.h"
#include "gc_singleton.h"
#include "shard_gc.h"
#include "space_layout.h"
#include "status/status.h"

namespace UC::PosixStore::Gcd {

// One directory the daemon reclaims from, with the components that serve it.
//
// Each target owns its layout, backend manager and collector because targets differ in the
// values that drive reclaim: block size comes from each target's own metadata and the capacity
// budget is split between them. A single BackendManager spanning several directories could not
// express that, which is also why --backend takes one root rather than a list.
struct GcTarget {
    std::string backend;
    GcMeta meta;
    size_t capacityGb{0};
    std::unique_ptr<SpaceLayout> layout;
    std::unique_ptr<BackendManager> backendMgr;
    std::unique_ptr<ShardGarbageCollector> collector;
};

class GcDaemon {
public:
    int Run(int argc, char** argv);

    // Finds the directories to reclaim from under `root`.
    //
    // A root holding .ucm_gc.meta is itself the only target. Otherwise its immediate
    // subdirectories are scanned and every one holding the metadata becomes a target, which is
    // how a single --backend covers the layouts that place each store in a subdirectory of the
    // configured path: FA/WA splits into fawa_fa and fawa_wa, pipeline-parallel stages into
    // pp_<rank>_l<start>-<count>.
    //
    // Discovery keys on the metadata file rather than on directory names: the naming schemes
    // differ per layout and new ones get added, while "a worker published layout facts here"
    // is what actually makes a directory reclaimable. Returns NotFound when nothing matches.
    static Expected<std::vector<std::string>> DiscoverTargets(const std::string& root);

private:
    Status SetupTargets();
    Status SetupLogger() const;
    Status SetupSignals();
    void WaitForShutdown() const;
    void Shutdown();
    static void HandleSignal(int signum);

    GcLaunchConfig config_;
    std::vector<GcTarget> targets_;
    GcSingleton singleton_;
    static std::atomic<bool> shutdownRequested_;
};

}  // namespace UC::PosixStore::Gcd

#endif
