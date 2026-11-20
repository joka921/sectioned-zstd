// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#ifndef SECTIONED_ZSTD_EXPECTED_H
#define SECTIONED_ZSTD_EXPECTED_H

#include <optional>
#include <string>
#include <utility>
#include <variant>

#include "sectioned_zstd/detail/Assert.h"

// The error handling of the library. All functions that parse data, which may
// be corrupted, or that call ZSTD, which may fail, do not throw, but return an
// `Expected<T>`, which holds either a `T` or an `Error`. Exceptions are only
// thrown by failed `SZ_ASSERT`s (bugs, see `detail/Assert.h`) and if memory
// cannot be allocated.
namespace sectioned_zstd {

// The kind of an `Error`, for callers that want to react differently to
// different kinds of errors (the message is meant for humans).
enum class ErrorCode {
  // The input is not in the expected format, or it is corrupted.
  InvalidFormat,
  // An argument violates a documented requirement (for example, section sizes
  // that do not add up to the size of the data).
  InvalidArgument,
  // A diff was applied to a base that it does not belong to.
  WrongBase,
  // A limit was exceeded (for example, the maximum size of a target).
  LimitExceeded,
  // ZSTD reported an error (for example, because memory could not be
  // allocated, or because compressed data is corrupted).
  ZstdFailure,
};

// Return the name of the `code`, e.g. `"InvalidFormat"`.
inline const char* toString(ErrorCode code) {
  switch (code) {
    case ErrorCode::InvalidFormat:
      return "InvalidFormat";
    case ErrorCode::InvalidArgument:
      return "InvalidArgument";
    case ErrorCode::WrongBase:
      return "WrongBase";
    case ErrorCode::LimitExceeded:
      return "LimitExceeded";
    case ErrorCode::ZstdFailure:
      return "ZstdFailure";
  }
  return "Unknown";
}

// An error, see above.
struct Error {
  // A human-readable description of the error.
  std::string message_;
  // The kind of the error.
  ErrorCode code_ = ErrorCode::InvalidFormat;

  explicit Error(std::string message, ErrorCode code = ErrorCode::InvalidFormat)
      : message_{std::move(message)}, code_{code} {}
};

// Either a value of type `T` or an `Error` (similar to `std::expected` from
// C++23).
template <typename T>
class [[nodiscard]] Expected {
 private:
  std::variant<T, Error> valueOrError_;

 public:
  // Implicitly construct from a value or from an error, such that functions
  // can simply `return value;` or `return Error{...};`.
  Expected(T value) : valueOrError_{std::in_place_index<0>, std::move(value)} {}
  Expected(Error error)
      : valueOrError_{std::in_place_index<1>, std::move(error)} {}

  // Return true iff this holds a value (and not an error).
  bool hasValue() const { return valueOrError_.index() == 0; }
  explicit operator bool() const { return hasValue(); }

  // Return the value. Calling this on an error is a bug.
  T& value() & {
    SZ_ASSERT(hasValue());
    return std::get<0>(valueOrError_);
  }
  const T& value() const& {
    SZ_ASSERT(hasValue());
    return std::get<0>(valueOrError_);
  }
  T&& value() && { return std::move(value()); }
  T* operator->() { return &value(); }
  const T* operator->() const { return &value(); }
  T& operator*() & { return value(); }
  const T& operator*() const& { return value(); }

  // Return the error. Calling this on a value is a bug.
  const Error& error() const& {
    SZ_ASSERT(!hasValue());
    return std::get<1>(valueOrError_);
  }
  Error&& error() && {
    SZ_ASSERT(!hasValue());
    return std::get<1>(std::move(valueOrError_));
  }
};

// The result of a function that has no value to return, but can fail.
template <>
class [[nodiscard]] Expected<void> {
 private:
  std::optional<Error> error_;

 public:
  // Construct a success.
  Expected() = default;
  // Implicitly construct from an error.
  Expected(Error error) : error_{std::move(error)} {}

  // Return true iff this is a success (and not an error).
  bool hasValue() const { return !error_.has_value(); }
  explicit operator bool() const { return hasValue(); }

  // Return the error. Calling this on a success is a bug.
  const Error& error() const& {
    SZ_ASSERT(!hasValue());
    return error_.value();
  }
  Error&& error() && {
    SZ_ASSERT(!hasValue());
    return std::move(error_).value();
  }
};

}  // namespace sectioned_zstd

#endif  // SECTIONED_ZSTD_EXPECTED_H
