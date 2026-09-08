// SPDX-License-Identifier: MIT
// Tiny test harness: named cases, CHECK macros that throw, one case per process.
#pragma once

#include <functional>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>

namespace chipsim_test {

struct Failure : std::runtime_error {
    using std::runtime_error::runtime_error;
};

using CaseFn = std::function<void(const std::string& style)>;

inline std::map<std::string, CaseFn>& registry() {
    static std::map<std::string, CaseFn> cases;
    return cases;
}

struct Register {
    Register(const char* name, CaseFn fn) { registry()[name] = std::move(fn); }
};

}  // namespace chipsim_test

#define TEST_CASE(name)                                                             \
    static void test_##name(const std::string& style);                             \
    static chipsim_test::Register reg_##name(#name, test_##name);                  \
    static void test_##name([[maybe_unused]] const std::string& style)

#define CHECK(cond)                                                                 \
    do {                                                                            \
        if (!(cond))                                                                \
            throw chipsim_test::Failure(std::string(__FILE__ ":") +                 \
                                        std::to_string(__LINE__) + ": " #cond);     \
    } while (0)

#define CHECK_EQ(actual, expected)                                                  \
    do {                                                                            \
        const auto a_ = (actual);                                                   \
        const auto e_ = (expected);                                                 \
        if (!(a_ == e_)) {                                                          \
            std::ostringstream os_;                                                 \
            os_ << __FILE__ ":" << __LINE__ << ": " #actual " == " << std::hex      \
                << "0x" << +a_ << ", expected 0x" << +e_ << std::dec << " (" << +a_ \
                << " vs " << +e_ << ")";                                            \
            throw chipsim_test::Failure(os_.str());                                 \
        }                                                                           \
    } while (0)
