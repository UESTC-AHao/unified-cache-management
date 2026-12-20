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
#include "gc_metrics_server.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <exception>
#include <fmt/format.h>
#include <limits>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>
#include "logger/logger.h"

namespace UC::PosixStore::Gcd {
namespace {
constexpr int kListenBacklog = 16;
constexpr std::size_t kMaxRequestBytes = 8192;
constexpr auto kIoPollInterval = std::chrono::milliseconds(100);
constexpr auto kClientRequestTimeout = std::chrono::seconds(2);
constexpr std::string_view kHeaderTerminator = "\r\n\r\n";

int PollTimeout(std::chrono::steady_clock::duration duration)
{
    return static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(duration).count());
}

std::string EscapeLabel(const std::string& value)
{
    std::string out;
    out.reserve(value.size());
    for (const char c : value) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"': out += "\\\""; break;
            case '\n': out += "\\n"; break;
            default: out += c;
        }
    }
    return out;
}

std::string Value(double v)
{
    if (v != v) { return "NaN"; }
    if (v == std::numeric_limits<double>::infinity()) { return "+Inf"; }
    if (v == -std::numeric_limits<double>::infinity()) { return "-Inf"; }
    return fmt::format("{:.17g}", v);
}

class Writer {
public:
    void Family(const char* name, const char* type, const char* help)
    {
        out_ += fmt::format("# HELP ucm:{} {}\n# TYPE ucm:{} {}\n", name, help, name, type);
    }
    void Sample(const char* name, const std::string& labels, double value)
    {
        out_ += fmt::format("ucm:{}{{{}}} {}\n", name, labels, Value(value));
    }
    std::string Take() { return std::move(out_); }

private:
    std::string out_;
};

int CreateListenSocket(const std::string& host, uint16_t port)
{
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    addrinfo* addresses = nullptr;
    const auto service = std::to_string(port);
    const char* node = host.empty() ? nullptr : host.c_str();
    if (::getaddrinfo(node, service.c_str(), &hints, &addresses) != 0) { return -1; }

    int listenSocket = -1;
    for (auto* address = addresses; address != nullptr; address = address->ai_next) {
        const int fd = ::socket(address->ai_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK,
                                address->ai_protocol);
        if (fd < 0) { continue; }
        int reuseAddress = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuseAddress, sizeof(reuseAddress));
        if (::bind(fd, address->ai_addr, address->ai_addrlen) == 0 &&
            ::listen(fd, kListenBacklog) == 0) {
            listenSocket = fd;
            break;
        }
        ::close(fd);
    }
    ::freeaddrinfo(addresses);
    return listenSocket;
}

uint16_t LocalPort(int fd)
{
    sockaddr_storage address{};
    socklen_t length = sizeof(address);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) != 0) { return 0; }
    if (address.ss_family == AF_INET) {
        return ntohs(reinterpret_cast<sockaddr_in*>(&address)->sin_port);
    }
    if (address.ss_family == AF_INET6) {
        return ntohs(reinterpret_cast<sockaddr_in6*>(&address)->sin6_port);
    }
    return 0;
}

bool WaitUntilWritable(int fd, std::chrono::steady_clock::time_point deadline,
                       const std::atomic_bool& stopping)
{
    while (!stopping.load(std::memory_order_acquire)) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) { return false; }
        pollfd event{fd, POLLOUT, 0};
        const auto wait = std::min<std::chrono::steady_clock::duration>(kIoPollInterval,
                                                                        deadline - now);
        const int ready = ::poll(&event, 1, PollTimeout(wait));
        if (ready > 0) { return (event.revents & POLLOUT) != 0; }
        if (ready < 0 && errno != EINTR) { return false; }
    }
    return false;
}

void SendAll(int fd, std::string_view data, const std::atomic_bool& stopping)
{
    const auto deadline = std::chrono::steady_clock::now() + kClientRequestTimeout;
    while (!data.empty()) {
        const auto sent = ::send(fd, data.data(), data.size(), MSG_NOSIGNAL);
        if (sent > 0) {
            data.remove_prefix(static_cast<std::size_t>(sent));
            continue;
        }
        if (sent < 0 && errno == EINTR) { continue; }
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
            WaitUntilWritable(fd, deadline, stopping)) {
            continue;
        }
        return;
    }
}

std::string Response(const char* status, const char* contentType, const std::string& body)
{
    return fmt::format(
        "HTTP/1.1 {}\r\nContent-Type: {}\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
        status, contentType, body.size(), body);
}

