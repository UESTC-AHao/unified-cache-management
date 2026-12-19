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
#include "gcd/gc_launch_config.h"
#include <gtest/gtest.h>
#include <string>
#include <vector>
#include "global_config.h"

using namespace UC::PosixStore;
using namespace UC::PosixStore::Gcd;

namespace {

// Parses a command line given as strings, taking care of the argv[0] slot.
UC::Status Parse(const std::vector<std::string>& args, GcLaunchConfig& config)
{
    std::vector<std::string> owned;
    owned.reserve(args.size() + 1);
    owned.emplace_back("ucm-gc");
    for (const auto& arg : args) { owned.emplace_back(arg); }
    std::vector<char*> argv;
    argv.reserve(owned.size());
    for (auto& arg : owned) { argv.push_back(arg.data()); }
    return ParseCommandLine(static_cast<int>(argv.size()), argv.data(), config);
}

// The two required options, so each test only states what it is actually about.
std::vector<std::string> WithRequired(const std::vector<std::string>& extra)
{
    std::vector<std::string> args = {"--backend", "/data", "--capacity-gb", "60"};
    for (const auto& arg : extra) { args.emplace_back(arg); }
    return args;
}

}  // namespace

TEST(UCPosixGcLaunchConfigTest, RequiredOptionsAreEnough)
{
    GcLaunchConfig config;
    ASSERT_EQ(Parse(WithRequired({}), config), UC::Status::OK());
    EXPECT_EQ(config.backend, "/data");
    EXPECT_EQ(config.capacityGb, 60U);
}

TEST(UCPosixGcLaunchConfigTest, BackendIsRequired)
{
    GcLaunchConfig config;
    EXPECT_EQ(Parse({"--capacity-gb", "60"}, config), UC::Status::InvalidParam());
}

TEST(UCPosixGcLaunchConfigTest, CapacityIsRequired)
{
    GcLaunchConfig config;
    EXPECT_EQ(Parse({"--backend", "/data"}, config), UC::Status::InvalidParam());
}

// Defaults must reproduce the in-instance GC exactly, or moving a deployment to the daemon
// would silently change how aggressively it reclaims.
TEST(UCPosixGcLaunchConfigTest, DefaultsMatchTheStoreDefaults)
{
    GcLaunchConfig config;
    ASSERT_EQ(Parse(WithRequired({}), config), UC::Status::OK());
    const UC::PosixStore::Config reference;
    EXPECT_DOUBLE_EQ(config.triggerThresholdRatio, reference.posixGcTriggerThresholdRatio);
    EXPECT_EQ(config.checkIntervalSec, reference.posixGcCheckIntervalSec);
    EXPECT_DOUBLE_EQ(config.recyclePercent, reference.posixGcRecyclePercent);
    EXPECT_EQ(config.preciseMode, reference.posixGcPreciseMode);
    EXPECT_DOUBLE_EQ(config.candidateExtraPercent, reference.posixGcCandidateExtraPercent);
    EXPECT_EQ(config.concurrency, reference.posixGcConcurrency);
    EXPECT_EQ(config.maxRecycleCountPerShard, reference.posixGcMaxRecycleCountPerShard);
    EXPECT_DOUBLE_EQ(config.shardSampleRatio, reference.posixGcShardSampleRatio);
    EXPECT_EQ(config.taskTimeoutMs, reference.posixGcTaskTimeoutMs);
}

TEST(UCPosixGcLaunchConfigTest, IoDirectDefaultsOffUnlikeTheStore)
{
    GcLaunchConfig config;
    ASSERT_EQ(Parse(WithRequired({}), config), UC::Status::OK());
    // GC performs no data I/O, so requiring O_DIRECT would only turn an unsupported
    // filesystem into a startup failure.
    EXPECT_FALSE(config.ioDirect);
    EXPECT_TRUE(UC::PosixStore::Config{}.ioDirect);
}

TEST(UCPosixGcLaunchConfigTest, AcceptsBothValueForms)
{
    GcLaunchConfig spaced;
    ASSERT_EQ(Parse({"--backend", "/data", "--capacity-gb", "60", "--threshold", "0.85"}, spaced),
              UC::Status::OK());
    GcLaunchConfig inlined;
    ASSERT_EQ(Parse({"--backend=/data", "--capacity-gb=60", "--threshold=0.85"}, inlined),
              UC::Status::OK());
    EXPECT_EQ(spaced.backend, inlined.backend);
    EXPECT_EQ(spaced.capacityGb, inlined.capacityGb);
    EXPECT_DOUBLE_EQ(spaced.triggerThresholdRatio, inlined.triggerThresholdRatio);
}

