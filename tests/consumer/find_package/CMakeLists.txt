cmake_minimum_required(VERSION 3.28)
project(digamma_consumer_find_package LANGUAGES CXX)

# Consumes the installed package: the prefix comes from CMAKE_PREFIX_PATH.
find_package(Digamma 0.1 CONFIG REQUIRED)

add_executable(consumer ../main.cpp)
target_link_libraries(consumer PRIVATE Digamma::codec)

enable_testing()
add_test(NAME consumer COMMAND consumer)
