# Compression layer. LZ parsing, rANS entropy coding and their DGLZ assembly
# live in their own subdirectories so they can be developed in parallel.

# Adding Digamma to the same build tree twice would fail on the duplicate
# targets below; the alias is the marker that this tree is already built.
if(TARGET Digamma::codec)
    return()
endif()

add_subdirectory(lz)
add_subdirectory(rans)
add_subdirectory(dglz)
add_subdirectory(dglz2)
add_subdirectory(dglz3)
add_subdirectory(media)
add_subdirectory(stream)

# Aggregate the codec objects into a real static library: object files do
# not propagate through an INTERFACE library, so wrapping them there would
# silently drop the symbols from the final link.
add_library(digamma_codec STATIC
    $<TARGET_OBJECTS:digamma_codec_lz>
    $<TARGET_OBJECTS:digamma_codec_rans>
    $<TARGET_OBJECTS:digamma_codec_dglz>
    $<TARGET_OBJECTS:digamma_codec_dglz2>
    $<TARGET_OBJECTS:digamma_codec_dglz3>
    $<TARGET_OBJECTS:digamma_codec_media>
    $<TARGET_OBJECTS:digamma_codec_stream>)
# GNUInstallDirs is only included when Digamma installs (or is top-level), so
# the install interface falls back to the conventional "include" directory.
if(CMAKE_INSTALL_INCLUDEDIR)
    set(DIGAMMA_CODEC_INSTALL_INCLUDEDIR "${CMAKE_INSTALL_INCLUDEDIR}")
else()
    set(DIGAMMA_CODEC_INSTALL_INCLUDEDIR "include")
endif()
target_include_directories(digamma_codec PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
    "$<BUILD_INTERFACE:${DIGAMMA_GENERATED_DIR}>"
    "$<INSTALL_INTERFACE:${DIGAMMA_CODEC_INSTALL_INCLUDEDIR}>")
target_compile_features(digamma_codec PUBLIC cxx_std_20)

# Exported as Digamma::codec; the alias makes the same name usable when
# Digamma is embedded with add_subdirectory().
set_target_properties(digamma_codec PROPERTIES EXPORT_NAME codec)
add_library(Digamma::codec ALIAS digamma_codec)

# The codec must not rely on a global CMAKE_CXX_STANDARD: when Digamma is a
# subproject the embedding project decides the standard of the whole tree, so
# every codec target states its own requirement. The OBJECT libraries are
# compiled on their own and do not inherit from digamma_codec.
foreach(codec_object_target
        digamma_codec_lz
        digamma_codec_rans
        digamma_codec_dglz
        digamma_codec_dglz2
        digamma_codec_dglz3
        digamma_codec_media
        digamma_codec_stream)
    target_compile_features(${codec_object_target} PRIVATE cxx_std_20)
endforeach()
