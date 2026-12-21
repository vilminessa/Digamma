# Consumer integration tests: the same program is built once against an
# installed package (find_package) and once against the source tree
# (add_subdirectory with the embedding defaults).
set(DIGAMMA_CONSUMER_DRIVER "${CMAKE_CURRENT_SOURCE_DIR}/run.cmake")

# find_package needs an install tree; with DIGAMMA_INSTALL=OFF there is
# nothing to consume.
set(DIGAMMA_CONSUMER_MODES)
if(DIGAMMA_INSTALL)
    list(APPEND DIGAMMA_CONSUMER_MODES find_package)
endif()
list(APPEND DIGAMMA_CONSUMER_MODES add_subdirectory)

foreach(mode IN LISTS DIGAMMA_CONSUMER_MODES)
    add_test(NAME consumer.${mode}
             COMMAND "${CMAKE_COMMAND}"
                     "-DMODE=${mode}"
                     "-DCONSUMER_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
                     "-DDIGAMMA_SOURCE_DIR=${PROJECT_SOURCE_DIR}"
                     "-DDIGAMMA_BUILD_DIR=${PROJECT_BINARY_DIR}"
                     "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/${mode}"
                     "-DCONFIG=$<CONFIG>"
                     "-DGENERATOR=${CMAKE_GENERATOR}"
                     "-DGENERATOR_PLATFORM=${CMAKE_GENERATOR_PLATFORM}"
                     "-DGENERATOR_TOOLSET=${CMAKE_GENERATOR_TOOLSET}"
                     "-DCXX_COMPILER=${CMAKE_CXX_COMPILER}"
                     "-DMAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
                     -P "${DIGAMMA_CONSUMER_DRIVER}")
endforeach()
