/**
 * MIT License
 *
 * Copyright (c) 2026 Huawei Technologies Co., Ltd. All rights reserved.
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
#include "gcd/gc_metrics_server.h"
#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include "gcd/gc_launch_config.h"

using namespace UC::PosixStore;
using namespace UC::PosixStore::Gcd;

namespace {
GcProcessSample TwoTargets()
{
    GcProcessSample sample;
    sample.root = "/data/ucm/";
    sample.identity = "own.host.42.deadbeef";
    sample.startTimeSeconds = 1700000000.0;

    GcTargetSample fa;
    fa.backend = "/data/ucm/fawa_fa/";
    fa.blockSize = 1048576;
    fa.stats.sampled = true;
    fa.stats.usedBytes = 2.0e9;
    fa.stats.capacityBytes = 3.0e9;
    fa.stats.usageRatio = 2.0 / 3.0;
    fa.stats.running = true;
    fa.stats.lastIntervalRemovedFiles = 12;
    fa.stats.removedFilesTotal = 345;
    fa.stats.keptChangedFilesTotal = 6;
    fa.stats.roundsTotal = 7;
    fa.stats.taskTimeoutsTotal = 1;
    fa.stats.lastCheckTimestampSeconds = 1700000100.0;

    GcTargetSample wa;
    wa.backend = "/data/ucm/fawa_wa/";
    wa.blockSize = 2097152;
    sample.targets = {fa, wa};
    return sample;
}

bool Contains(const std::string& text, const std::string& needle)
{
    return text.find(needle) != std::string::npos;
}

std::string Request(uint16_t port, const std::string& method, const std::string& path)
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { return {}; }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        ::close(fd);
        return {};
    }
    const auto request = method + " " + path + " HTTP/1.1\r\nHost: localhost\r\n\r\n";
    ::send(fd, request.data(), request.size(), MSG_NOSIGNAL);
    std::string response;
    char buffer[4096];
    for (;;) {
        const auto received = ::recv(fd, buffer, sizeof(buffer), 0);
        if (received <= 0) { break; }
        response.append(buffer, static_cast<size_t>(received));
    }
    ::close(fd);
    return response;
}

uint16_t StartOnFreePort(GcMetricsServer& server, GcMetricsServer::Collect collect)
{
    for (uint16_t port = 39400; port < 39600; ++port) {
        if (server.Start("127.0.0.1", port, collect).Success()) { return port; }
    }
    return 0;
}
}

TEST(UCPosixGcMetricsTest, RendersTheUcmNamespaceWithHelpAndType)
{
    const auto text = RenderPrometheus(TwoTargets());
    EXPECT_TRUE(Contains(text, "# TYPE ucm:posix_gc_running gauge\n")) << text;
    EXPECT_TRUE(Contains(text, "# TYPE ucm:posix_gc_removed_files_total counter\n")) << text;
    EXPECT_TRUE(Contains(text, "# HELP ucm:posix_store_usage_ratio ")) << text;
    EXPECT_TRUE(Contains(text, "ucm:posix_gc_up{root=\"/data/ucm/\",identity=\"own.host.42."
                               "deadbeef\"} 1\n"))
        << text;
    EXPECT_TRUE(Contains(text, "ucm:posix_gc_targets{root=\"/data/ucm/\"} 2\n")) << text;
}

TEST(UCPosixGcMetricsTest, LabelsEverySeriesWithItsTarget)
{
    const auto text = RenderPrometheus(TwoTargets());
    const std::string fa = "{root=\"/data/ucm/\",backend=\"/data/ucm/fawa_fa/\"}";
    const std::string wa = "{root=\"/data/ucm/\",backend=\"/data/ucm/fawa_wa/\"}";
    EXPECT_TRUE(Contains(text, "ucm:posix_gc_running" + fa + " 1\n")) << text;
    EXPECT_TRUE(Contains(text, "ucm:posix_gc_running" + wa + " 0\n")) << text;
    EXPECT_TRUE(Contains(text, "ucm:posix_gc_cycle_removed_files" + fa + " 12\n")) << text;
    EXPECT_TRUE(Contains(text, "ucm:posix_gc_removed_files_total" + fa + " 345\n")) << text;
    EXPECT_TRUE(Contains(text, "ucm:posix_gc_kept_changed_files_total" + fa + " 6\n")) << text;
    EXPECT_TRUE(Contains(text, "ucm:posix_gc_rounds_total" + fa + " 7\n")) << text;
    EXPECT_TRUE(Contains(text, "ucm:posix_gc_task_timeouts_total" + fa + " 1\n")) << text;
    EXPECT_TRUE(Contains(text, "ucm:posix_gc_block_size_bytes" + wa + " 2097152\n")) << text;
    EXPECT_TRUE(Contains(text, "ucm:posix_store_capacity_bytes" + fa + " 3000000000\n")) << text;
}

TEST(UCPosixGcMetricsTest, OmitsUsageUntilTheFirstSampling)
{
    const auto text = RenderPrometheus(TwoTargets());
    const std::string wa = "backend=\"/data/ucm/fawa_wa/\"";
    for (const auto* name :
         {"posix_store_used_bytes", "posix_store_capacity_bytes", "posix_store_usage_ratio"}) {
        EXPECT_FALSE(Contains(text, std::string("ucm:") + name + "{root=\"/data/ucm/\"," + wa))
            << name << "\n"
            << text;
    }
    EXPECT_TRUE(Contains(text, "ucm:posix_gc_running{root=\"/data/ucm/\"," + wa)) << text;
}

TEST(UCPosixGcMetricsTest, EscapesLabelValues)
{
    GcProcessSample sample;
    sample.root = "/odd\"dir\\with\nnewline/";
    const auto text = RenderPrometheus(sample);
    EXPECT_TRUE(Contains(text, "root=\"/odd\\\"dir\\\\with\\nnewline/\"")) << text;
}

TEST(UCPosixGcMetricsTest, PortZeroDisablesTheServer)
{
    GcMetricsServer server;
    EXPECT_EQ(server.Start("127.0.0.1", 0, [] { return GcProcessSample{}; }), UC::Status::OK());
    EXPECT_EQ(server.BoundPort(), 0);
}

TEST(UCPosixGcMetricsTest, ServesMetricsAndHealth)
{
    GcMetricsServer server;
    const auto port = StartOnFreePort(server, [] { return TwoTargets(); });
    ASSERT_NE(port, 0);
    EXPECT_EQ(server.BoundPort(), port);

    const auto metrics = Request(port, "GET", "/metrics");
    EXPECT_TRUE(Contains(metrics, "HTTP/1.1 200 OK")) << metrics;
    EXPECT_TRUE(Contains(metrics, "Content-Type: text/plain; version=0.0.4")) << metrics;
    EXPECT_TRUE(Contains(metrics, "ucm:posix_gc_up{")) << metrics;

    EXPECT_TRUE(Contains(Request(port, "GET", "/metrics?x=1"), "200 OK"));
    EXPECT_TRUE(Contains(Request(port, "GET", "/health"), "200 OK"));
    EXPECT_TRUE(Contains(Request(port, "GET", "/nope"), "404 Not Found"));
    EXPECT_TRUE(Contains(Request(port, "POST", "/metrics"), "405 Method Not Allowed"));
    server.Stop();
}

TEST(UCPosixGcMetricsTest, CollectsFreshValuesOnEveryScrape)
{
    GcMetricsServer server;
    int scrapes = 0;
    const auto port = StartOnFreePort(server, [&scrapes] {
        GcProcessSample sample;
        sample.root = "/r/";
        sample.targets.resize(static_cast<size_t>(++scrapes));
        return sample;
    });
    ASSERT_NE(port, 0);
    EXPECT_TRUE(Contains(Request(port, "GET", "/metrics"), "ucm:posix_gc_targets{root=\"/r/\"} 1"));
    EXPECT_TRUE(Contains(Request(port, "GET", "/metrics"), "ucm:posix_gc_targets{root=\"/r/\"} 2"));
}

TEST(UCPosixGcMetricsTest, PortClashFailsInsteadOfSilentlyServingNothing)
{
    GcMetricsServer first;
    const auto port = StartOnFreePort(first, [] { return GcProcessSample{}; });
    ASSERT_NE(port, 0);
    GcMetricsServer second;
    const auto s = second.Start("127.0.0.1", port, [] { return GcProcessSample{}; });
    EXPECT_EQ(s, UC::Status::OsApiError()) << s.ToString();
    EXPECT_NE(s.ToString().find("--metrics-port"), std::string::npos) << s.ToString();
}

TEST(UCPosixGcMetricsTest, StopIsIdempotent)
{
    GcMetricsServer server;
    ASSERT_NE(StartOnFreePort(server, [] { return GcProcessSample{}; }), 0);
    server.Stop();
    server.Stop();
}
