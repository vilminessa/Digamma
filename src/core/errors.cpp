#include "digamma/core/errors.hpp"

namespace digamma::core {

const char* to_string(CoreError error) noexcept {
    switch (error) {
        case CoreError::kOk:
            return "ok";
        case CoreError::kIoError:
            return "i/o error";
        case CoreError::kFormatError:
            return "malformed archive";
        case CoreError::kCodecError:
            return "codec error";
        case CoreError::kChecksumMismatch:
            return "block checksum mismatch";
        case CoreError::kUnsafePath:
            return "unsafe path";
        case CoreError::kExists:
            return "destination exists";
        case CoreError::kDuplicateEntry:
            return "duplicate archive entry";
        case CoreError::kUnsupportedEntry:
            return "unsupported entry type";
        case CoreError::kInvalidArgument:
            return "invalid argument";
        case CoreError::kNotFound:
            return "not found";
        case CoreError::kTooLarge:
            return "size exceeds the format limit";
        case CoreError::kInterrupted:
            return "interrupted";
        case CoreError::kOutOfMemory:
            return "out of memory";
    }
    return "unknown error";
}

}  // namespace digamma::core
