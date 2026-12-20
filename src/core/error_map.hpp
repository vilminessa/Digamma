#pragma once

// Internal helpers that translate the error domains of the neighbouring
// modules into digamma::core::Status. Not part of the public API.

#include <string>
#include <string_view>
#include <utility>

#include "digamma/codec/dglz/common.hpp"
#include "digamma/core/errors.hpp"
#include "digamma/format/errors.hpp"
#include "digamma/fs/file_io.hpp"

namespace digamma::core::detail {

inline Status format_status(format::FormatError error, std::string_view what = {}) {
    std::string message;
    if (!what.empty()) {
        message.append(what).append(": ");
    }
    message.append("format: ").append(format::to_string(error));
    return Status(CoreError::kFormatError, std::move(message));
}

inline Status codec_status(codec::dglz::Status status, std::string_view what = {}) {
    std::string message;
    if (!what.empty()) {
        message.append(what).append(": ");
    }
    switch (status) {
        case codec::dglz::Status::kOk:
            message.append("codec: ok");
            break;
        case codec::dglz::Status::kInvalid:
            message.append("codec: invalid parameters or header");
            break;
        case codec::dglz::Status::kTruncated:
            message.append("codec: truncated payload");
            break;
        case codec::dglz::Status::kCorrupt:
            message.append("codec: corrupt payload");
            break;
        case codec::dglz::Status::kUnsupported:
            message.append("codec: unsupported codec");
            break;
    }
    return Status(CoreError::kCodecError, std::move(message));
}

inline Status io_status(const fs::IoStatus& status, std::string_view what = {}) {
    std::string message;
    if (!what.empty()) {
        message.append(what).append(": ");
    }
    message.append(status.message.empty() ? "i/o error" : status.message);
    return Status(CoreError::kIoError, std::move(message));
}

}  // namespace digamma::core::detail
