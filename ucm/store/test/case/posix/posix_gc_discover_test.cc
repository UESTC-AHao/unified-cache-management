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
#include "gcd/gc_daemon.h"
#include <algorithm>
#include <string>
#include <vector>
#include "detail/path_base.h"
#include "posix/cc/gc_meta.h"
#include "posix/cc/posix_file.h"

using namespace UC::PosixStore;
using namespace UC::PosixStore::Gcd;

class UCPosixGcDiscoverTest : public UC::Test::Detail::PathBase {
public:
    std::string Root() const { return this->Path(); }

    // Creates a directory and publishes metadata into it, the way a UCM worker would.
    void MakeTarget(const std::string& relative, size_t blockSize = 1048576,
                    size_t shardBytes = 3) const
    {
        auto backend = this->Root();
        if (!relative.empty()) {
            backend += relative;
            if (backend.back() != '/') { backend += '/'; }
            ASSERT_EQ(PosixFile{backend}.MkDir(), UC::Status::OK()) << backend;
        }
        UC::PosixStore::Config config;
        config.deviceId = 0;
        config.blockSize = blockSize;
        config.dataDirShardBytes = shardBytes;
        GcMeta::Publish(config, {backend});
        ASSERT_TRUE(GcMeta::Read(backend)) << backend;
    }

    void MakePlainDir(const std::string& relative) const
    {
        auto path = this->Root() + relative;
        if (path.back() != '/') { path += '/'; }
        ASSERT_EQ(PosixFile{path}.MkDir(), UC::Status::OK()) << path;
    }

    static bool Contains(const std::vector<std::string>& targets, const std::string& suffix)
    {
        return std::any_of(targets.begin(), targets.end(), [&suffix](const std::string& target) {
            return target.size() >= suffix.size() &&
                   target.compare(target.size() - suffix.size(), suffix.size(), suffix) == 0;
        });
    }
};

TEST_F(UCPosixGcDiscoverTest, RootWithMetadataIsTheOnlyTarget)
{
    MakeTarget("");
    auto targets = GcDaemon::DiscoverTargets(Root());
    ASSERT_TRUE(targets) << targets.Error();
    ASSERT_EQ(targets.Value().size(), 1U);
    EXPECT_EQ(targets.Value().front(), Root());
}

TEST_F(UCPosixGcDiscoverTest, FaWaSubdirectoriesBecomeTwoTargets)
{
    // The FA/WA layout places each store in a subdirectory of the configured backend, and the
    // two carry different block sizes. Operators configure the parent, so --backend must find
    // both without being told the naming scheme.
    MakeTarget("fawa_fa", 1048576);
    MakeTarget("fawa_wa", 2097152);
    auto targets = GcDaemon::DiscoverTargets(Root());
    ASSERT_TRUE(targets) << targets.Error();
    ASSERT_EQ(targets.Value().size(), 2U);
    EXPECT_TRUE(Contains(targets.Value(), "fawa_fa/"));
    EXPECT_TRUE(Contains(targets.Value(), "fawa_wa/"));
}

TEST_F(UCPosixGcDiscoverTest, PipelineStageSubdirectoriesAreFound)
{
    // Same shape as FA/WA but a different naming scheme, which is why discovery keys on the
    // metadata file rather than matching directory names.
    MakeTarget("pp_0_l0-14");
    MakeTarget("pp_1_l14-14");
    auto targets = GcDaemon::DiscoverTargets(Root());
    ASSERT_TRUE(targets) << targets.Error();
    EXPECT_EQ(targets.Value().size(), 2U);
}

TEST_F(UCPosixGcDiscoverTest, RootMetadataWinsOverSubdirectories)
{
    MakeTarget("");
    MakeTarget("fawa_fa");
    auto targets = GcDaemon::DiscoverTargets(Root());
    ASSERT_TRUE(targets) << targets.Error();
    // A store writing directly to the root owns the whole tree; descending would double-count
    // the same files under two budgets.
    ASSERT_EQ(targets.Value().size(), 1U);
    EXPECT_EQ(targets.Value().front(), Root());
}

