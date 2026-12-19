#pragma once

// Minimal header-only test harness: TEST(name) registers a test, REQUIRE and
// REQUIRE_EQ abort the current test on failure. test_main.cpp runs them all.

#include <exception>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace digamma::test {

struct TestCase {
    std::string_view name;
    void (*function)();
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> tests;
    return tests;
}

class Failure : public std::exception {
public:
    explicit Failure(std::string message) : message_(std::move(message)) {}

    const char* what() const noexcept override {
        return message_.c_str();
    }

private:
    std::string message_;
};

struct Registrar {
    Registrar(std::string_view name, void (*function)()) {
        registry().push_back({name, function});
    }
};

inline void fail(const char* file, int line, std::string_view expression, std::string_view detail = {}) {
    std::ostringstream stream;
    stream << file << ':' << line << ": " << expression;
    if (!detail.empty()) {
        stream << " (" << detail << ')';
    }
    throw Failure(stream.str());
}

template <typename T>
std::string describe(const T& value) {
    if constexpr (std::is_enum_v<T>) {
        return std::to_string(static_cast<long long>(static_cast<std::underlying_type_t<T>>(value)));
    } else if constexpr (requires(std::ostream& stream, const T& item) { stream << item; }) {
        std::ostringstream stream;
        stream << value;
        return stream.str();
    } else {
        return "<unprintable>";
    }
}

template <typename Actual, typename Expected>
void require_equal(const Actual& actual, const Expected& expected, const char* file, int line,
                   const char* expression) {
    if (!(actual == expected)) {
        std::ostringstream detail;
        detail << "actual: " << describe(actual) << ", expected: " << describe(expected);
        fail(file, line, expression, detail.str());
    }
}

}  // namespace digamma::test

#define TEST(name)                                                                                 \
    static void name();                                                                            \
    [[maybe_unused]] static const ::digamma::test::Registrar name##_registrar(#name, &name);        \
    static void name()

#define REQUIRE(condition)                                                                         \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            ::digamma::test::fail(__FILE__, __LINE__, #condition);                                  \
        }                                                                                          \
    } while (false)

#define REQUIRE_EQ(actual, expected)                                                               \
    ::digamma::test::require_equal((actual), (expected), __FILE__, __LINE__, #actual " == " #expected)
