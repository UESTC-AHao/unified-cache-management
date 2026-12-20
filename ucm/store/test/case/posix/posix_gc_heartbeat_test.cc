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
#include "posix/cc/gc_liveness.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <gtest/gtest.h>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace UC::Test {
using UC::PosixStore::GcHeartbeat;

namespace {
struct TouchProbe {
    std::atomic<int> calls{0};
    std::atomic<bool> throwOnTouch{false};
    std::atomic<bool> release{true};
    std::mutex mtx;
    std::condition_variable cv;
    UC::Status result{UC::Status::OK()};
    std::mutex resultMtx;

    void SetResult(UC::Status s)
    {
        std::lock_guard<std::mutex> lock(resultMtx);
        result = std::move(s);
    }
    UC::Status Result()
    {
        std::lock_guard<std::mutex> lock(resultMtx);
        return result;
    }
    void Block() { release.store(false); }
    void Release()
    {
        {
            std::lock_guard<std::mutex> lock(mtx);
            release.store(true);
        }
        cv.notify_all();
    }
};

GcHeartbeat::TouchFn MakeTouch(const std::shared_ptr<TouchProbe>& probe)
{
    return [probe](const std::string&) {
        probe->calls.fetch_add(1);
        if (probe->throwOnTouch.load()) { throw std::runtime_error("touch failed"); }
        std::unique_lock<std::mutex> lock(probe->mtx);
        probe->cv.wait(lock, [&] { return probe->release.load(); });
        return probe->Result();
    };
}

bool WaitFor(const std::function<bool()>& pred, std::chrono::milliseconds limit)
{
    const auto end = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < end) {
        if (pred()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return pred();
}
}

TEST(UCPosixGcHeartbeatTest, TouchesRepeatedlyWhileRunning)
{
    auto probe = std::make_shared<TouchProbe>();
    GcHeartbeat heartbeat;
    heartbeat.Setup("claim", 1, 5, {}, MakeTouch(probe));
    ASSERT_EQ(heartbeat.Start(), UC::Status::OK());
    EXPECT_TRUE(WaitFor([&] { return probe->calls.load() >= 3; }, std::chrono::seconds(6)));
    heartbeat.Stop();
}

TEST(UCPosixGcHeartbeatTest, BlockedTouchNeverHasMoreThanOneAttemptInFlight)
{
    auto probe = std::make_shared<TouchProbe>();
    probe->Block();
    GcHeartbeat heartbeat;
    heartbeat.Setup("claim", 1, 1, {}, MakeTouch(probe));
    ASSERT_EQ(heartbeat.Start(), UC::Status::OK());
    std::this_thread::sleep_for(std::chrono::seconds(5));
    EXPECT_EQ(probe->calls.load(), 1) << "ticks must be skipped while one touch is blocked";
    heartbeat.Stop();
    probe->Release();
}

TEST(UCPosixGcHeartbeatTest, ResumesAfterTheBlockedTouchReturns)
{
    auto probe = std::make_shared<TouchProbe>();
    probe->Block();
    GcHeartbeat heartbeat;
    heartbeat.Setup("claim", 1, 1, {}, MakeTouch(probe));
    ASSERT_EQ(heartbeat.Start(), UC::Status::OK());
    std::this_thread::sleep_for(std::chrono::seconds(3));
    ASSERT_EQ(probe->calls.load(), 1);
    probe->Release();
    EXPECT_TRUE(WaitFor([&] { return probe->calls.load() >= 3; }, std::chrono::seconds(6)));
    heartbeat.Stop();
}

TEST(UCPosixGcHeartbeatTest, StopReturnsPromptlyWhileATouchIsBlocked)
{
    auto probe = std::make_shared<TouchProbe>();
    probe->Block();
    GcHeartbeat heartbeat;
    heartbeat.Setup("claim", 1, 30, {}, MakeTouch(probe));
    ASSERT_EQ(heartbeat.Start(), UC::Status::OK());
    ASSERT_TRUE(WaitFor([&] { return probe->calls.load() >= 1; }, std::chrono::seconds(4)));

    const auto begin = std::chrono::steady_clock::now();
    heartbeat.Stop();
    const auto took = std::chrono::steady_clock::now() - begin;
    EXPECT_LT(std::chrono::duration_cast<std::chrono::seconds>(took).count(), 3);
    probe->Release();
}

TEST(UCPosixGcHeartbeatTest, FailedTouchesDoNotStopTheHeartbeat)
{
    auto probe = std::make_shared<TouchProbe>();
    probe->SetResult(UC::Status::OsApiError("5"));
    GcHeartbeat heartbeat;
    heartbeat.Setup("claim", 1, 5, {}, MakeTouch(probe));
    ASSERT_EQ(heartbeat.Start(), UC::Status::OK());
    ASSERT_TRUE(WaitFor([&] { return probe->calls.load() >= 3; }, std::chrono::seconds(6)));
    probe->SetResult(UC::Status::OK());
    const auto before = probe->calls.load();
    EXPECT_TRUE(WaitFor([&] { return probe->calls.load() > before + 1; }, std::chrono::seconds(6)));
    heartbeat.Stop();
}

TEST(UCPosixGcHeartbeatTest, MissingFileIsReportedAsLostAndEndsTheLoop)
{
    auto probe = std::make_shared<TouchProbe>();
    probe->SetResult(UC::Status::NotFound());
    GcHeartbeat heartbeat;
    heartbeat.Setup("claim", 1, 5, {}, MakeTouch(probe));
    EXPECT_FALSE(heartbeat.Lost());
    ASSERT_EQ(heartbeat.Start(), UC::Status::OK());
    ASSERT_TRUE(WaitFor([&] { return heartbeat.Lost(); }, std::chrono::seconds(4)));
    std::this_thread::sleep_for(std::chrono::seconds(3));
    EXPECT_EQ(probe->calls.load(), 1) << "the loop must end instead of touching a lost claim";
    heartbeat.Stop();
    EXPECT_TRUE(heartbeat.Lost()) << "Lost() stays latched after Stop";
}

TEST(UCPosixGcHeartbeatTest, StopBeforeTheTouchReturnsIsNotALoss)
{
    auto probe = std::make_shared<TouchProbe>();
    probe->Block();
    probe->SetResult(UC::Status::NotFound());
    GcHeartbeat heartbeat;
    heartbeat.Setup("claim", 1, 30, {}, MakeTouch(probe));
    ASSERT_EQ(heartbeat.Start(), UC::Status::OK());
    ASSERT_TRUE(WaitFor([&] { return probe->calls.load() >= 1; }, std::chrono::seconds(4)));
    heartbeat.Stop();
    probe->Release();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_FALSE(heartbeat.Lost());
}

TEST(UCPosixGcHeartbeatTest, LostIsClearedByTheNextStart)
{
    auto probe = std::make_shared<TouchProbe>();
    probe->SetResult(UC::Status::NotFound());
    GcHeartbeat heartbeat;
    heartbeat.Setup("claim", 1, 5, {}, MakeTouch(probe));
    ASSERT_EQ(heartbeat.Start(), UC::Status::OK());
    ASSERT_TRUE(WaitFor([&] { return heartbeat.Lost(); }, std::chrono::seconds(4)));
    heartbeat.Stop();
    probe->SetResult(UC::Status::OK());
    ASSERT_EQ(heartbeat.Start(), UC::Status::OK());
    EXPECT_FALSE(heartbeat.Lost());
    heartbeat.Stop();
}

TEST(UCPosixGcHeartbeatTest, ThrowingTouchIsContainedAndTheHeartbeatContinues)
{
    auto probe = std::make_shared<TouchProbe>();
    probe->throwOnTouch.store(true);
    GcHeartbeat heartbeat;
    heartbeat.Setup("claim", 1, 5, {}, MakeTouch(probe));
    ASSERT_EQ(heartbeat.Start(), UC::Status::OK());
    EXPECT_TRUE(WaitFor([&] { return probe->calls.load() >= 3; }, std::chrono::seconds(6)))
        << "a throwing touch must not be treated as still in flight";
    EXPECT_FALSE(heartbeat.Lost());
    heartbeat.Stop();
}

TEST(UCPosixGcHeartbeatTest, StopIsIdempotentAndSafeBeforeStart)
{
    GcHeartbeat never;
    never.Stop();
    never.Stop();

    auto probe = std::make_shared<TouchProbe>();
    GcHeartbeat heartbeat;
    heartbeat.Setup("claim", 1, 5, {}, MakeTouch(probe));
    ASSERT_EQ(heartbeat.Start(), UC::Status::OK());
    heartbeat.Stop();
    heartbeat.Stop();
}
}
