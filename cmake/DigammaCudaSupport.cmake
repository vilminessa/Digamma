# Optional CUDA backend. The language is only enabled when requested, so a
# plain CPU build never needs nvcc.
#
# Host compiler notes (CUDA 12.9 on Windows, verified on this project):
#  * nvcc 12.9 officially supports Visual Studio 2017-2022 only. Building with
#    VS 2026's MSVC works, but needs nvcc's `-allow-unsupported-compiler`; the
#    flag is added below when MSVC_VERSION is 19.50 or newer.
#  * MSVC 14.52 (VS 2026 Build Tools) makes cudafe++ crash with an access
#    violation while parsing the host code. MSVC 14.50 (the toolset shipped
#    with VS 2026 Community) compiles the same sources fine, so a CUDA build
#    must run from a vcvars64 environment whose cl.exe is 14.50 or older (or
#    VS 2022). The CPU-only build is unaffected.
#  * The CUDA runtime is linked dynamically (CUDA::cudart), so the runtime
#    library selection is pinned to Shared to avoid mixing in cudart_static.

if(DIGAMMA_WITH_CUDA)
    # Locate nvcc before check_language(): with a VS 2026 host the compiler
    # identification probe already needs -allow-unsupported-compiler, and
    # check_language() runs in a nested project that does not inherit
    # CMAKE_CUDA_FLAGS. When CMAKE_CUDA_COMPILER is already set, check_language()
    # is a no-op and enable_language() runs the probe with the flag below.
    if(NOT CMAKE_CUDA_COMPILER)
        find_program(DIGAMMA_NVCC_EXECUTABLE nvcc)
        if(DIGAMMA_NVCC_EXECUTABLE)
            if(PROJECT_IS_TOP_LEVEL)
                # FORCE also replaces a stale NOTFOUND left by an earlier failed check.
                set(CMAKE_CUDA_COMPILER "${DIGAMMA_NVCC_EXECUTABLE}" CACHE FILEPATH "CUDA compiler" FORCE)
            else()
                # A plain variable is enough for check_language() and
                # enable_language(), and it leaves the host project's cache
                # alone (enable_language() itself still records the CUDA
                # compiler and its settings there).
                set(CMAKE_CUDA_COMPILER "${DIGAMMA_NVCC_EXECUTABLE}")
            endif()
        endif()
    endif()

    if(MSVC AND MSVC_VERSION GREATER_EQUAL 1950)
        # VS 2026 (MSVC 19.50+) is newer than what CUDA 12.9 claims to support.
        string(APPEND CMAKE_CUDA_FLAGS " -allow-unsupported-compiler")
    endif()

    include(CheckLanguage)
    check_language(CUDA)
    if(NOT CMAKE_CUDA_COMPILER)
        message(FATAL_ERROR
            "DIGAMMA_WITH_CUDA is ON but no CUDA compiler was found. "
            "Install CUDA or configure with -DDIGAMMA_WITH_CUDA=OFF.")
    endif()

    if(PROJECT_IS_TOP_LEVEL)
        # Top-level default only: an embedding project decides its own CUDA
        # architectures, and enable_language() provides a fallback when unset.
        set(CMAKE_CUDA_ARCHITECTURES 86 CACHE STRING
            "CUDA architectures to build for (86 = Ampere, e.g. RTX 3060)")
    endif()
    set(CMAKE_CUDA_STANDARD 20)
    set(CMAKE_CUDA_STANDARD_REQUIRED ON)
    set(CMAKE_CUDA_EXTENSIONS OFF)
    set(CMAKE_CUDA_RUNTIME_LIBRARY Shared)

    enable_language(CUDA)
endif()
