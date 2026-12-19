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
#include "gc_meta.h"
#include <cerrno>
#include <cstdlib>
#include <map>
#include <sys/stat.h>
#include <unistd.h>
#include <climits>
#include <random>
#include "logger/logger.h"
#include "posix_file.h"

namespace UC::PosixStore {

namespace {

constexpr const char* kMetaName = ".ucm_gc.meta";
constexpr const char* kMetaVersion = "1";
constexpr size_t kMaxMetaBytes = 64 * 1024;
constexpr size_t kMaxShardBytes = 5;

std::string Trim(const std::string& text)
{
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) { return {}; }
    const auto end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

// Deliberately kept local rather than taken from GcClock in gc_liveness.h: that header reaches
// BackendManager and the thread pool, which this leaf has no business depending on.
std::string LocalHostName()
{
    char buffer[HOST_NAME_MAX + 1] = {};
    if (gethostname(buffer, sizeof(buffer) - 1) != 0) { return "unknown"; }
    std::string name{buffer};
    for (auto& c : name) {
        if (c == '/' || c == '.') { c = '_'; }
    }
    return name.empty() ? "unknown" : name;
}

uint32_t Nonce()
{
    std::random_device rd;
    return std::uniform_int_distribution<uint32_t>{}(rd);
}

std::string Serialize(const GcMeta& meta)
{
    return fmt::format(
        "# UCM Posix store layout metadata, published by a worker for ucm-gc.\n"
        "# Rewritten on every worker start; holds layout facts only, never GC policy.\n"
        "version={}\n"
        "block_size={}\n"
        "data_dir_shard_bytes={}\n",
        kMetaVersion, meta.blockSize, meta.dataDirShardBytes);
}

std::map<std::string, std::string> Parse(const std::string& content)
{
    std::map<std::string, std::string> entries;
    size_t begin = 0;
    while (begin < content.size()) {
        auto end = content.find('\n', begin);
        if (end == std::string::npos) { end = content.size(); }
        const auto line = Trim(content.substr(begin, end - begin));
        begin = end + 1;
        if (line.empty() || line.front() == '#') { continue; }
        const auto sep = line.find('=');
        if (sep == std::string::npos) { continue; }
        entries[Trim(line.substr(0, sep))] = Trim(line.substr(sep + 1));
    }
    return entries;
}

// A missing, blank, negative, non-numeric or trailing-garbage value is a hard error rather than
// a default: every one of these would silently rescale the daemon's capacity threshold.
Status ReadNumber(const std::map<std::string, std::string>& entries, const std::string& key,
                  const std::string& path, size_t& out)
{
    const auto iter = entries.find(key);
    if (iter == entries.end()) {
        return Status::InvalidParam("GC metadata({}) has no '{}' entry", path, key);
    }
    const auto& text = iter->second;
    if (text.empty() || text.front() == '-') {
        return Status::InvalidParam("GC metadata({}) has an invalid '{}' value({})", path, key,
                                    text);
    }
    char* end = nullptr;
    errno = 0;
    const auto number = std::strtoull(text.c_str(), &end, 10);
    if (errno == ERANGE || end == text.c_str() || *end != '\0') {
        return Status::InvalidParam("GC metadata({}) has an invalid '{}' value({})", path, key,
                                    text);
    }
    out = static_cast<size_t>(number);
    return Status::OK();
}

// Writes through a uniquely named temporary and renames it over the target, so a reader never
// observes a half-written file and concurrent workers cannot interleave their writes. The name
// carries host, pid and a nonce so two writers never share a temporary.
Status PublishOne(const std::string& backend, const std::string& payload)
{
    const auto target = GcMeta::PathOf(backend);
    const auto tmpPath = fmt::format("{}.tmp.{}.{}.{:08x}", target, LocalHostName(),
                                     static_cast<long>(getpid()), Nonce());
    PosixFile tmp{tmpPath};
    auto s = tmp.Open(PosixFile::OpenFlag::CREATE | PosixFile::OpenFlag::EXCL |
                      PosixFile::OpenFlag::WRITE_ONLY);
    if (s.Failure()) { return s; }
    s = tmp.Write(payload.data(), payload.size(), 0);
    if (s.Success()) { s = tmp.Sync(); }
    tmp.Close();
    if (s.Failure()) {
        PosixFile{tmpPath}.Remove();
        return s;
    }
    s = tmp.Rename(target);
    if (s.Failure()) {
        PosixFile{tmpPath}.Remove();
        return s;
    }
    return Status::OK();
}

}  // namespace

std::string GcMeta::PathOf(const std::string& backend) { return backend + kMetaName; }

bool GcMeta::ShouldPublish(const Config& config)
{
    return config.deviceId >= 0 && config.blockSize > 0;
}

void GcMeta::Publish(const Config& config, const std::vector<std::string>& backends)
{
    if (!ShouldPublish(config)) { return; }
    // The block size is taken exactly as this store received it, with no arithmetic. Pipelines
    // rewrite it on the way in (YuanRong packs objects, Compress shrinks shards), so this value
    // is the only one that matches the files actually on disk. Recomputing it anywhere else
    // means duplicating every pipeline's rewrite, which is how the Python-side publisher came
    // to report pre-compression sizes.
    const GcMeta meta{config.blockSize, config.dataDirShardBytes};
    const auto payload = Serialize(meta);
    for (const auto& backend : backends) {
        auto s = PublishOne(backend, payload);
        if (s.Failure()) {
            UC_WARN("Failed({}) to publish GC metadata({}). ucm-gc cannot start on this backend "
                    "until a worker publishes it.",
                    s, PathOf(backend));
            continue;
        }
        UC_INFO("Published GC metadata({}): block_size={}, data_dir_shard_bytes={}.",
                PathOf(backend), meta.blockSize, meta.dataDirShardBytes);
    }
}

Expected<GcMeta> GcMeta::Read(const std::string& backend)
{
    const auto path = PathOf(backend);
    struct stat st{};
    if (stat(path.c_str(), &st) != 0) {
        auto eno = errno;
        if (eno == ENOENT) { return Status::NotFound(); }
        return Status::OsApiError(std::to_string(eno));
    }
    if (st.st_size <= 0 || static_cast<size_t>(st.st_size) > kMaxMetaBytes) {
        return Status::InvalidParam("GC metadata({}) has an unexpected size({} bytes)", path,
                                    static_cast<long long>(st.st_size));
    }

    PosixFile file{path};
    auto s = file.Open(PosixFile::OpenFlag::READ_ONLY);
    if (s.Failure()) { return s; }
    std::string content(static_cast<size_t>(st.st_size), '\0');
    s = file.Read(content.data(), content.size(), 0);
    file.Close();
    if (s.Failure()) { return s; }

    const auto entries = Parse(content);
    const auto version = entries.find("version");
    if (version == entries.end()) {
        return Status::InvalidParam("GC metadata({}) has no 'version' entry", path);
    }
    // An unknown version means a newer store wrote a layout this binary cannot interpret.
    // Guessing would be worse than refusing.
    if (version->second != kMetaVersion) {
        return Status::InvalidParam(
            "GC metadata({}) has version({}), but this build only understands version({}); "
            "use a matching ucm-gc build",
            path, version->second, kMetaVersion);
    }

    GcMeta meta;
    s = ReadNumber(entries, "block_size", path, meta.blockSize);
    if (s.Failure()) { return s; }
    s = ReadNumber(entries, "data_dir_shard_bytes", path, meta.dataDirShardBytes);
    if (s.Failure()) { return s; }
    if (meta.blockSize == 0) {
        return Status::InvalidParam("GC metadata({}) has block_size=0", path);
    }
    if (meta.dataDirShardBytes > kMaxShardBytes) {
        return Status::InvalidParam("GC metadata({}) has data_dir_shard_bytes({}), max is {}",
                                    path, meta.dataDirShardBytes, kMaxShardBytes);
    }
    return meta;
}

}  // namespace UC::PosixStore
