# Public codec API tests: umbrella consumer, header hygiene, exception
# freedom, ABI values and the dispatcher.
set(DIGAMMA_PUBLIC_CODEC_HEADERS
    digamma/codec/status.hpp
    digamma/codec/dglz.hpp
    digamma/codec/stream.hpp
    digamma/codec/dglz/common.hpp
    digamma/codec/dglz/dglz.hpp
    digamma/codec/dglz/params.hpp
    digamma/codec/dglz/backend.hpp
    digamma/codec/dglz2/common.hpp
    digamma/codec/dglz2/dglz2.hpp
    digamma/codec/dglz2/params.hpp
    digamma/codec/media/media.hpp
    digamma/codec/rans/common.hpp
    digamma/codec/rans/codec.hpp
    digamma/codec/lz/common.hpp)

# One translation unit per public header: each must compile on its own.
set(DIGAMMA_CODEC_HYGIENE_SOURCES)
foreach(header IN LISTS DIGAMMA_PUBLIC_CODEC_HEADERS)
    string(MAKE_C_IDENTIFIER "${header}" name)
    set(source "${CMAKE_CURRENT_BINARY_DIR}/hygiene_${name}.cpp")
    file(WRITE "${source}" "#include \"${header}\"\n")
    list(APPEND DIGAMMA_CODEC_HYGIENE_SOURCES "${source}")
endforeach()

add_executable(digamma_codec_api_test
    api_test.cpp
    ${DIGAMMA_CODEC_HYGIENE_SOURCES})
target_include_directories(digamma_codec_api_test PRIVATE "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(digamma_codec_api_test PRIVATE
    digamma_core digamma_codec_dglz digamma_codec_dglz2 digamma_test_support)
digamma_set_warnings(digamma_codec_api_test)

add_test(NAME unit.codec.api COMMAND digamma_codec_api_test)
