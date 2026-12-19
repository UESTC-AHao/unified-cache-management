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
#include "posix/cc/gc_meta.h"
#include <atomic>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <thread>
#include <vector>
#include "detail/path_base.h"
#include "posix/cc/posix_file.h"

using namespace UC::PosixStore;

namespace {

// A worker config: the only kind entitled to publish.
UC::PosixStore::Config WorkerConfig(size_t blockSize = 1048576, size_t shardBytes = 3)
{
    UC::PosixStore::Config config;
    config.deviceId = 0;
    config.blockSize = blockSize;
    config.dataDirShardBytes = shardBytes;
    return config;
}

void WriteRaw(const std::string& path, const std::string& content)
{
    std::ofstream out{path, std::ios::binary | std::ios::trunc};
    out << content;
}

}  // namespace

class UCPosixGcMetaTest : public UC::Test::Detail::PathBase {
public:
    // PathBase hands out a path already ending in '/', the form BackendManager normalizes to.
    std::string Backend() const { return this->Path(); }
    std::string MetaPath() const { return GcMeta::PathOf(this->Backend()); }
};

TEST_F(UCPosixGcMetaTest, PublishThenReadRoundTrips)
{
    GcMeta::Publish(WorkerConfig(2097152, 2), {this->Backend()});
    auto meta = GcMeta::Read(this->Backend());
    ASSERT_TRUE(meta) << meta.Error();
    EXPECT_EQ(meta.Value().blockSize, 2097152U);
    EXPECT_EQ(meta.Value().dataDirShardBytes, 2U);
}

TEST_F(UCPosixGcMetaTest, PublishLeavesNoTemporaryBehind)
{
    GcMeta::Publish(WorkerConfig(), {this->Backend()});
    // A leftover temporary accumulates on every worker restart and would show up in the
    // daemon's directory scans.
    size_t temporaries = 0;
    DIR* dir = opendir(this->Backend().c_str());
    ASSERT_NE(dir, nullptr);
    struct dirent* entry = nullptr;
    while ((entry = readdir(dir)) != nullptr) {
        if (std::strstr(entry->d_name, ".tmp.") != nullptr) { ++temporaries; }
    }
    closedir(dir);
    EXPECT_EQ(temporaries, 0U);
}

TEST_F(UCPosixGcMetaTest, PublishRewritesOnEveryCall)
{
    GcMeta::Publish(WorkerConfig(1048576), {this->Backend()});
    GcMeta::Publish(WorkerConfig(4194304), {this->Backend()});
    auto meta = GcMeta::Read(this->Backend());
    ASSERT_TRUE(meta) << meta.Error();
    // Last writer wins unconditionally: the file is a published fact, not a contract needing
    // agreement between instances.
    EXPECT_EQ(meta.Value().blockSize, 4194304U);
}

TEST_F(UCPosixGcMetaTest, PublishWritesEveryBackend)
{
    const auto second = this->Backend() + "second/";
    ASSERT_EQ(UC::PosixStore::PosixFile{second}.MkDir(), UC::Status::OK());
    GcMeta::Publish(WorkerConfig(1048576), {this->Backend(), second});
    auto first = GcMeta::Read(this->Backend());
    auto other = GcMeta::Read(second);
    ASSERT_TRUE(first) << first.Error();
    ASSERT_TRUE(other) << other.Error();
    EXPECT_EQ(first.Value().blockSize, 1048576U);
    EXPECT_EQ(other.Value().blockSize, 1048576U);
}

// The two rules the design review singled out as the real risk: a scheduler must never
// overwrite what a worker published. Both are asserted on ShouldPublish and on the effect.

TEST_F(UCPosixGcMetaTest, SchedulerDoesNotPublish)
{
    auto scheduler = WorkerConfig(1048576);
    scheduler.deviceId = -1;  // scheduler side
    EXPECT_FALSE(GcMeta::ShouldPublish(scheduler));
    GcMeta::Publish(scheduler, {this->Backend()});
    EXPECT_EQ(GcMeta::Read(this->Backend()).Error(), UC::Status::NotFound());
}

TEST_F(UCPosixGcMetaTest, SchedulerDoesNotOverwriteWorkerValue)
{
    GcMeta::Publish(WorkerConfig(4194304), {this->Backend()});
    // A scheduler carries an estimated block size that may differ from the worker's padded
    // value; letting it publish would replace a measured fact with a guess.
    auto scheduler = WorkerConfig(1048576);
    scheduler.deviceId = -1;
    GcMeta::Publish(scheduler, {this->Backend()});
    auto meta = GcMeta::Read(this->Backend());
    ASSERT_TRUE(meta) << meta.Error();
    EXPECT_EQ(meta.Value().blockSize, 4194304U);
}

TEST_F(UCPosixGcMetaTest, ZeroBlockSizeDoesNotPublish)
{
    auto zero = WorkerConfig(0);
    EXPECT_FALSE(GcMeta::ShouldPublish(zero));
    GcMeta::Publish(zero, {this->Backend()});
    EXPECT_EQ(GcMeta::Read(this->Backend()).Error(), UC::Status::NotFound());
}

TEST_F(UCPosixGcMetaTest, ZeroBlockSizeDoesNotOverwriteWorkerValue)
{
    GcMeta::Publish(WorkerConfig(4194304), {this->Backend()});
    GcMeta::Publish(WorkerConfig(0), {this->Backend()});
    auto meta = GcMeta::Read(this->Backend());
    ASSERT_TRUE(meta) << meta.Error();
    EXPECT_EQ(meta.Value().blockSize, 4194304U);
}

