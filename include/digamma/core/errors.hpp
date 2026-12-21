#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace digamma::core {

// Every failure the core layer can report. Functions never throw: an
// operation either returns a value or one of these codes (plus a readable
// message where one is available).
enum class CoreError : std::uint8_t {
    kOk = 0,
    kIoError,          // a file could not be opened, read, written or replaced
    kFormatError,      // the .v6 container is malformed
    kCodecError,       // DGLZ failed to compress or decompress a payload
    kChecksumMismatch, // a block payload does not match its BLKX checksum
    kUnsafePath,       // a TOC path would escape the extraction directory
    kExists,           // the destination exists and overwrite is disabled
    kDuplicateEntry,   // two inputs map to the same (PARENT, NAME)
    kUnsupportedEntry, // symlink / hardlink / special file, not supported in v1
    kInvalidArgument,  // bad options, unrepresentable name, missing parent
    kNotFound,         // an input item does not exist
    kTooLarge,         // a size does not fit the format's fields
    kInterrupted,      // cancellation was requested through the cancel flag
    kOutOfMemory,      // an allocation failed while doing the work
};

[[nodiscard]] const char* to_string(CoreError error) noexcept;

// A code plus an optional human-readable detail (file name, block index,
// duplicated archive path, ...). `Error` must be an enum whose zero value
// means success.
template <typename Error>
class BasicStatus {
public:
    BasicStatus() = default;
    BasicStatus(Error code) : code_(code) {}
    BasicStatus(Error code, std::string message) : code_(code), message_(std::move(message)) {}

    [[nodiscard]] Error code() const noexcept { return code_; }
    [[nodiscard]] const std::string& message() const noexcept { return message_; }
    [[nodiscard]] bool ok() const noexcept { return code_ == static_cast<Error>(0); }
    explicit operator bool() const noexcept { return ok(); }

private:
    Error code_{};
    std::string message_;
};

using Status = BasicStatus<CoreError>;

// Result<T, Error> is a tiny expected-like wrapper (C++20 has no
// std::expected), matching the shape used by the format layer. The error type
// defaults to CoreError, so plain `Result<T>` keeps its usual meaning; layers
// with their own error enum (e.g. the resource layer) pass it explicitly.
template <typename T, typename Error = CoreError>
class Result {
public:
    Result(T value) : value_(std::move(value)) {}
    Result(Error error) : status_(error) {}
    Result(Error error, std::string message) : status_(error, std::move(message)) {}
    Result(BasicStatus<Error> status) : status_(std::move(status)) {}

    [[nodiscard]] bool ok() const noexcept { return value_.has_value(); }
    [[nodiscard]] explicit operator bool() const noexcept { return ok(); }
    [[nodiscard]] Error error() const noexcept { return status_.code(); }
    [[nodiscard]] const BasicStatus<Error>& status() const noexcept { return status_; }
    [[nodiscard]] const std::string& message() const noexcept { return status_.message(); }

    [[nodiscard]] T& value() & { return *value_; }
    [[nodiscard]] const T& value() const& { return *value_; }
    [[nodiscard]] T&& value() && { return std::move(*value_); }

    [[nodiscard]] T& operator*() & { return *value_; }
    [[nodiscard]] const T& operator*() const& { return *value_; }

private:
    std::optional<T> value_;
    BasicStatus<Error> status_;
};

// Operations without a value (create, extract, test).
template <typename Error>
class Result<void, Error> {
public:
    Result() = default;  // success
    Result(Error error) : status_(error) {}
    Result(Error error, std::string message) : status_(error, std::move(message)) {}
    Result(BasicStatus<Error> status) : status_(std::move(status)) {}

    [[nodiscard]] bool ok() const noexcept { return status_.ok(); }
    [[nodiscard]] explicit operator bool() const noexcept { return ok(); }
    [[nodiscard]] Error error() const noexcept { return status_.code(); }
    [[nodiscard]] const BasicStatus<Error>& status() const noexcept { return status_; }
    [[nodiscard]] const std::string& message() const noexcept { return status_.message(); }

private:
    BasicStatus<Error> status_;
};

}  // namespace digamma::core