TEST(UCPosixGcLaunchConfigTest, ParsesEveryPolicyOption)
{
    GcLaunchConfig config;
    ASSERT_EQ(Parse(WithRequired({"--threshold", "0.8", "--check-interval", "15",
                                  "--recycle-percent", "0.2", "--precise-mode", "false",
                                  "--candidate-extra-percent", "0.05", "--concurrency", "8",
                                  "--max-recycle-per-shard", "100", "--shard-sample-ratio", "0.5",
                                  "--task-timeout-ms", "60000"}),
                    config),
              UC::Status::OK());
    EXPECT_DOUBLE_EQ(config.triggerThresholdRatio, 0.8);
    EXPECT_EQ(config.checkIntervalSec, 15U);
    EXPECT_DOUBLE_EQ(config.recyclePercent, 0.2);
    EXPECT_FALSE(config.preciseMode);
    EXPECT_DOUBLE_EQ(config.candidateExtraPercent, 0.05);
    EXPECT_EQ(config.concurrency, 8U);
    EXPECT_EQ(config.maxRecycleCountPerShard, 100U);
    EXPECT_DOUBLE_EQ(config.shardSampleRatio, 0.5);
    EXPECT_EQ(config.taskTimeoutMs, 60000U);
}

TEST(UCPosixGcLaunchConfigTest, ParsesRuntimeOptions)
{
    GcLaunchConfig config;
    ASSERT_EQ(Parse(WithRequired({"--io-direct", "true", "--log-dir", "/var/log/gc",
                                  "--log-max-files", "7", "--log-max-size-mb", "128"}),
                    config),
              UC::Status::OK());
    EXPECT_TRUE(config.ioDirect);
    EXPECT_EQ(config.logDir, "/var/log/gc");
    EXPECT_EQ(config.logMaxFiles, 7U);
    EXPECT_EQ(config.logMaxSizeMb, 128U);
}

TEST(UCPosixGcLaunchConfigTest, RemovedRunModeFlagsAreRejected)
{
    // --once and --dry-run were dropped: the daemon is a long-running service, and a dry-run flag
    // that is accepted but not honoured would delete files while claiming not to.
    for (const auto& flag : {"--once", "--dry-run"}) {
        GcLaunchConfig config;
        auto s = Parse(WithRequired({flag}), config);
        EXPECT_EQ(s, UC::Status::InvalidParam()) << flag;
        EXPECT_NE(s.ToString().find(flag), std::string::npos) << s.ToString();
    }
}

TEST(UCPosixGcLaunchConfigTest, RejectsUnknownOption)
{
    GcLaunchConfig config;
    auto s = Parse(WithRequired({"--no-such-flag", "1"}), config);
    EXPECT_EQ(s, UC::Status::InvalidParam());
    // The message must name the offender, otherwise a typo in a long command line is a hunt.
    EXPECT_NE(s.ToString().find("--no-such-flag"), std::string::npos) << s.ToString();
}

TEST(UCPosixGcLaunchConfigTest, RejectsPositionalArgument)
{
    GcLaunchConfig config;
    EXPECT_EQ(Parse(WithRequired({"extra"}), config), UC::Status::InvalidParam());
}

TEST(UCPosixGcLaunchConfigTest, RejectsRepeatedOption)
{
    GcLaunchConfig config;
    auto s = Parse({"--backend", "/data", "--capacity-gb", "60", "--capacity-gb", "80"}, config);
    EXPECT_EQ(s, UC::Status::InvalidParam());
    EXPECT_NE(s.ToString().find("--capacity-gb"), std::string::npos) << s.ToString();
}

TEST(UCPosixGcLaunchConfigTest, RejectsMissingValue)
{
    GcLaunchConfig config;
    EXPECT_EQ(Parse({"--backend", "/data", "--capacity-gb"}, config), UC::Status::InvalidParam());
    EXPECT_EQ(Parse({"--backend", "/data", "--capacity-gb="}, config), UC::Status::InvalidParam());
    // A following option means the value was forgotten, not that it is "--threshold".
    EXPECT_EQ(Parse({"--backend", "/data", "--capacity-gb", "--threshold", "0.8"}, config),
              UC::Status::InvalidParam());
}

TEST(UCPosixGcLaunchConfigTest, RejectsBlankStringValues)
{
    GcLaunchConfig config;
    EXPECT_EQ(Parse({"--backend", "   ", "--capacity-gb", "60"}, config),
              UC::Status::InvalidParam());
    EXPECT_EQ(Parse(WithRequired({"--log-dir", "  "}), config), UC::Status::InvalidParam());
}