TEST_F(UCPosixGcMetaTest, WorkerWithZeroShardBytesPublishes)
{
    // Shard bytes of 0 is a legitimate layout (all data in one directory), unlike a zero
    // block size. It must not be confused with "unset".
    auto config = WorkerConfig(1048576, 0);
    EXPECT_TRUE(GcMeta::ShouldPublish(config));
    GcMeta::Publish(config, {this->Backend()});
    auto meta = GcMeta::Read(this->Backend());
    ASSERT_TRUE(meta) << meta.Error();
    EXPECT_EQ(meta.Value().dataDirShardBytes, 0U);
}

TEST_F(UCPosixGcMetaTest, ReadReportsMissingFileAsNotFound)
{
    // The daemon turns this into "no UCM worker ever initialized this directory", which is why
    // it must be distinguishable from a malformed file.
    EXPECT_EQ(GcMeta::Read(this->Backend()).Error(), UC::Status::NotFound());
}

TEST_F(UCPosixGcMetaTest, ReadRejectsMissingVersion)
{
    WriteRaw(this->MetaPath(), "block_size=1048576\ndata_dir_shard_bytes=3\n");
    EXPECT_EQ(GcMeta::Read(this->Backend()).Error(), UC::Status::InvalidParam());
}

TEST_F(UCPosixGcMetaTest, ReadRejectsUnknownVersion)
{
    WriteRaw(this->MetaPath(), "version=99\nblock_size=1048576\ndata_dir_shard_bytes=3\n");
    EXPECT_EQ(GcMeta::Read(this->Backend()).Error(), UC::Status::InvalidParam());
}

TEST_F(UCPosixGcMetaTest, ReadRejectsMissingBlockSize)
{
    WriteRaw(this->MetaPath(), "version=1\ndata_dir_shard_bytes=3\n");
    EXPECT_EQ(GcMeta::Read(this->Backend()).Error(), UC::Status::InvalidParam());
}

TEST_F(UCPosixGcMetaTest, ReadRejectsMissingShardBytes)
{
    WriteRaw(this->MetaPath(), "version=1\nblock_size=1048576\n");
    EXPECT_EQ(GcMeta::Read(this->Backend()).Error(), UC::Status::InvalidParam());
}

TEST_F(UCPosixGcMetaTest, ReadRejectsMalformedValues)
{
    // Each of these would otherwise rescale every capacity threshold the daemon computes.
    const std::vector<std::string> bad = {
        "version=1\nblock_size=abc\ndata_dir_shard_bytes=3\n",
        "version=1\nblock_size=\ndata_dir_shard_bytes=3\n",
        "version=1\nblock_size=-1\ndata_dir_shard_bytes=3\n",
        "version=1\nblock_size=1048576xyz\ndata_dir_shard_bytes=3\n",
        "version=1\nblock_size=0\ndata_dir_shard_bytes=3\n",
        "version=1\nblock_size=99999999999999999999999999\ndata_dir_shard_bytes=3\n",
        "version=1\nblock_size=1048576\ndata_dir_shard_bytes=6\n",
    };
    for (const auto& content : bad) {
        WriteRaw(this->MetaPath(), content);
        auto meta = GcMeta::Read(this->Backend());
        EXPECT_FALSE(meta) << "accepted malformed metadata: " << content;
        if (!meta) { EXPECT_EQ(meta.Error(), UC::Status::InvalidParam()) << content; }
    }
}

TEST_F(UCPosixGcMetaTest, ReadIgnoresCommentsAndBlankLines)
{
    WriteRaw(this->MetaPath(),
             "# a comment\n\n   \nversion=1\n  block_size = 1048576  \n"
             "# another\ndata_dir_shard_bytes=3\n");
    auto meta = GcMeta::Read(this->Backend());
    ASSERT_TRUE(meta) << meta.Error();
    EXPECT_EQ(meta.Value().blockSize, 1048576U);
    EXPECT_EQ(meta.Value().dataDirShardBytes, 3U);
}

TEST_F(UCPosixGcMetaTest, ReadRejectsEmptyFile)
{
    WriteRaw(this->MetaPath(), "");
    EXPECT_EQ(GcMeta::Read(this->Backend()).Error(), UC::Status::InvalidParam());
}

TEST_F(UCPosixGcMetaTest, ConcurrentPublishNeverExposesTornContent)
{
    // Several workers on one node publish to the same backend. They compute the same value, so
    // the point is not which one wins but that a reader never sees a partial file.
    constexpr size_t kWriters = 4;
    constexpr size_t kRounds = 40;
    std::atomic<bool> stop{false};
    std::atomic<size_t> tornReads{0};
    std::atomic<size_t> reads{0};

    std::thread reader{[&] {
        while (!stop.load()) {
            auto meta = GcMeta::Read(this->Backend());
            if (meta) {
                ++reads;
                if (meta.Value().blockSize != 1048576U) { ++tornReads; }
            } else if (meta.Error() != UC::Status::NotFound()) {
                // Any parse failure here means a reader observed a partially written file.
                ++tornReads;
            }
        }
    }};

    std::vector<std::thread> writers;
    for (size_t i = 0; i < kWriters; ++i) {
        writers.emplace_back([&] {
            for (size_t round = 0; round < kRounds; ++round) {
                GcMeta::Publish(WorkerConfig(1048576), {this->Backend()});
            }
        });
    }
    for (auto& writer : writers) { writer.join(); }
    stop.store(true);
    reader.join();

    EXPECT_EQ(tornReads.load(), 0U);
    EXPECT_GT(reads.load(), 0U);
    auto meta = GcMeta::Read(this->Backend());
    ASSERT_TRUE(meta) << meta.Error();
    EXPECT_EQ(meta.Value().blockSize, 1048576U);
}
