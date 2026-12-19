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
#include "gc_launch_config.h"
#include <algorithm>
#include <fmt/format.h>
#include <set>
#include <string>
#include <vector>
#include "gc_parse_utils.h"

namespace UC::PosixStore::Gcd {

namespace {

constexpr size_t kMaxShardBytes = 5;
constexpr size_t kMinTaskTimeoutMs = 1000;

bool IsLongOption(const std::string& value)
{
    return value.size() > 2 && value.rfind("--", 0) == 0;
}

// Accepts both "--key value" and "--key=value". An inline empty value ("--key=") is an error
// rather than a silent default, and a following token that itself looks like an option means
// the value was forgotten.
Status ReadValue(const std::string& option, bool hasInlineValue, const std::string& inlineValue,
                 int argc, char** argv, int& index, std::string& value)
{
    if (hasInlineValue) {
        if (inlineValue.empty()) { return Status::InvalidParam("{} requires a value", option); }
        value = inlineValue;
        return Status::OK();
    }
    if (++index >= argc || argv[index] == nullptr || IsLongOption(argv[index])) {
        return Status::InvalidParam("{} requires a value", option);
    }
    value = argv[index];
    if (value.empty()) { return Status::InvalidParam("{} requires a value", option); }
    return Status::OK();
}

Status ReadRatio(const std::string& option, const std::string& value, double& out,
                 bool allowOne = true)
{
    auto s = ParseDouble(value, out);
    if (s.Failure()) { return Status::InvalidParam("invalid {} value({}): {}", option, value, s); }
    const bool upperOk = allowOne ? (out <= 1.0) : (out < 1.0);
    if (out <= 0.0 || !upperOk) {
        return Status::InvalidParam("invalid {} value({}): must be in (0, {}", option, value,
                                    allowOne ? "1]" : "1)");
    }
    return Status::OK();
}

Status ReadPositiveSize(const std::string& option, const std::string& value, size_t& out)
{
    auto s = ParseSize(value, out);
    if (s.Failure()) { return Status::InvalidParam("invalid {} value({}): {}", option, value, s); }
    if (out == 0) {
        return Status::InvalidParam("invalid {} value({}): must be greater than zero", option,
                                    value);
    }
    return Status::OK();
}

Status ReadBool(const std::string& option, const std::string& value, bool& out)
{
    auto s = ParseBool(value, out);
    if (s.Failure()) { return Status::InvalidParam("invalid {} value({}): {}", option, value, s); }
    return Status::OK();
}

}  // namespace

size_t GcLaunchConfig::HeartbeatIntervalSec() const
{
    // Refresh several times per expiry window so a single slow refresh cannot evict a live
    // owner. Same shape as the in-instance GC's derivation.
    const auto quarter = checkIntervalSec / 4;
    return quarter == 0 ? 1 : quarter;
}

size_t GcLaunchConfig::StaleThresholdSec() const
{
    // Long enough that an ordinary check cycle never looks like death, with a floor so very
    // short intervals still leave room for filesystem hiccups.
    return std::max<size_t>(checkIntervalSec * 2, 60);
}

Config GcLaunchConfig::ToStoreConfig(const std::string& targetBackend, size_t targetCapacityGb,
                                     size_t targetBlockSize, size_t targetShardBytes) const
{
    Config config;
    config.storageBackends = {targetBackend};
    // The daemon transfers no data; -1 marks it as a non-worker so nothing in the store treats
    // it as owning a device, and so it never publishes GC metadata of its own.
    config.deviceId = -1;
    config.blockSize = targetBlockSize;
    config.dataDirShardBytes = targetShardBytes;
    config.ioDirect = ioDirect;
    config.timeoutMs = 30000;
    config.posixCapacityGb = targetCapacityGb;
    config.posixGcEnable = true;
    config.posixGcTriggerThresholdRatio = triggerThresholdRatio;
    config.posixGcCheckIntervalSec = checkIntervalSec;
    config.posixGcRecyclePercent = recyclePercent;
    config.posixGcPreciseMode = preciseMode;
    config.posixGcCandidateExtraPercent = candidateExtraPercent;
    config.posixGcConcurrency = concurrency;
    config.posixGcMaxRecycleCountPerShard = maxRecycleCountPerShard;
    config.posixGcShardSampleRatio = shardSampleRatio;
    config.posixGcTaskTimeoutMs = taskTimeoutMs;
    // The daemon does its own admission control once per process, at the backend root, through
    // GcSingleton. The collector's built-in lease is a different mechanism for a problem that
    // no longer exists -- several instances racing for the right to collect -- and leaving it on
    // would have every target of this process claim the same lease and fight over it.
    config.posixGcCrossInstanceLock = false;
    return config;
}

std::string BuildVersion()
{
    return fmt::format("ucm-gc {} ({}), build {}\n", UCM_PROJECT_VERSION, UCM_COMMIT_ID,
                       UCM_BUILD_TYPE);
}

std::string BuildUsage(const char* program)
{
    const std::string name = program == nullptr ? "ucm-gc" : program;
    return "Usage: " + name +
           " --backend <PATH> --capacity-gb <SIZE> [options]\n"
           "\n"
           "Reclaims cold KV cache files from a UCM Posix store directory. Runs independently\n"
           "of every UCM instance: start, stop and retune it without touching them.\n"
           "\n"
           "Required:\n"
           "  --backend <PATH>                 Backend root. Either this directory or its\n"
           "                                   immediate subdirectories must hold a\n"
           "                                   .ucm_gc.meta published by a UCM worker.\n"
           "  --capacity-gb <SIZE>             Capacity budget in GiB, split evenly across\n"
           "                                   the discovered targets.\n"
           "\n"
           "Reclaim policy:\n"
           "  --threshold <RATIO>              Trigger at this fraction of capacity (0.7).\n"
           "  --check-interval <SEC>           Seconds between checks (30).\n"
           "  --recycle-percent <RATIO>        Fraction reclaimed per round (0.1).\n"
           "  --precise-mode <BOOL>            Globally coldest victims (true), or\n"
           "                                   per-directory coldest when false, which is\n"
           "                                   cheaper but less accurate.\n"
           "  --candidate-extra-percent <R>    Extra candidates collected in precise mode\n"
           "                                   (0.1); with --recycle-percent must not\n"
           "                                   exceed 1.0.\n"
           "  --concurrency <N>                Worker threads per target (16).\n"
           "  --max-recycle-per-shard <N>      Deletion cap per directory per round (50000).\n"
           "  --shard-sample-ratio <RATIO>     Fraction of directories sampled to estimate\n"
           "                                   usage (0.1).\n"
           "  --task-timeout-ms <MS>           Per-directory task timeout (300000); 0\n"
           "                                   disables the watchdog.\n"
           "\n"
           "Layout overrides (normally read from .ucm_gc.meta; for recovery only):\n"
           "  --block-size <BYTES>             Size of one data file.\n"
           "  --data-dir-shard-bytes <N>       Hex characters of directory sharding (0-5).\n"
           "\n"
           "Runtime:\n"
           "  --io-direct <BOOL>               O_DIRECT for the startup health probe (false).\n"
           "  --log-dir <PATH>                 Log directory (./log).\n"
           "  --log-max-files <N>              Rotated log files to keep (3).\n"
           "  --log-max-size-mb <N>            Size of one log file in MiB (64).\n"
           "  --help, --version\n"
           "\n"
           "Stop with Ctrl+C or SIGTERM; it exits at once and can be restarted immediately.\n"
           "One GC service per directory: a second one refuses to start.\n";
}

Status ParseCommandLine(int argc, char** argv, GcLaunchConfig& config)
{
    config = GcLaunchConfig{};
    std::set<std::string> seen;

    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index] == nullptr ? "" : argv[index];
        if (argument == "--help" || argument == "-h") {
            config.helpRequested = true;
            return Status::OK();
        }
        if (argument == "--version") {
            config.versionRequested = true;
            return Status::OK();
        }
        if (!IsLongOption(argument)) {
            return Status::InvalidParam("unexpected argument({}); options look like --name",
                                        argument);
        }