TEST(UCPosixGcLaunchConfigTest, RejectsMalformedNumbers)
{
    // Each of these is something strtoull/strtod would otherwise accept or truncate, turning a
    // typo into a wrong threshold at runtime instead of an error at startup.
    const std::vector<std::vector<std::string>> bad = {
        {"--capacity-gb", "abc"},  {"--capacity-gb", "0"},        {"--capacity-gb", "-1"},
        {"--capacity-gb", "60GB"}, {"--capacity-gb", "6.5"},      {"--concurrency", "0"},
        {"--check-interval", "0"}, {"--log-max-files", "0"},      {"--log-max-size-mb", "0"},
        {"--max-recycle-per-shard", "0"},
        {"--capacity-gb", "99999999999999999999999999999"},
    };
    for (const auto& extra : bad) {
        GcLaunchConfig config;
        std::vector<std::string> args = {"--backend", "/data"};
        if (extra.front() != "--capacity-gb") {
            args.emplace_back("--capacity-gb");
            args.emplace_back("60");
        }
        for (const auto& arg : extra) { args.emplace_back(arg); }
        EXPECT_EQ(Parse(args, config), UC::Status::InvalidParam())
            << "accepted " << extra.front() << "=" << extra.back();
    }
}

TEST(UCPosixGcLaunchConfigTest, RejectsRatiosOutsideRange)
{
    const std::vector<std::vector<std::string>> bad = {
        {"--threshold", "0"},           {"--threshold", "-0.1"},
        {"--threshold", "1.5"},         {"--threshold", "nan"},
        {"--threshold", "inf"},         {"--recycle-percent", "0"},
        {"--recycle-percent", "1.01"},  {"--shard-sample-ratio", "0"},
        {"--shard-sample-ratio", "2"},  {"--candidate-extra-percent", "0"},
        // Exclusive upper bound: an extra of 1.0 leaves no room for the recycle share.
        {"--candidate-extra-percent", "1.0"},
    };
    for (const auto& extra : bad) {
        GcLaunchConfig config;
        EXPECT_EQ(Parse(WithRequired(extra), config), UC::Status::InvalidParam())
            << "accepted " << extra.front() << "=" << extra.back();
    }
}

TEST(UCPosixGcLaunchConfigTest, AcceptsRatioUpperBoundOfOne)
{
    GcLaunchConfig config;
    // A threshold of 1.0 means "reclaim only once full", which is legitimate.
    EXPECT_EQ(Parse(WithRequired({"--threshold", "1.0"}), config), UC::Status::OK());
}

TEST(UCPosixGcLaunchConfigTest, RejectsCandidateSumAboveOne)
{
    GcLaunchConfig config;
    // Precise mode collects recycle+extra per directory; above 1.0 it would scan for victims it
    // can never pick.
    auto s = Parse(WithRequired({"--recycle-percent", "0.8", "--candidate-extra-percent", "0.3"}),
                   config);
    EXPECT_EQ(s, UC::Status::InvalidParam()) << s.ToString();
}

TEST(UCPosixGcLaunchConfigTest, AllowsCandidateSumAboveOneWhenNotPrecise)
{
    GcLaunchConfig config;
    // The extra share is only collected in precise mode, so it cannot conflict here.
    EXPECT_EQ(Parse(WithRequired({"--precise-mode", "false", "--recycle-percent", "0.8",
                                  "--candidate-extra-percent", "0.3"}),
                    config),
              UC::Status::OK());
}

TEST(UCPosixGcLaunchConfigTest, TaskTimeoutAcceptsZeroButNotSubSecond)
{
    GcLaunchConfig disabled;
    // Zero is the documented way to disable the watchdog.
    ASSERT_EQ(Parse(WithRequired({"--task-timeout-ms", "0"}), disabled), UC::Status::OK());
    EXPECT_EQ(disabled.taskTimeoutMs, 0U);

    GcLaunchConfig tooSmall;
    // Under a second the watchdog would fire on healthy directory scans and keep detaching
    // workers, which looks like a hang rather than a misconfiguration.
    EXPECT_EQ(Parse(WithRequired({"--task-timeout-ms", "500"}), tooSmall),
              UC::Status::InvalidParam());
}

TEST(UCPosixGcLaunchConfigTest, BooleanSpellings)
{
    for (const auto& truthy : {"true", "TRUE", "yes", "on", "1"}) {
        GcLaunchConfig config;
        ASSERT_EQ(Parse(WithRequired({"--io-direct", truthy}), config), UC::Status::OK()) << truthy;
        EXPECT_TRUE(config.ioDirect) << truthy;
    }
    for (const auto& falsy : {"false", "FALSE", "no", "off", "0"}) {
        GcLaunchConfig config;
        ASSERT_EQ(Parse(WithRequired({"--precise-mode", falsy}), config), UC::Status::OK())
            << falsy;
        EXPECT_FALSE(config.preciseMode) << falsy;
    }
    GcLaunchConfig config;
    EXPECT_EQ(Parse(WithRequired({"--precise-mode", "maybe"}), config),
              UC::Status::InvalidParam());
}