TEST_F(UCPosixGcDiscoverTest, DirectoriesWithoutMetadataAreIgnored)
{
    MakeTarget("fawa_fa");
    MakePlainDir("scratch");
    MakePlainDir("backup");
    auto targets = GcDaemon::DiscoverTargets(Root());
    ASSERT_TRUE(targets) << targets.Error();
    ASSERT_EQ(targets.Value().size(), 1U);
    EXPECT_TRUE(Contains(targets.Value(), "fawa_fa/"));
}

TEST_F(UCPosixGcDiscoverTest, EmptyRootReportsNotFound)
{
    // Distinguishable from other failures, so the daemon can explain that a worker has to
    // initialize the directory first rather than blaming the path.
    EXPECT_EQ(GcDaemon::DiscoverTargets(Root()).Error(), UC::Status::NotFound());
}

TEST_F(UCPosixGcDiscoverTest, RootWithOnlyPlainDirectoriesReportsNotFound)
{
    MakePlainDir("scratch");
    EXPECT_EQ(GcDaemon::DiscoverTargets(Root()).Error(), UC::Status::NotFound());
}

TEST_F(UCPosixGcDiscoverTest, MissingRootIsRejected)
{
    auto targets = GcDaemon::DiscoverTargets(Root() + "no_such_dir");
    EXPECT_EQ(targets.Error(), UC::Status::InvalidParam());
}

TEST_F(UCPosixGcDiscoverTest, FileAsRootIsRejected)
{
    const auto path = Root() + "a_file";
    PosixFile file{path};
    ASSERT_EQ(file.Open(PosixFile::OpenFlag::CREATE | PosixFile::OpenFlag::WRITE_ONLY),
              UC::Status::OK());
    file.Close();
    EXPECT_EQ(GcDaemon::DiscoverTargets(path).Error(), UC::Status::InvalidParam());
}

TEST_F(UCPosixGcDiscoverTest, DotDirectoriesAreSkipped)
{
    MakeTarget("fawa_fa");
    // The daemon's own bookkeeping lives in dot directories under the root; treating one as a
    // target would be nonsense, and a stray metadata file inside one must not resurrect it.
    MakeTarget(".ucm_gc.owner");
    auto targets = GcDaemon::DiscoverTargets(Root());
    ASSERT_TRUE(targets) << targets.Error();
    ASSERT_EQ(targets.Value().size(), 1U);
    EXPECT_TRUE(Contains(targets.Value(), "fawa_fa/"));
}

TEST_F(UCPosixGcDiscoverTest, DiscoveryDoesNotRecurse)
{
    // Every layout in the codebase nests exactly one level. Descending further risks picking up
    // an unrelated store someone parked under the backend.
    MakePlainDir("outer");
    MakeTarget("outer/inner");
    EXPECT_EQ(GcDaemon::DiscoverTargets(Root()).Error(), UC::Status::NotFound());
}

TEST_F(UCPosixGcDiscoverTest, TargetOrderIsStable)
{
    MakeTarget("fawa_wa");
    MakeTarget("fawa_fa");
    auto first = GcDaemon::DiscoverTargets(Root());
    auto second = GcDaemon::DiscoverTargets(Root());
    ASSERT_TRUE(first) << first.Error();
    ASSERT_TRUE(second) << second.Error();
    // readdir order is arbitrary; sorting keeps the startup log comparable across restarts.
    EXPECT_EQ(first.Value(), second.Value());
    EXPECT_TRUE(std::is_sorted(first.Value().begin(), first.Value().end()));
}

TEST_F(UCPosixGcDiscoverTest, RootWithoutTrailingSlashIsAccepted)
{
    MakeTarget("fawa_fa");
    auto root = Root();
    if (root.back() == '/') { root.pop_back(); }
    auto targets = GcDaemon::DiscoverTargets(root);
    ASSERT_TRUE(targets) << targets.Error();
    ASSERT_EQ(targets.Value().size(), 1U);
    // Both spellings must yield the same normalized path, or a claim taken under one spelling
    // would not be seen under the other.
    EXPECT_EQ(targets.Value().front().back(), '/');
}
