#include <exception>
#include <iostream>

#include "test.hpp"

int main() {
    const auto& tests = digamma::test::registry();
    int failed = 0;

    for (const auto& test : tests) {
        try {
            test.function();
            std::cout << "[ OK ] " << test.name << '\n';
        } catch (const std::exception& error) {
            ++failed;
            std::cout << "[ FAILED ] " << test.name << "\n  " << error.what() << '\n';
        } catch (...) {
            ++failed;
            std::cout << "[ FAILED ] " << test.name << "\n  unknown exception\n";
        }
    }

    std::cout << '\n' << tests.size() << " test(s) run, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
