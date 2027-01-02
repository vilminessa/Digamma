add_subdirectory(lz)
add_subdirectory(rans)
add_subdirectory(dglz)
add_subdirectory(dglz2)
add_subdirectory(dglz3)
add_subdirectory(media)
add_subdirectory(stream)
add_subdirectory(api)

# Codec micro-benchmarks (bench/, zone B): Release only, never part of a unit
# test binary. Registered here because the root build files are frozen.
if(CMAKE_BUILD_TYPE STREQUAL "Release" OR CMAKE_CONFIGURATION_TYPES)
    add_subdirectory("${PROJECT_SOURCE_DIR}/bench" bench_codec)
endif()
