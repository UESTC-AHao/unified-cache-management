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
#ifndef UNIFIEDCACHE_POSIX_STORE_CC_GCD_GC_PARSE_UTILS_H
#define UNIFIEDCACHE_POSIX_STORE_CC_GCD_GC_PARSE_UTILS_H

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <string>
#include "status/status.h"

// Scalar parsers for ucm-gc's command line.
//
// Modelled on the DramPool daemon's parse_utils.h but deliberately not shared with it: ucm-gc
// is a standalone binary and should not take a dependency on another store module for something
// this small, nor be exposed to that module's refactors. These are stateless pure functions, so
// the duplication costs nothing to maintain.
//
// Every parser rejects what strtoull/strtod would otherwise wave through -- an empty string, a
// leading '-' on an unsigned target, a value that consumed no characters, trailing garbage
// ("64MB"), range overflow, and non-finite doubles. A silently truncated parse here becomes a
// wrong capacity threshold at runtime, which is far harder to notice than a startup error.
namespace UC::PosixStore::Gcd {

inline std::string Trim(const std::string& value)
{
    const auto begin = value.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) { return ""; }
    const auto end = value.find_last_not_of(" \t\r\n");
    return value.substr(begin, end - begin + 1);
}

inline std::string ToLower(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char character) {
        return static_cast<char>(std::tolower(character));
    });
    return value;
}

inline Status ParseUint64(const std::string& value, std::uint64_t& output)
{
    if (value.empty() || value.front() == '-') {
        return Status::InvalidParam("expected an unsigned integer");
    }
    char* end = nullptr;
    errno = 0;
    const auto number = std::strtoull(value.c_str(), &end, 10);
    if (errno == ERANGE) { return Status::InvalidParam("value is out of range"); }
    if (end == value.c_str() || *end != '\0') {
        return Status::InvalidParam("expected an unsigned integer");
    }
    output = static_cast<std::uint64_t>(number);
    return Status::OK();
}

inline Status ParseSize(const std::string& value, std::size_t& output)
{
    std::uint64_t number = 0;
    auto status = ParseUint64(value, number);
    if (status.Failure()) { return status; }
    if (number > std::numeric_limits<std::size_t>::max()) {
        return Status::InvalidParam("value is out of range");
    }
    output = static_cast<std::size_t>(number);
    return Status::OK();
}

inline Status ParseDouble(const std::string& value, double& output)
{
    if (value.empty()) { return Status::InvalidParam("expected a finite number"); }
    char* end = nullptr;
    errno = 0;
    const auto number = std::strtod(value.c_str(), &end);
    if (errno == ERANGE || end == value.c_str() || *end != '\0' || !std::isfinite(number)) {
        return Status::InvalidParam("expected a finite number");
    }
    output = number;
    return Status::OK();
}

inline Status ParseBool(const std::string& value, bool& output)
{
    const auto normalized = ToLower(value);
    if (normalized == "true" || normalized == "yes" || normalized == "on" || normalized == "1") {
        output = true;
        return Status::OK();
    }
    if (normalized == "false" || normalized == "no" || normalized == "off" || normalized == "0") {
        output = false;
        return Status::OK();
    }
    return Status::InvalidParam("expected a boolean (true/false)");
}

}  // namespace UC::PosixStore::Gcd

#endif