std::pair<std::string_view, std::string_view> RequestTarget(std::string_view request)
{
    const auto line = request.substr(0, request.find("\r\n"));
    const auto methodEnd = line.find(' ');
    if (methodEnd == std::string_view::npos) { return {}; }
    const auto pathEnd = line.find(' ', methodEnd + 1);
    if (pathEnd == std::string_view::npos) { return {}; }
    auto path = line.substr(methodEnd + 1, pathEnd - methodEnd - 1);
    path = path.substr(0, path.find('?'));
    return {line.substr(0, methodEnd), path};
}
}

std::string RenderPrometheus(const GcProcessSample& sample)
{
    Writer w;
    const auto root = EscapeLabel(sample.root);
    const auto process = fmt::format("root=\"{}\"", root);

    w.Family("posix_gc_up", "gauge",
             "1 while ucm-gc holds the directory claim and serves its targets");
    w.Sample("posix_gc_up", fmt::format("{},identity=\"{}\"", process,
                                        EscapeLabel(sample.identity)),
             1.0);
    w.Family("posix_gc_start_time_seconds", "gauge", "Unix time ucm-gc started");
    w.Sample("posix_gc_start_time_seconds", process, sample.startTimeSeconds);
    w.Family("posix_gc_targets", "gauge", "Directories this ucm-gc reclaims from");
    w.Sample("posix_gc_targets", process, static_cast<double>(sample.targets.size()));

    struct Series {
        const char* name;
        const char* type;
        const char* help;
        double (*get)(const GcTargetSample&);
        bool needsSampling;
    };
    static const Series kSeries[] = {
        {"posix_store_used_bytes", "gauge",
         "Estimated logical Posix Store usage in bytes from GC sampling",
         [](const GcTargetSample& t) { return t.stats.usedBytes; }, true},
        {"posix_store_capacity_bytes", "gauge",
         "Logical Posix Store capacity in bytes, from ucm-gc --capacity-gb",
         [](const GcTargetSample& t) { return t.stats.capacityBytes; }, true},
        {"posix_store_usage_ratio", "gauge", "Estimated logical Posix Store usage ratio",
         [](const GcTargetSample& t) { return t.stats.usageRatio; }, true},
        {"posix_gc_running", "gauge",
         "Posix garbage collection state, where 1 is running and 0 is idle",
         [](const GcTargetSample& t) { return t.stats.running ? 1.0 : 0.0; }, false},
        {"posix_gc_cycle_removed_files", "gauge",
         "Files removed by the Posix GC check of the latest interval, 0 if none ran",
         [](const GcTargetSample& t) {
             return static_cast<double>(t.stats.lastIntervalRemovedFiles);
         },
         false},
        {"posix_gc_removed_files_total", "counter",
         "Files removed by Posix GC since ucm-gc started",
         [](const GcTargetSample& t) { return static_cast<double>(t.stats.removedFilesTotal); },
         false},
        {"posix_gc_kept_changed_files_total", "counter",
         "Picked victims kept because their mtime changed before deletion",
         [](const GcTargetSample& t) {
             return static_cast<double>(t.stats.keptChangedFilesTotal);
         },
         false},
        {"posix_gc_rounds_total", "counter", "Posix GC reclaim rounds since ucm-gc started",
         [](const GcTargetSample& t) { return static_cast<double>(t.stats.roundsTotal); },
         false},
        {"posix_gc_task_timeouts_total", "counter",
         "Posix GC shard tasks that exceeded --task-timeout-ms",
         [](const GcTargetSample& t) { return static_cast<double>(t.stats.taskTimeoutsTotal); },
         false},
        {"posix_gc_last_check_timestamp_seconds", "gauge",
         "Unix time the latest Posix GC check finished; stops advancing if GC is stuck",
         [](const GcTargetSample& t) { return t.stats.lastCheckTimestampSeconds; }, false},
        {"posix_gc_block_size_bytes", "gauge", "Block size the target reclaims by",
         [](const GcTargetSample& t) { return static_cast<double>(t.blockSize); }, false},
    };
    for (const auto& series : kSeries) {
        w.Family(series.name, series.type, series.help);
        for (const auto& target : sample.targets) {
            if (series.needsSampling && !target.stats.sampled) { continue; }
            w.Sample(series.name,
                     fmt::format("{},backend=\"{}\"", process, EscapeLabel(target.backend)),
                     series.get(target));
        }
    }
    return w.Take();
}

GcMetricsServer::~GcMetricsServer() { Stop(); }

