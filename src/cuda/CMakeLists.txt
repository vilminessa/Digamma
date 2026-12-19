# CUDA backend. This directory is only added when DIGAMMA_WITH_CUDA is ON.
set(DIGAMMA_CUDA_SOURCES)

# Append new sources here, for example:
# list(APPEND DIGAMMA_CUDA_SOURCES rans.cu)

if(NOT DIGAMMA_CUDA_SOURCES)
    # Keeps the OBJECT target valid while the directory is still empty.
    set(DIGAMMA_CUDA_PLACEHOLDER "${CMAKE_CURRENT_BINARY_DIR}/placeholder.cpp")
    file(WRITE "${DIGAMMA_CUDA_PLACEHOLDER}" "namespace digamma::cuda::detail { void placeholder() {} }\n")
    list(APPEND DIGAMMA_CUDA_SOURCES "${DIGAMMA_CUDA_PLACEHOLDER}")
endif()

add_library(digamma_cuda OBJECT ${DIGAMMA_CUDA_SOURCES})
target_include_directories(digamma_cuda PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
    "${DIGAMMA_GENERATED_DIR}")
digamma_set_warnings(digamma_cuda)
