#pragma once

// Internal helpers that translate the error domains of the neighbouring
// modules into digamma::core::Status. Not part of the public API.

#include <string>
#include <string_view>
#include <utility>

#include "digamma/codec/status.hpp"
#include "digamma/core/errors.hpp"
#include "digamma/core/resources.hpp"
#include "digamma/format/errors.hpp"
#include "digamma/fs/file_io.hpp"

namespace digamma::core::detail {

inline Status format_status(format::FormatError error, std::string_view what = {}) {
    std::string message;
    if (!what.empty()) {
        message.append(what).append(": ");
    }
    message.append("format: ").append(format::to_string(error));
    // An allocation failure is not malformed input: keep it distinguishable.
    const CoreError code =
        error == format::FormatError::kOutOfMemory ? CoreError::kOutOfMemory : CoreError::kFormatError;
    return Status(code, std::move(message));
}

inline Status codec_status(codec::Status status, std::string_view what = {}) {
    if (status == codec::Status::kOk) {
        return {};  // success is not an error: never produce a "codec: ok" failure
    }
    std::string message;
    if (!what.empty()) {
        message.append(what).append(": ");
    }
    CoreError code = CoreError::kCodecError;
    switch (status) {
        case codec::Status::kOk:
            break;  // handled above
        case codec::Status::kInvalid:
            message.append("codec: invalid parameters or header");
            break;
        case codec::Status::kTruncated:
            message.append("codec: truncated payload");
            break;
        case codec::Status::kCorrupt:
            message.append("codec: corrupt payload");
            break;
        case codec::Status::kUnsupported:
            message.append("codec: unsupported codec");
            break;
        case codec::Status::kOutOfMemory:
            message.append("codec: out of memory");
            code = CoreError::kOutOfMemory;
            break;
    }
    return Status(code, std::move(message));
}

inline Status io_status(const fs::IoStatus& status, std::string_view what = {}) {
    std::string message;
    if (!what.empty()) {
        message.append(what).append(": ");
    }
    message.append(status.message.empty() ? "i/o error" : status.message);
    return Status(CoreError::kIoError, std::move(message));
}

// Maps a resource error onto the core error domain: unavailable/unsupported
// hardware or exhausted memory/budget/device failures become kInvalidArgument
// (the request cannot be satisfied as asked), keeping the resource detail in
// the message.
inline Status resource_status(ResourceError error) {
    CoreError code = CoreError::kInvalidArgument;
    switch (error) {
        case ResourceError::kOk:
            return {};  // success carries no message
        case ResourceError::kInvalidArgument:
            code = CoreError::kInvalidArgument;
            break;
        case ResourceError::kNotAvailable:
        case ResourceError::kUnsupported:
            code = CoreError::kInvalidArgument;
            break;
        case ResourceError::kOutOfMemory:
            code = CoreError::kOutOfMemory;
            break;
        case ResourceError::kDeviceError:
        case ResourceError::kPermissionDenied:
            code = CoreError::kIoError;
            break;
    }
    return Status(code, std::string("resources: ") + to_string(error));
}

}  // namespace digamma::core::detail