Status GcMetricsServer::Start(const std::string& host, uint16_t port, Collect collect)
{
    if (port == 0) {
        UC_INFO_UNLIMITED("ucm-gc metrics endpoint is disabled (--metrics-port 0).");
        return Status::OK();
    }
    if (!collect) { return Status::InvalidParam("no metrics collector"); }
    const int fd = CreateListenSocket(host, port);
    if (fd < 0) {
        return Status::OsApiError(fmt::format(
            "failed to listen on {}:{} for metrics (errno {}); pick another --metrics-port or "
            "set it to 0 to disable",
            host.empty() ? "*" : host, port, errno));
    }
    collect_ = std::move(collect);
    listenSocket_ = fd;
    boundPort_ = LocalPort(fd);
    stopping_.store(false, std::memory_order_release);
    try {
        worker_ = std::thread(&GcMetricsServer::Run, this);
    } catch (const std::exception& error) {
        stopping_.store(true, std::memory_order_release);
        ::close(listenSocket_);
        listenSocket_ = -1;
        return Status::Error(fmt::format("failed to start metrics server: {}", error.what()));
    }
    UC_INFO_UNLIMITED("ucm-gc metrics served on http://{}:{}/metrics.",
                      host.empty() ? "0.0.0.0" : host, boundPort_);
    return Status::OK();
}

void GcMetricsServer::Stop() noexcept
{
    if (!worker_.joinable()) { return; }
    stopping_.store(true, std::memory_order_release);
    worker_.join();
    ::close(listenSocket_);
    listenSocket_ = -1;
    boundPort_ = 0;
}

void GcMetricsServer::Run() noexcept
{
    while (!stopping_.load(std::memory_order_acquire)) {
        pollfd event{listenSocket_, POLLIN, 0};
        const int ready = ::poll(&event, 1, PollTimeout(kIoPollInterval));
        if (ready < 0) {
            if (errno == EINTR) { continue; }
            UC_ERROR_UNLIMITED("ucm-gc metrics server poll failed, errno={}", errno);
            break;
        }
        if (ready == 0 || (event.revents & POLLIN) == 0) { continue; }
        while (!stopping_.load(std::memory_order_acquire)) {
            const int client =
                ::accept4(listenSocket_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (client < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) { break; }
                if (errno == EINTR) { continue; }
                UC_WARN("ucm-gc metrics server accept failed, errno={}", errno);
                break;
            }
            HandleClient(client);
            ::close(client);
        }
    }
}

void GcMetricsServer::HandleClient(int clientSocket) noexcept
{
    std::string request;
    request.reserve(1024);
    const auto deadline = std::chrono::steady_clock::now() + kClientRequestTimeout;
    while (request.find(kHeaderTerminator) == std::string::npos) {
        if (stopping_.load(std::memory_order_acquire) || request.size() >= kMaxRequestBytes) {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) { return; }
        pollfd event{clientSocket, POLLIN, 0};
        const auto wait = std::min<std::chrono::steady_clock::duration>(kIoPollInterval,
                                                                        deadline - now);
        const int ready = ::poll(&event, 1, PollTimeout(wait));
        if (ready < 0) {
            if (errno == EINTR) { continue; }
            return;
        }
        if (ready == 0) { continue; }
        if ((event.revents & POLLIN) == 0) { return; }
        char buffer[1024];
        const auto capacity = std::min(sizeof(buffer), kMaxRequestBytes - request.size());
        const auto received = ::recv(clientSocket, buffer, capacity, 0);
        if (received > 0) {
            request.append(buffer, static_cast<std::size_t>(received));
            continue;
        }
        if (received < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            continue;
        }
        return;
    }

    const auto [method, path] = RequestTarget(request);
    std::string response;
    if (method != "GET") {
        response = Response("405 Method Not Allowed", "text/plain", "method not allowed\n");
    } else if (path == "/metrics") {
        std::string body;
        try {
            body = RenderPrometheus(collect_());
        } catch (const std::exception& error) {
            UC_WARN("ucm-gc metrics collection failed: {}", error.what());
            response = Response("500 Internal Server Error", "text/plain", "collect failed\n");
        }
        if (response.empty()) {
            response = Response("200 OK", "text/plain; version=0.0.4; charset=utf-8", body);
        }
    } else if (path == "/health") {
        response = Response("200 OK", "text/plain", "OK");
    } else {
        response = Response("404 Not Found", "text/plain", "not found\n");
    }
    SendAll(clientSocket, response, stopping_);
}
}
