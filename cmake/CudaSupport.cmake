# Optional CUDA backend. The language is only enabled when requested, so a
# plain CPU build never needs nvcc.

if(DIGAMMA_WITH_CUDA)
    include(CheckLanguage)
    check_language(CUDA)
    if(NOT CMAKE_CUDA_COMPILER)
        message(FATAL_ERROR
            "DIGAMMA_WITH_CUDA is ON but no CUDA compiler was found. "
            "Install CUDA or configure with -DDIGAMMA_WITH_CUDA=OFF.")
    endif()

    set(CMAKE_CUDA_ARCHITECTURES 86 CACHE STRING
        "CUDA architectures to build for (86 = Ampere, e.g. RTX 3060)")
    set(CMAKE_CUDA_STANDARD 20)
    set(CMAKE_CUDA_STANDARD_REQUIRED ON)
    set(CMAKE_CUDA_EXTENSIONS OFF)

    enable_language(CUDA)
endif()
