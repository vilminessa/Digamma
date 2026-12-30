cmake_minimum_required(VERSION 3.28)

# Adding Digamma twice to the same build tree (two add_subdirectory calls, or a
# second copy of the project) would create duplicate targets. The codec alias is
# the marker that the tree is already part of this build.
if(TARGET Digamma::codec)
    message(STATUS "Digamma is already part of this build tree; skipping the repeated add_subdirectory")
    return()
endif()

project(Digamma VERSION 0.1.0 LANGUAGES CXX)

# The module directory is appended, never prepended, and every module carries a
# Digamma prefix, so a host project's Options.cmake/Warnings.cmake cannot be
# picked up by us and ours cannot be picked up by the host.
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(DigammaOptions)
include(DigammaCudaSupport)
include(DigammaWarnings)

# GNUInstallDirs defines CMAKE_INSTALL_* (and overrides them from the host
# project), so it is only needed when Digamma is allowed to influence install
# paths: a top-level build or an embedded build with install rules enabled.
if(DIGAMMA_INSTALL OR PROJECT_IS_TOP_LEVEL)
    include(GNUInstallDirs)
endif()

if(DIGAMMA_BUILD_CLI AND NOT DIGAMMA_BUILD_ARCHIVER)
    message(FATAL_ERROR "DIGAMMA_BUILD_CLI requires DIGAMMA_BUILD_ARCHIVER (the CLI links digamma_core)")
endif()
if(DIGAMMA_BUILD_TESTS AND NOT DIGAMMA_BUILD_ARCHIVER)
    message(FATAL_ERROR "DIGAMMA_BUILD_TESTS requires DIGAMMA_BUILD_ARCHIVER (the test suite links digamma_core)")
endif()
if(DIGAMMA_BUILD_FUZZ AND NOT DIGAMMA_BUILD_TESTS)
    message(WARNING
        "DIGAMMA_BUILD_FUZZ is ON but DIGAMMA_BUILD_TESTS is OFF: "
        "the fuzz harnesses are part of the test suite and will not be built")
endif()

if(PROJECT_IS_TOP_LEVEL)
    # Building Digamma itself: these settings are global for the whole tree.
    # As a subproject they would leak into the embedding project, so targets
    # carry what they need instead (target_compile_features, target properties).
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
endif()

# Generated headers (digamma/version.hpp, digamma/config.hpp) live in the
# build tree. The directory is relative to this project, so it stays inside
# the embedding project's build tree when Digamma is added as a subproject.
set(DIGAMMA_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/include/digamma/version.hpp.in"
    "${DIGAMMA_GENERATED_DIR}/digamma/version.hpp"
    @ONLY)

# Capability macros (DIGAMMA_HAS_CUDA / DIGAMMA_HAS_NVML) for
# digamma/config.hpp. NVML belongs to the NVIDIA stack, so both follow the
# CUDA option; the NVML backend itself is not implemented yet.
if(DIGAMMA_WITH_CUDA)
    set(DIGAMMA_HAS_CUDA 1)
    set(DIGAMMA_HAS_NVML 1)
else()
    set(DIGAMMA_HAS_CUDA 0)
    set(DIGAMMA_HAS_NVML 0)
endif()
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/include/digamma/config.hpp.in"
    "${DIGAMMA_GENERATED_DIR}/digamma/config.hpp"
    @ONLY)

# The codec library is the embeddable product and is always built.
add_subdirectory(src/codec)

if(DIGAMMA_BUILD_ARCHIVER)
    # Every src/* subdirectory owns its CMakeLists.txt and declares an OBJECT
    # library, so separate contributors can work in parallel without touching
    # the same file.
    add_subdirectory(src/core)
    add_subdirectory(src/format)
    add_subdirectory(src/fs)
    add_subdirectory(src/util)
    if(DIGAMMA_WITH_CUDA)
        add_subdirectory(src/cuda)
    endif()

    # Aggregate library: the objects of every layer are collected here so the
    # CLI and the tests link a single target.
    add_library(digamma_core STATIC)
    target_include_directories(digamma_core PUBLIC
        "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
        "$<BUILD_INTERFACE:${DIGAMMA_GENERATED_DIR}>")
    target_link_libraries(digamma_core PUBLIC
        digamma_core_objects
        digamma_format
        digamma_codec
        digamma_fs
        digamma_util)
    if(WIN32)
        target_link_libraries(digamma_core PUBLIC advapi32)
    endif()
    # The archiver targets must compile as C++20 even when the embedding
    # project sets an older CMAKE_CXX_STANDARD (the codec targets state the
    # same requirement on their own).
    target_compile_features(digamma_core PUBLIC cxx_std_20)
    if(DIGAMMA_WITH_CUDA)
        target_link_libraries(digamma_core PUBLIC digamma_cuda)
    endif()

    if(DIGAMMA_BUILD_CLI)
        add_subdirectory(src/cli)
    endif()
endif()

if(DIGAMMA_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

if(DIGAMMA_INSTALL)
    install(TARGETS digamma_codec
        EXPORT DigammaTargets
        ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
        LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")

    # The public headers are not self-contained: several of them include
    # headers from digamma/codec/detail (for example dglz/dglz.hpp includes
    # detail/lz/header.hpp). The detail tree is therefore installed as well,
    # but it remains internal API and may change without notice.
    install(DIRECTORY include/digamma/codec
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/digamma"
        FILES_MATCHING PATTERN "*.hpp")

    install(FILES "${DIGAMMA_GENERATED_DIR}/digamma/version.hpp"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/digamma")

    # The whole docs tree is installed under DOCDIR/docs so the relative links
    # between the documents (and from README.md, which points at docs/...) keep
    # working in the installed package.
    install(DIRECTORY docs/
        DESTINATION "${CMAKE_INSTALL_DOCDIR}/docs"
        FILES_MATCHING PATTERN "*.md")
    install(FILES LICENSE README.md CONTRIBUTING.md CHANGELOG.md THIRD_PARTY_NOTICES.md
        DESTINATION "${CMAKE_INSTALL_DOCDIR}")
    # Referenced by the docs (bench methodology and the corpus manifest).
    install(FILES bench/README.md bench/corpora.json
        DESTINATION "${CMAKE_INSTALL_DOCDIR}/bench")

    install(EXPORT DigammaTargets
        NAMESPACE Digamma::
        FILE DigammaTargets.cmake
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/Digamma")

    include(CMakePackageConfigHelpers)
    configure_package_config_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/DigammaConfig.cmake.in"
        "${CMAKE_CURRENT_BINARY_DIR}/DigammaConfig.cmake"
        INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/Digamma")
    write_basic_package_version_file(
        "${CMAKE_CURRENT_BINARY_DIR}/DigammaConfigVersion.cmake"
        VERSION "${PROJECT_VERSION}"
        COMPATIBILITY SameMinorVersion)

    install(FILES
        "${CMAKE_CURRENT_BINARY_DIR}/DigammaConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/DigammaConfigVersion.cmake"
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/Digamma")
endif()
