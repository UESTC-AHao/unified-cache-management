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
#include "posix/cc/gc_singleton.h"
#include <chrono>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <utime.h>
#include "detail/path_base.h"
#include "posix/cc/backend_manager.h"
#include "posix/cc/posix_file.h"
#include "posix/cc/space_layout.h"

using namespace UC::PosixStore;

namespace {
constexpr size_t kHeartbeatSec = 1;
constexpr size_t kStaleSec = 3;
}

class UCPosixGcSingletonTest : public UC::Test::Detail::PathBase {
public:
    void SetUp() override
    {
        UC::Test::Detail::PathBase::SetUp();
        config_.storageBackends = {this->Path()};
        config_.dataDirShardBytes = 0;
        config_.blockSize = 4096;
        config_.timeoutMs = 5000;
        config_.deviceId = -1;
        config_.ioDirect = false;
        config_.backendHealth.enabled = false;
        ASSERT_EQ(layout_.Setup(config_), UC::Status::OK());
        ASSERT_EQ(backendMgr_.Setup(config_, &layout_), UC::Status::OK());
    }

    std::string Backend() const { return backendMgr_.Backends().front(); }
    std::string MembersDir() const { return Backend() + ".ucm_gc.owner"; }

    UC::Status Claim(GcSingleton& singleton)
    {
        return singleton.Setup(Backend(), kHeartbeatSec, kStaleSec);
    }

    void BackdateMember(const std::string& name, size_t secondsAgo) const
    {
        const auto path = MembersDir() + "/" + name;
        struct stat st{};
        ASSERT_EQ(stat(path.c_str(), &st), 0) << path;
        struct utimbuf times{};
        times.actime = st.st_atime;
        times.modtime = st.st_mtime - static_cast<time_t>(secondsAgo);
        ASSERT_EQ(utime(path.c_str(), &times), 0) << path;
    }

    bool MemberExists(const std::string& name) const
    {
        return PosixFile{MembersDir() + "/" + name}.Access(PosixFile::AccessMode::EXIST) ==
               UC::Status::OK();
    }

protected:
    UC::PosixStore::Config config_;
    SpaceLayout layout_;
    BackendManager backendMgr_;
};

TEST_F(UCPosixGcSingletonTest, FirstClaimSucceeds)
{
    GcSingleton first;
    ASSERT_EQ(Claim(first), UC::Status::OK());
    EXPECT_TRUE(MemberExists(first.Identity()));
}

TEST_F(UCPosixGcSingletonTest, SecondClaimIsRejected)
{
    GcSingleton first;
    ASSERT_EQ(Claim(first), UC::Status::OK());

    GcSingleton second;
    auto s = Claim(second);
    EXPECT_EQ(s, UC::Status::InvalidParam());
    EXPECT_NE(s.ToString().find(first.Identity()), std::string::npos) << s.ToString();
}

TEST_F(UCPosixGcSingletonTest, RejectionMentionsExpiry)
{
    GcSingleton first;
    ASSERT_EQ(Claim(first), UC::Status::OK());
    GcSingleton second;
    auto s = Claim(second);
    ASSERT_EQ(s, UC::Status::InvalidParam());
    EXPECT_NE(s.ToString().find(std::to_string(kStaleSec)), std::string::npos) << s.ToString();
}

TEST_F(UCPosixGcSingletonTest, ReleaseAllowsImmediateReclaim)
{
    GcSingleton first;
    ASSERT_EQ(Claim(first), UC::Status::OK());
    const auto firstIdentity = first.Identity();
    first.Release();
    EXPECT_FALSE(MemberExists(firstIdentity));

    GcSingleton second;
    EXPECT_EQ(Claim(second), UC::Status::OK());
}

TEST_F(UCPosixGcSingletonTest, DestructorReleasesClaim)
{
    std::string identity;
    {
        GcSingleton first;
        ASSERT_EQ(Claim(first), UC::Status::OK());
        identity = first.Identity();
    }
    EXPECT_FALSE(MemberExists(identity));
    GcSingleton second;
    EXPECT_EQ(Claim(second), UC::Status::OK());
}

TEST_F(UCPosixGcSingletonTest, DoubleReleaseIsHarmless)
{
    GcSingleton first;
    ASSERT_EQ(Claim(first), UC::Status::OK());
    first.Release();
    first.Release();
    GcSingleton second;
    EXPECT_EQ(Claim(second), UC::Status::OK());
}

TEST_F(UCPosixGcSingletonTest, StaleClaimIsReclaimedWithoutOperatorAction)
{
    GcSingleton killed;
    ASSERT_EQ(Claim(killed), UC::Status::OK());
    const auto orphan = killed.Identity();
    killed.Release();
    time_t ignored = 0;
    ASSERT_EQ(GcClock::Touch(MembersDir() + "/" + orphan, ignored, true), UC::Status::OK());
    ASSERT_TRUE(MemberExists(orphan));
    BackdateMember(orphan, kStaleSec * 2);

    GcSingleton next;
    EXPECT_EQ(Claim(next), UC::Status::OK());
    EXPECT_FALSE(MemberExists(orphan)) << "expired claim should have been swept away";
}

TEST_F(UCPosixGcSingletonTest, FreshClaimIsNotMistakenForStale)
{
    GcSingleton first;
    ASSERT_EQ(Claim(first), UC::Status::OK());
    BackdateMember(first.Identity(), kStaleSec / 2);
    GcSingleton second;
    EXPECT_EQ(Claim(second), UC::Status::InvalidParam());
}