TEST(UCPosixGcLaunchConfigTest, LayoutOverridesRecordThatTheyWereSet)
{
    GcLaunchConfig absent;
    ASSERT_EQ(Parse(WithRequired({}), absent), UC::Status::OK());
    // Unset must be distinguishable from any value, since "take it from .ucm_gc.meta" is the
    // normal path and 0 is not a usable block size.
    EXPECT_FALSE(absent.blockSizeSet);
    EXPECT_FALSE(absent.dataDirShardBytesSet);

    GcLaunchConfig present;
    ASSERT_EQ(Parse(WithRequired({"--block-size", "1048576", "--data-dir-shard-bytes", "0"}),
                    present),
              UC::Status::OK());
    EXPECT_TRUE(present.blockSizeSet);
    EXPECT_EQ(present.blockSize, 1048576U);
    // Zero shard bytes is a real layout (one data directory), so the flag must register as set.
    EXPECT_TRUE(present.dataDirShardBytesSet);
    EXPECT_EQ(present.dataDirShardBytes, 0U);
}

TEST(UCPosixGcLaunchConfigTest, RejectsBadLayoutOverrides)
{
    GcLaunchConfig config;
    EXPECT_EQ(Parse(WithRequired({"--block-size", "0"}), config), UC::Status::InvalidParam());
    EXPECT_EQ(Parse(WithRequired({"--data-dir-shard-bytes", "6"}), config),
              UC::Status::InvalidParam());
}

TEST(UCPosixGcLaunchConfigTest, HelpAndVersionShortCircuit)
{
    GcLaunchConfig help;
    // Must work without the required options, or --help is useless to someone who does not yet
    // know what they are.
    ASSERT_EQ(Parse({"--help"}, help), UC::Status::OK());
    EXPECT_TRUE(help.helpRequested);

    GcLaunchConfig version;
    ASSERT_EQ(Parse({"--version"}, version), UC::Status::OK());
    EXPECT_TRUE(version.versionRequested);

    EXPECT_FALSE(BuildUsage("ucm-gc").empty());
    EXPECT_FALSE(BuildVersion().empty());
}

TEST(UCPosixGcLaunchConfigTest, LivenessTimingsAreDerivedFromCheckInterval)
{
    GcLaunchConfig config;
    ASSERT_EQ(Parse(WithRequired({"--check-interval", "40"}), config), UC::Status::OK());
    // Several refreshes per expiry window, so one slow refresh cannot evict a live owner.
    EXPECT_EQ(config.HeartbeatIntervalSec(), 10U);
    EXPECT_EQ(config.StaleThresholdSec(), 80U);
    EXPECT_LT(config.HeartbeatIntervalSec(), config.StaleThresholdSec());
}

TEST(UCPosixGcLaunchConfigTest, LivenessTimingsStayUsableAtTinyIntervals)
{
    GcLaunchConfig config;
    ASSERT_EQ(Parse(WithRequired({"--check-interval", "1"}), config), UC::Status::OK());
    // A heartbeat of 0 would never refresh; the floor on the threshold leaves room for
    // filesystem hiccups instead of expiring a healthy owner after 2 seconds.
    EXPECT_EQ(config.HeartbeatIntervalSec(), 1U);
    EXPECT_EQ(config.StaleThresholdSec(), 60U);
}

TEST(UCPosixGcLaunchConfigTest, ToStoreConfigCarriesPolicyAndTargetFacts)
{
    GcLaunchConfig config;
    ASSERT_EQ(Parse(WithRequired({"--threshold", "0.9", "--concurrency", "4"}), config),
              UC::Status::OK());
    const auto store = config.ToStoreConfig("/data/fawa_fa/", 30, 2097152, 3);
    ASSERT_EQ(store.storageBackends.size(), 1U);
    EXPECT_EQ(store.storageBackends.front(), "/data/fawa_fa/");
    EXPECT_EQ(store.posixCapacityGb, 30U);
    EXPECT_EQ(store.blockSize, 2097152U);
    EXPECT_EQ(store.dataDirShardBytes, 3U);
    EXPECT_DOUBLE_EQ(store.posixGcTriggerThresholdRatio, 0.9);
    EXPECT_EQ(store.posixGcConcurrency, 4U);
    EXPECT_TRUE(store.posixGcEnable);
    // The daemon owns no device and must never be taken for a worker, in particular so it does
    // not publish GC metadata of its own.
    EXPECT_EQ(store.deviceId, -1);
    // Admission control belongs to GcSingleton, once per process at the backend root. Leaving
    // the collector's own lease enabled would have every target of this process claim the same
    // lease and contend over it.
    EXPECT_FALSE(store.posixGcCrossInstanceLock);
}
