#pragma once

// The single error domain of the codec layer.
//
// Every codec entry point (LZ, rANS, DGLZ, DGLZ2 and the umbrella dispatcher)
// reports failures through digamma::codec::Status. Codec error statuses map to
// the container's format-level errors (codec_invalid, codec_truncated,
// codec_corrupt) plus "unsupported" and "out of memory":
//
//   kOk          success
//   kInvalid     inconsistent parameters, header, table or size field
//   kTruncated   a read ran past the end of the payload
//   kCorrupt     the payload decodes but does not reconstruct the block
//   kUnsupported unknown codec id, version, flag or feature
//   kOutOfMemory an allocation failed
//
// The namespace-scoped aliases (rans::Status, dglz::Status, dglz2::Status)
// are the same type, so a status can travel between layers unchanged.
// std::error_code interoperability comes from the ADL bridge below.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <vector>

namespace digamma::codec {

enum class Status : std::uint8_t {
    kOk = 0,
    kInvalid = 1,
    kTruncated = 2,
    kCorrupt = 3,
    kUnsupported = 4,
    kOutOfMemory = 5,
};

static_assert(static_cast<std::uint8_t>(Status::kOk) == 0, "kOk must be the zero value");
static_assert(static_cast<std::uint8_t>(Status::kInvalid) == 1);
static_assert(static_cast<std::uint8_t>(Status::kTruncated) == 2);
static_assert(static_cast<std::uint8_t>(Status::kCorrupt) == 3);
static_assert(static_cast<std::uint8_t>(Status::kUnsupported) == 4);
static_assert(static_cast<std::uint8_t>(Status::kOutOfMemory) == 5);
static_assert(sizeof(Status) == 1, "Status is a one-byte wire-ish value");

[[nodiscard]] constexpr bool ok(Status status) noexcept {
    return status == Status::kOk;
}

[[nodiscard]] constexpr bool failed(Status status) noexcept {
    return status != Status::kOk;
}

// Stable machine-readable name ("ok", "invalid", "truncated", "corrupt",
// "unsupported", "out_of_memory").
[[nodiscard]] constexpr std::string_view to_string(Status status) noexcept {
    switch (status) {
        case Status::kOk:
            return "ok";
        case Status::kInvalid:
            return "invalid";
        case Status::kTruncated:
            return "truncated";
        case Status::kCorrupt:
            return "corrupt";
        case Status::kUnsupported:
            return "unsupported";
        case Status::kOutOfMemory:
            return "out_of_memory";
    }
    return "unknown";
}

// Human-readable one-line description.
[[nodiscard]] inline std::string message(Status status) {
    switch (status) {
        case Status::kOk:
            return "codec: ok";
        case Status::kInvalid:
            return "codec: invalid parameters or header";
        case Status::kTruncated:
            return "codec: truncated payload";
        case Status::kCorrupt:
            return "codec: corrupt payload";
        case Status::kUnsupported:
            return "codec: unsupported codec";
        case Status::kOutOfMemory:
            return "codec: out of memory";
    }
    return "codec: unknown status";
}

// std::error_code bridge: `std::error_code code = status;` works through ADL
// because make_error_code(Status) lives in this namespace.
class StatusCategory final : public std::error_category {
public:
    [[nodiscard]] const char* name() const noexcept override {
        return "digamma.codec";
    }
    // Returns only short literals (the machine-readable names): they fit the
    // small-string buffer of every supported standard library, so the noexcept
    // contract holds even under memory pressure. The longer human-readable
    // text stays in digamma::codec::message(Status).
    [[nodiscard]] std::string message(int condition) const noexcept override {
        return std::string(to_string(static_cast<Status>(condition)));
    }
};

[[nodiscard]] inline const std::error_category& status_category() noexcept {
    static const StatusCategory category;
    return category;
}

[[nodiscard]] inline std::error_code make_error_code(Status status) noexcept {
    return {static_cast<int>(status), status_category()};
}

// Common shape of a codec call that returns a byte buffer. A default-built
// Result is a failure (kInvalid) with empty bytes: every success is explicit.
struct Result {
    Status status = Status::kInvalid;
    std::vector<std::byte> bytes;

    [[nodiscard]] bool ok() const noexcept {
        return status == Status::kOk;
    }
};

}  // namespace digamma::codec

namespace std {

template <>
struct is_error_code_enum<digamma::codec::Status> : true_type {};

}  // namespace std