TEST_F(UCPosixGcSingletonTest, HeartbeatKeepsClaimFromExpiring)
{
    GcSingleton first;
    ASSERT_EQ(Claim(first), UC::Status::OK());
    std::this_thread::sleep_for(std::chrono::seconds(kStaleSec + 1));
    GcSingleton second;
    EXPECT_EQ(Claim(second), UC::Status::InvalidParam());
}

TEST_F(UCPosixGcSingletonTest, DeletedClaimFileIsReportedLostAndNotRecreated)
{
    GcSingleton first;
    ASSERT_EQ(Claim(first), UC::Status::OK());
    EXPECT_FALSE(first.Lost());
    ASSERT_EQ(PosixFile{MembersDir() + "/" + first.Identity()}.Remove(), UC::Status::OK());
    std::this_thread::sleep_for(std::chrono::seconds(kHeartbeatSec * 2 + 1));
    EXPECT_TRUE(first.Lost());
    EXPECT_FALSE(MemberExists(first.Identity())) << "a lost claim must not be resurrected";
}

TEST_F(UCPosixGcSingletonTest, SweptHolderDoesNotResurrectItsFileNextToTheNewOwner)
{
    GcSingleton old;
    ASSERT_EQ(Claim(old), UC::Status::OK());
    ASSERT_EQ(PosixFile{MembersDir() + "/" + old.Identity()}.Remove(), UC::Status::OK());
    GcSingleton fresh;
    ASSERT_EQ(Claim(fresh), UC::Status::OK());
    EXPECT_FALSE(MemberExists(old.Identity()));

    std::this_thread::sleep_for(std::chrono::seconds(kHeartbeatSec * 2 + 1));
    EXPECT_TRUE(old.Lost());
    EXPECT_FALSE(MemberExists(old.Identity()));
    EXPECT_TRUE(MemberExists(fresh.Identity()));
    EXPECT_FALSE(fresh.Lost());
}

TEST_F(UCPosixGcSingletonTest, ReleasingALostClaimLeavesTheNewOwnerAlone)
{
    GcSingleton old;
    ASSERT_EQ(Claim(old), UC::Status::OK());
    ASSERT_EQ(PosixFile{MembersDir() + "/" + old.Identity()}.Remove(), UC::Status::OK());
    GcSingleton fresh;
    ASSERT_EQ(Claim(fresh), UC::Status::OK());
    std::this_thread::sleep_for(std::chrono::seconds(kHeartbeatSec * 2 + 1));
    ASSERT_TRUE(old.Lost());
    old.Release();
    EXPECT_TRUE(MemberExists(fresh.Identity()));
    EXPECT_FALSE(MemberExists(old.Identity()));
}

TEST_F(UCPosixGcSingletonTest, OrderlyReleaseIsNotReportedAsLost)
{
    GcSingleton first;
    ASSERT_EQ(Claim(first), UC::Status::OK());
    first.Release();
    EXPECT_FALSE(first.Lost());
    EXPECT_FALSE(MemberExists(first.Identity()));
}

TEST_F(UCPosixGcSingletonTest, AbandonedGateIsReclaimed)
{
    PosixFile gate{Backend() + ".ucm_gc.gate"};
    ASSERT_EQ(gate.MkDir(), UC::Status::OK());
    struct stat st{};
    ASSERT_EQ(stat((Backend() + ".ucm_gc.gate").c_str(), &st), 0);
    struct utimbuf times{};
    times.actime = st.st_atime;
    times.modtime = st.st_mtime - static_cast<time_t>(kStaleSec * 2);
    ASSERT_EQ(utime((Backend() + ".ucm_gc.gate").c_str(), &times), 0);

    GcSingleton singleton;
    EXPECT_EQ(Claim(singleton), UC::Status::OK());
}

TEST_F(UCPosixGcSingletonTest, SetupRejectsBadArguments)
{
    GcSingleton singleton;
    EXPECT_EQ(singleton.Setup("", kHeartbeatSec, kStaleSec), UC::Status::InvalidParam());
    EXPECT_EQ(singleton.Setup(Backend(), kHeartbeatSec, 0),
              UC::Status::InvalidParam());
}

TEST_F(UCPosixGcSingletonTest, BackendWithoutTrailingSlashIsAccepted)
{
    auto backend = Backend();
    ASSERT_FALSE(backend.empty());
    if (backend.back() == '/') { backend.pop_back(); }
    GcSingleton first;
    ASSERT_EQ(first.Setup(backend, kHeartbeatSec, kStaleSec), UC::Status::OK());
    GcSingleton second;
    EXPECT_EQ(Claim(second), UC::Status::InvalidParam());
}

TEST_F(UCPosixGcSingletonTest, RefreshTimeoutIsBoundedByTheStaleWindow)
{
    EXPECT_EQ(GcSingleton::RefreshTimeoutSec(60), 10u);
    EXPECT_EQ(GcSingleton::RefreshTimeoutSec(120), 20u);
    EXPECT_EQ(GcSingleton::RefreshTimeoutSec(3), 1u);
    EXPECT_EQ(GcSingleton::RefreshTimeoutSec(1), 1u);
    for (size_t stale : {1u, 2u, 3u, 6u, 60u, 600u}) {
        const auto timeout = GcSingleton::RefreshTimeoutSec(stale);
        EXPECT_GE(timeout, 1u) << stale;
        if (stale > 1) { EXPECT_LT(timeout, stale) << stale; }
    }
}

TEST_F(UCPosixGcSingletonTest, ClaimSurvivesWithoutAnyBackendManager)
{
    GcSingleton first;
    ASSERT_EQ(Claim(first), UC::Status::OK());
    std::this_thread::sleep_for(std::chrono::seconds(kStaleSec + 1));
    GcSingleton second;
    EXPECT_EQ(Claim(second), UC::Status::InvalidParam());
}
