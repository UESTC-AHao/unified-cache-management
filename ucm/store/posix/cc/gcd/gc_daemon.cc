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
#include "gc_daemon.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <dirent.h>
#include <fmt/ranges.h>
#include <iostream>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include "logger/logger.h"

namespace UC::PosixStore::Gcd {
std::atomic<bool> GcDaemon::shutdownRequested_{false};

namespace {
constexpr auto kShutdownPollInterval = std::chrono::milliseconds(200);
constexpr int kExitClaimLost = 2;

std::string WithSlash(const std::string& path)
{
    if (path.empty() || path.back() == '/') { return path; }
    return path + '/';
}

bool HasMeta(const std::string& backend)
{
    struct stat st{};
    return stat(GcMeta::PathOf(WithSlash(backend)).c_str(), &st) == 0;
}
}

Expected<std::vector<std::string>> GcDaemon::DiscoverTargets(const std::string& root)
{
    const auto base = WithSlash(root);
    struct stat st{};
    if (stat(root.c_str(), &st) != 0) {
        auto eno = errno;
        if (eno == ENOENT) {
            return Status::InvalidParam("backend({}) does not exist", root);
        }
        if (eno == ENOTDIR) {
            return Status::InvalidParam("backend({}) is not a directory", root);
        }
        return Status::OsApiError(std::to_string(eno));
    }
    if (!S_ISDIR(st.st_mode)) {
        return Status::InvalidParam("backend({}) is not a directory", root);
    }

    if (HasMeta(base)) { return std::vector<std::string>{base}; }

    DIR* handle = opendir(base.c_str());
    if (handle == nullptr) { return Status::OsApiError(std::to_string(errno)); }
    std::vector<std::string> targets;
    struct dirent* entry = nullptr;
    while ((entry = readdir(handle)) != nullptr) {
        const std::string name = entry->d_name;
        if (name == "." || name == "..") { continue; }
        if (!name.empty() && name.front() == '.') { continue; }
        const auto candidate = base + name + "/";
        struct stat child{};
        if (stat(candidate.c_str(), &child) != 0 || !S_ISDIR(child.st_mode)) { continue; }
        if (HasMeta(candidate)) { targets.emplace_back(candidate); }
    }
    closedir(handle);

    if (targets.empty()) {
        return Status::NotFound();
    }
    std::sort(targets.begin(), targets.end());
    return targets;
}

Status GcDaemon::SetupTargets()
{
    auto discovered = DiscoverTargets(config_.backend);
    if (!discovered) {
        if (discovered.Error() == Status::NotFound()) {
            return Status::InvalidParam(
                "no GC target under backend({}): neither it nor any immediate subdirectory holds "
                "{}. A UCM worker must initialize the directory before ucm-gc can reclaim from "
                "it; start the instance first, or pass --block-size to override",
                config_.backend, ".ucm_gc.meta");
        }
        return discovered.Error();
    }
    const auto backends = discovered.Value();

    const auto share = config_.capacityGb / backends.size();
    if (share == 0) {
        return Status::InvalidParam(
            "--capacity-gb({}) cannot be split across {} GC target(s); set at least {}",
            config_.capacityGb, backends.size(), backends.size());
    }
    if (backends.size() > 1) {
        UC_INFO_UNLIMITED(
            "Discovered {} GC target(s) under backend({}): {}. Each receives {}GB of "
            "--capacity-gb {}; --concurrency {} applies per target.",
            backends.size(), config_.backend, fmt::join(backends, ", "), share,
            config_.capacityGb, config_.concurrency);
    } else {
        UC_INFO_UNLIMITED("GC target: {} with {}GB.", backends.front(), share);
    }

    for (const auto& backend : backends) {
        GcTarget target;
        target.backend = backend;
        target.capacityGb = share;

        auto meta = GcMeta::Read(backend);
        if (meta) {
            target.meta = meta.Value();
        } else if (config_.blockSizeSet && config_.dataDirShardBytesSet) {
            target.meta = GcMeta{config_.blockSize, config_.dataDirShardBytes};
        } else {
            return Status::InvalidParam("failed({}) to read GC metadata of backend({})",
                                        meta.Error(), backend);
        }

        if (config_.blockSizeSet) {
            UC_WARN_UNLIMITED(
                "Overriding the published block_size({}) of backend({}) with --block-size {}. "
                "A value that disagrees with the files on disk scales every capacity threshold.",
                target.meta.blockSize, backend, config_.blockSize);
            target.meta.blockSize = config_.blockSize;
        }
        if (config_.dataDirShardBytesSet) {
            UC_WARN_UNLIMITED(
                "Overriding the published data_dir_shard_bytes({}) of backend({}) with {}. A "
                "wrong value makes GC walk directories the store does not use.",
                target.meta.dataDirShardBytes, backend, config_.dataDirShardBytes);
            target.meta.dataDirShardBytes = config_.dataDirShardBytes;
        }

        const auto storeConfig = config_.ToStoreConfig(backend, target.capacityGb,
                                                       target.meta.blockSize,
                                                       target.meta.dataDirShardBytes);
        target.layout = std::make_unique<SpaceLayout>();
        auto s = target.layout->Setup(storeConfig);
        if (s.Failure()) { return s; }
        target.backendMgr = std::make_unique<BackendManager>();
        s = target.backendMgr->Setup(storeConfig, target.layout.get());
        if (s.Failure()) {
            return Status{s.Underlying(),
                          fmt::format("failed to open backend({}): {}", backend, s.ToString())};
        }
        targets_.emplace_back(std::move(target));
        UC_INFO_UNLIMITED("Prepared GC target({}): block_size={}, data_dir_shard_bytes={}, "
                          "capacity={}GB.",
                          backend, targets_.back().meta.blockSize,
                          targets_.back().meta.dataDirShardBytes, targets_.back().capacityGb);
    }
    return Status::OK();
}

Status GcDaemon::SetupLogger() const
{
    UC::Logger::Setup(config_.logDir, static_cast<int>(config_.logMaxFiles),
                      static_cast<int>(config_.logMaxSizeMb));
    return Status::OK();
}

Status GcDaemon::SetupSignals()
{
    shutdownRequested_.store(false, std::memory_order_release);
    if (std::signal(SIGINT, &GcDaemon::HandleSignal) == SIG_ERR) {
        return Status::OsApiError("failed to install SIGINT handler");
    }
    if (std::signal(SIGTERM, &GcDaemon::HandleSignal) == SIG_ERR) {
        return Status::OsApiError("failed to install SIGTERM handler");
    }
    return Status::OK();
}

void GcDaemon::HandleSignal(int signum)
{
    if (shutdownRequested_.exchange(true, std::memory_order_acq_rel)) {
        std::signal(signum, SIG_DFL);
        std::raise(signum);
        return;
    }
}

void GcDaemon::WaitForShutdown() const
{
    while (!shutdownRequested_.load(std::memory_order_acquire) && !singleton_.Lost()) {
        std::this_thread::sleep_for(kShutdownPollInterval);
    }
}

GcProcessSample GcDaemon::CollectSample() const
{
    GcProcessSample sample;
    sample.root = config_.backend;
    sample.identity = singleton_.Identity();
    sample.startTimeSeconds = startTimeSeconds_;
    sample.targets.reserve(targets_.size());
    for (const auto& target : targets_) {
        GcTargetSample item;
        item.backend = target.backend;
        item.blockSize = target.meta.blockSize;
        if (target.collector) { item.stats = target.collector->Stats(); }
        sample.targets.push_back(std::move(item));
    }
    return sample;
}

void GcDaemon::ExitLostClaim()
{
    UC_ERROR_UNLIMITED("The GC claim on backend({}) held as {} is gone: it was taken over or "
                       "removed. Stopping reclamation and exiting with code {}.",
                       config_.backend, singleton_.Identity(), kExitClaimLost);
    std::cerr << "ucm-gc: lost the GC claim on " << config_.backend << ", exiting\n";
    metricsServer_.Stop();
    singleton_.Release();
    UC::Logger::Flush();
    _exit(kExitClaimLost);
}

void GcDaemon::Shutdown()
{
    UC_INFO_UNLIMITED("Shutdown requested; releasing the GC claim and exiting. Press Ctrl+C "
                      "again to terminate at once.");
    metricsServer_.Stop();
    singleton_.Release();
    UC::Logger::Flush();
    _exit(0);
}

int GcDaemon::Run(int argc, char** argv)
{
    auto status = ParseCommandLine(argc, argv, config_);
    if (status.Failure()) {
        std::cerr << status.ToString() << "\n\n" << BuildUsage(argc > 0 ? argv[0] : "ucm-gc");
        return 1;
    }
    if (config_.helpRequested) {
        std::cout << BuildUsage(argc > 0 ? argv[0] : "ucm-gc");
        return 0;
    }
    if (config_.versionRequested) {
        std::cout << BuildVersion();
        return 0;
    }

    startTimeSeconds_ =
        std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch())
            .count();
    status = SetupLogger();
    if (status.Failure()) {
        std::cerr << status.ToString() << "\n";
        return 1;
    }

