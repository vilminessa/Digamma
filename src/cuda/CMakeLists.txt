# CUDA backend. This directory is only added when DIGAMMA_WITH_CUDA is ON, so
# the CPU build never needs nvcc or the CUDA headers.
#
# `-allow-unsupported-compiler` is added by cmake/DigammaCudaSupport.cmake when
# the MSVC host is newer than what CUDA 12.9 officially supports (see the
# comment there). The CUDA sources are compiled by nvcc; the .cpp files are
# plain host code built by the C++ compiler.

find_package(CUDAToolkit REQUIRED)

set(DIGAMMA_CUDA_SOURCES
    buffer.cpp
    dglz2_backend.cpp
    dglz2_block_backend.cpp
    dglz2_parse_backend.cpp
    device.cpp
    lz_decide.cpp
    lz_match.cpp
    lz_parse.cpp
    rans.cpp
    rans_backend.cpp
    rans_lit.cpp
    resources.cpp
    kernels/checksum.cu
    kernels/lz_decide.cu
    kernels/lz_find_best.cu
    kernels/lz_match.cu
    kernels/lz_parse.cu
    kernels/rans_decode.cu
    kernels/rans_decode_lit.cu
    kernels/rans_encode.cu
    kernels/rans_encode_lit.cu
    kernels/rans_model.cu
    kernels/rans_reconstruct.cu)

add_library(digamma_cuda OBJECT ${DIGAMMA_CUDA_SOURCES})

target_include_directories(digamma_cuda PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${DIGAMMA_GENERATED_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}")

# CUDA::cudart propagates through digamma_core to the CLI and the tests, which
# is where the actual link happens (an OBJECT library does not link).
target_link_libraries(digamma_cuda PUBLIC CUDA::cudart)

# The CUDA sources are C++20 as well (the project standard is only set when
# Digamma is the top-level project, so targets state what they need).
target_compile_features(digamma_cuda PRIVATE cxx_std_20)

# digamma_set_warnings() passes MSVC flags that nvcc does not understand as
# CUDA options, so the same policy is applied per language here: host flags go
# through -Xcompiler for .cu files.
if(MSVC)
    target_compile_options(digamma_cuda PRIVATE
        "$<$<COMPILE_LANGUAGE:CXX>:/W4;/permissive-;/utf-8;/EHsc>"
        "$<$<COMPILE_LANGUAGE:CUDA>:-Xcompiler=/W4,/permissive-,/utf-8,/EHsc>")
    if(DIGAMMA_WARNINGS_AS_ERRORS)
        target_compile_options(digamma_cuda PRIVATE
            "$<$<COMPILE_LANGUAGE:CXX>:/WX>"
            "$<$<COMPILE_LANGUAGE:CUDA>:-Xcompiler=/WX>")
    endif()
else()
    target_compile_options(digamma_cuda PRIVATE
        "$<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra;-Wconversion>"
        "$<$<COMPILE_LANGUAGE:CUDA>:-Xcompiler=-Wall,-Wextra,-Wconversion>")
    if(DIGAMMA_WARNINGS_AS_ERRORS)
        target_compile_options(digamma_cuda PRIVATE
            "$<$<COMPILE_LANGUAGE:CXX>:-Werror>"
            "$<$<COMPILE_LANGUAGE:CUDA>:-Xcompiler=-Werror>")
    endif()
endif()
