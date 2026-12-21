cmake_minimum_required(VERSION 3.28)
project(digamma_consumer_add_subdirectory LANGUAGES CXX)

if(NOT DEFINED DIGAMMA_SOURCE_DIR)
    message(FATAL_ERROR "DIGAMMA_SOURCE_DIR must point at the Digamma source tree")
endif()
if(NOT DEFINED DIGAMMA_EXPECTED_VERSION_STRING)
    message(FATAL_ERROR "DIGAMMA_EXPECTED_VERSION_STRING must be provided by the parent build")
endif()

# Embedding defaults are not forced here: the point of this test is to verify
# that Digamma itself defaults to codec-only when it is not the top-level
# project. The values are checked right after add_subdirectory().
add_subdirectory("${DIGAMMA_SOURCE_DIR}" digamma)

foreach(embedding_default
        DIGAMMA_BUILD_ARCHIVER
        DIGAMMA_BUILD_CLI
        DIGAMMA_BUILD_TESTS
        DIGAMMA_INSTALL)
    if(${embedding_default})
        message(FATAL_ERROR
            "embedding default broken: ${embedding_default} must be OFF when "
            "Digamma is added with add_subdirectory()")
    endif()
endforeach()

add_executable(consumer ../main.cpp)
target_link_libraries(consumer PRIVATE Digamma::codec)
target_compile_definitions(consumer PRIVATE
    "DIGAMMA_EXPECTED_VERSION_STRING=\"${DIGAMMA_EXPECTED_VERSION_STRING}\"")

enable_testing()
add_test(NAME consumer COMMAND consumer)