    status = SetupTargets();
    if (status.Failure()) {
        UC_ERROR_UNLIMITED("Failed to prepare GC targets: {}", status);
        std::cerr << status.ToString() << "\n";
        return 1;
    }

    status = singleton_.Setup(config_.backend, config_.HeartbeatIntervalSec(),
                              config_.StaleThresholdSec());
    if (status.Failure()) {
        UC_ERROR_UNLIMITED("Refusing to start: {}", status);
        std::cerr << status.ToString() << "\n";
        return 1;
    }

    status = SetupSignals();
    if (status.Failure()) {
        UC_ERROR_UNLIMITED("Failed to install signal handlers: {}", status);
        singleton_.Release();
        return 1;
    }

    for (auto& target : targets_) {
        const auto storeConfig = config_.ToStoreConfig(target.backend, target.capacityGb,
                                                       target.meta.blockSize,
                                                       target.meta.dataDirShardBytes);
        target.collector = std::make_unique<ShardGarbageCollector>();
        status = target.collector->Setup(target.layout.get(), target.backendMgr.get(),
                                         storeConfig);
        if (status.Failure()) {
            UC_ERROR_UNLIMITED("Failed({}) to start GC on backend({}).", status, target.backend);
            std::cerr << status.ToString() << "\n";
            singleton_.Release();
            return 1;
        }
    }

    status = metricsServer_.Start(config_.metricsHost,
                                  static_cast<uint16_t>(config_.metricsPort),
                                  [this] { return CollectSample(); });
    if (status.Failure()) {
        UC_ERROR_UNLIMITED("Failed to start the metrics endpoint: {}", status);
        std::cerr << status.ToString() << "\n";
        singleton_.Release();
        return 1;
    }

    UC_INFO_UNLIMITED("ucm-gc is running on {} target(s) under backend({}).", targets_.size(),
                      config_.backend);
    WaitForShutdown();
    if (!shutdownRequested_.load(std::memory_order_acquire) && singleton_.Lost()) {
        ExitLostClaim();
    }
    Shutdown();
    return 0;
}
}
