// Unit tests for the internal error mapping helpers (src/core/error_map.hpp).

#include "error_map.hpp"

#include "digamma/codec/status.hpp"
#include "digamma/core/errors.hpp"
#include "digamma/core/resources.hpp"
#include "test.hpp"

using digamma::codec::Status;
using digamma::core::CoreError;
using digamma::core::ResourceError;
using digamma::core::detail::codec_status;
using digamma::core::detail::resource_status;

TEST(codec_status_ok_is_success) {
    // Regression: kOk used to produce a failed status saying "codec: ok".
    const digamma::core::Status status = codec_status(Status::kOk);
    REQUIRE(status.ok());
    REQUIRE(status.message().empty());
    REQUIRE(codec_status(Status::kOk, "some context").ok());
}

TEST(codec_status_maps_failures) {
    const digamma::core::Status invalid = codec_status(Status::kInvalid, "params");
    REQUIRE_EQ(invalid.code(), CoreError::kCodecError);
    REQUIRE(invalid.message().find("params") != std::string::npos);

    REQUIRE_EQ(codec_status(Status::kTruncated).code(), CoreError::kCodecError);
    REQUIRE_EQ(codec_status(Status::kCorrupt).code(), CoreError::kCodecError);
    REQUIRE_EQ(codec_status(Status::kUnsupported).code(), CoreError::kCodecError);

    // Out of memory keeps its own core code instead of becoming a codec error.
    REQUIRE_EQ(codec_status(Status::kOutOfMemory).code(), CoreError::kOutOfMemory);
}

TEST(resource_status_maps_out_of_memory) {
    REQUIRE_EQ(resource_status(ResourceError::kOutOfMemory).code(), CoreError::kOutOfMemory);
    REQUIRE_EQ(resource_status(ResourceError::kNotAvailable).code(), CoreError::kUnsupportedEntry);
    REQUIRE_EQ(resource_status(ResourceError::kInvalidArgument).code(), CoreError::kInvalidArgument);
    REQUIRE_EQ(resource_status(ResourceError::kDeviceError).code(), CoreError::kIoError);
}

TEST(resource_status_ok_is_success) {
    // Regression: kOk used to produce a failed status saying "resources: ok".
    const digamma::core::Status status = resource_status(ResourceError::kOk);
    REQUIRE(status.ok());
    REQUIRE(status.message().empty());
}

TEST(format_status_maps_out_of_memory) {
    using digamma::core::detail::format_status;
    using digamma::format::FormatError;

    REQUIRE_EQ(format_status(FormatError::kOutOfMemory).code(), CoreError::kOutOfMemory);
    REQUIRE_EQ(format_status(FormatError::kBadMagic).code(), CoreError::kFormatError);
    REQUIRE_EQ(format_status(FormatError::kIoError).code(), CoreError::kFormatError);
}
