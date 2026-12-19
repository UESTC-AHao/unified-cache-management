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
#ifndef UNIFIEDCACHE_POSIX_STORE_CC_GC_META_H
#define UNIFIEDCACHE_POSIX_STORE_CC_GC_META_H

#include <string>
#include <vector>
#include "global_config.h"
#include "status/status.h"

namespace UC::PosixStore {

// Layout facts a posix store worker publishes for the standalone GC daemon (ucm-gc).
//
// The daemon needs the size of one data file to turn a capacity budget into a file count, and
// the shard depth to walk the same directory tree. Neither can be recovered from the directory
// itself: a freshly initialized backend holds no data file to measure, and the daemon has no
// model geometry to derive the size from.
//
// Only layout is published, never GC policy. Policy lives entirely in the daemon's command
// line, which is the whole point of splitting GC out: a threshold change must not require any
// instance to restart. Publishing policy here would reintroduce the cross-instance config
// agreement that made the old in-instance GC so painful to tune.
struct GcMeta {
    size_t blockSize{0};
    size_t dataDirShardBytes{0};

    // Writes the metadata of every backend, each into its own root. Call once per store setup,
    // after the backends are initialized and their startup I/O check has passed.
    //
    // Only a worker (deviceId >= 0) with a known block size publishes; see ShouldPublish. A
    // failure is logged and swallowed: GC is a side capability, and an instance that serves
    // traffic must not fail to start because the metadata could not be written.
    static void Publish(const Config& config, const std::vector<std::string>& backends);

    // True when this process is entitled to define the file size of these backends.
    //
    // Exposed for testing, and because the rule is the load-bearing part of this file:
    //
    //  - deviceId >= 0 (a worker) is the only side that writes data files, so it is the only
    //    side that knows how large they are. The scheduler also carries a block_size, but
    //    that one is estimated from the layer count, and the connectors themselves admit it
    //    may disagree with the worker's padded value (hma_connector.py:1676-1681 logs the
    //    mismatch and carries on). Whoever writes the file defines its size.
    //  - A zero block size carries no information. The scheduler-side store reaches posix
    //    with 0 in some paths, and letting that through would both publish a useless value
    //    and overwrite a correct one.
    static bool ShouldPublish(const Config& config);

    // Reads one backend's metadata. NotFound when the file is absent, which the daemon must
    // report as "this directory was never initialized by a UCM worker" rather than defaulting
    // anything: a wrong block size silently scales every capacity threshold.
    static Expected<GcMeta> Read(const std::string& backend);

    // Path of the metadata file in a backend root. The backend must end with '/', the form
    // BackendManager normalizes to.
    static std::string PathOf(const std::string& backend);
};

}  // namespace UC::PosixStore

#endif
