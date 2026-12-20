# Compression layer. LZ parsing, rANS entropy coding and their DGLZ assembly
# live in their own subdirectories so they can be developed in parallel.
add_subdirectory(lz)
add_subdirectory(rans)
add_subdirectory(dglz)
add_subdirectory(dglz2)

# Aggregate the codec objects into a real static library: object files do
# not propagate through an INTERFACE library, so wrapping them there would
# silently drop the symbols from the final link.
add_library(digamma_codec STATIC
    $<TARGET_OBJECTS:digamma_codec_lz>
    $<TARGET_OBJECTS:digamma_codec_rans>
    $<TARGET_OBJECTS:digamma_codec_dglz>
    $<TARGET_OBJECTS:digamma_codec_dglz2>)
target_include_directories(digamma_codec PUBLIC
    "${PROJECT_SOURCE_DIR}/include"
    "${DIGAMMA_GENERATED_DIR}")