        const auto equals = argument.find('=');
        const std::string option = argument.substr(0, equals);
        const bool hasInlineValue = equals != std::string::npos;
        const std::string inlineValue =
            hasInlineValue ? argument.substr(equals + 1) : std::string{};
        if (!seen.insert(option).second) {
            return Status::InvalidParam("{} may be specified once", option);
        }

        std::string value;
        auto status = ReadValue(option, hasInlineValue, inlineValue, argc, argv, index, value);
        if (status.Failure()) { return status; }

        if (option == "--backend") {
            const auto trimmed = Trim(value);
            if (trimmed.empty()) { return Status::InvalidParam("--backend must not be blank"); }
            config.backend = trimmed;
        } else if (option == "--capacity-gb") {
            status = ReadPositiveSize(option, value, config.capacityGb);
        } else if (option == "--threshold") {
            status = ReadRatio(option, value, config.triggerThresholdRatio);
        } else if (option == "--check-interval") {
            status = ReadPositiveSize(option, value, config.checkIntervalSec);
        } else if (option == "--recycle-percent") {
            status = ReadRatio(option, value, config.recyclePercent);
        } else if (option == "--precise-mode") {
            status = ReadBool(option, value, config.preciseMode);
        } else if (option == "--candidate-extra-percent") {
            status = ReadRatio(option, value, config.candidateExtraPercent, false);
        } else if (option == "--concurrency") {
            status = ReadPositiveSize(option, value, config.concurrency);
        } else if (option == "--max-recycle-per-shard") {
            status = ReadPositiveSize(option, value, config.maxRecycleCountPerShard);
        } else if (option == "--shard-sample-ratio") {
            status = ReadRatio(option, value, config.shardSampleRatio);
        } else if (option == "--task-timeout-ms") {
            status = ParseSize(value, config.taskTimeoutMs);
            if (status.Failure()) {
                return Status::InvalidParam("invalid {} value({}): {}", option, value, status);
            }
            // Below a second the watchdog would fire on healthy directory scans and keep
            // detaching workers. Zero is the documented way to turn it off.
            if (config.taskTimeoutMs != 0 && config.taskTimeoutMs < kMinTaskTimeoutMs) {
                return Status::InvalidParam(
                    "invalid {} value({}): must be 0 (disabled) or at least {}", option, value,
                    kMinTaskTimeoutMs);
            }
        } else if (option == "--block-size") {
            status = ReadPositiveSize(option, value, config.blockSize);
            config.blockSizeSet = status.Success();
        } else if (option == "--data-dir-shard-bytes") {
            status = ParseSize(value, config.dataDirShardBytes);
            if (status.Failure()) {
                return Status::InvalidParam("invalid {} value({}): {}", option, value, status);
            }
            if (config.dataDirShardBytes > kMaxShardBytes) {
                return Status::InvalidParam("invalid {} value({}): must be between 0 and {}",
                                            option, value, kMaxShardBytes);
            }
            config.dataDirShardBytesSet = true;
        } else if (option == "--io-direct") {
            status = ReadBool(option, value, config.ioDirect);
        } else if (option == "--log-dir") {
            const auto trimmed = Trim(value);
            if (trimmed.empty()) { return Status::InvalidParam("--log-dir must not be blank"); }
            config.logDir = trimmed;
        } else if (option == "--log-max-files") {
            status = ReadPositiveSize(option, value, config.logMaxFiles);
        } else if (option == "--log-max-size-mb") {
            status = ReadPositiveSize(option, value, config.logMaxSizeMb);
        } else {
            return Status::InvalidParam("unknown argument({})", option);
        }
        if (status.Failure()) { return status; }
    }

    if (config.backend.empty()) { return Status::InvalidParam("--backend is required"); }
    if (config.capacityGb == 0) { return Status::InvalidParam("--capacity-gb is required"); }
    // Collecting more candidates than exist to reclaim cannot be satisfied, and the two-phase
    // precise mode would scan for victims it can never choose.
    if (config.preciseMode && config.recyclePercent + config.candidateExtraPercent > 1.0) {
        return Status::InvalidParam(
            "--recycle-percent({}) plus --candidate-extra-percent({}) must not exceed 1.0",
            config.recyclePercent, config.candidateExtraPercent);
    }
    return Status::OK();
}

}  // namespace UC::PosixStore::Gcd
