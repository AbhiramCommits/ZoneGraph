// Copyright 2026 ZoneGraph Authors
//
// A tiny Status / StatusOr pair used across the whole service. We deliberately
// avoid depending on absl::Status here so the core library stays dependency
// free and cheap to unit test.

#ifndef ZONEGRAPH_STATUS_H_
#define ZONEGRAPH_STATUS_H_

#include <cstdlib>
#include <optional>
#include <string>
#include <utility>

namespace zonegraph {

// Canonical error codes. The set is intentionally small and maps 1:1 onto the
// gRPC status codes used by the network API.
enum class StatusCode {
  kOk = 0,
  kInvalidArgument,
  kNotFound,
  kAlreadyExists,
  kConflict,
  kFailedPrecondition,
  kInternal,
};

// Human readable name, e.g. "FAILED_PRECONDITION". Never returns nullptr.
const char* StatusCodeName(StatusCode code);

class Status {
 public:
  Status() = default;
  Status(StatusCode code, std::string message)
      : code_(code), message_(std::move(message)) {}

  static Status Ok() { return Status(); }
  static Status InvalidArgument(std::string message) {
    return Status(StatusCode::kInvalidArgument, std::move(message));
  }
  static Status NotFound(std::string message) {
    return Status(StatusCode::kNotFound, std::move(message));
  }
  static Status AlreadyExists(std::string message) {
    return Status(StatusCode::kAlreadyExists, std::move(message));
  }
  static Status Conflict(std::string message) {
    return Status(StatusCode::kConflict, std::move(message));
  }
  static Status FailedPrecondition(std::string message) {
    return Status(StatusCode::kFailedPrecondition, std::move(message));
  }
  static Status Internal(std::string message) {
    return Status(StatusCode::kInternal, std::move(message));
  }

  bool ok() const { return code_ == StatusCode::kOk; }
  StatusCode code() const { return code_; }
  const std::string& message() const { return message_; }

  // "OK" for success, otherwise "CODE: message".
  std::string ToString() const;

  friend bool operator==(const Status& a, const Status& b) {
    return a.code_ == b.code_ && a.message_ == b.message_;
  }
  friend bool operator!=(const Status& a, const Status& b) { return !(a == b); }

 private:
  StatusCode code_ = StatusCode::kOk;
  std::string message_;
};

// StatusOr<T> holds either a T or a non-OK Status. Accessing value() on a
// failed StatusOr calls std::abort via the CHECK-style helper below; callers
// must test ok() first (the tests assert every error path explicitly).
template <typename T>
class StatusOr {
 public:
  StatusOr(T value) : value_(std::move(value)) {}          // NOLINT
  StatusOr(Status status) : status_(std::move(status)) {}  // NOLINT

  bool ok() const { return status_.ok(); }
  StatusCode code() const { return status_.code(); }
  const std::string& message() const { return status_.message(); }
  const Status& status() const { return status_; }

  const T& value() const& {
    if (!value_.has_value())
      std::abort();
    return *value_;
  }
  T& value() & {
    if (!value_.has_value())
      std::abort();
    return *value_;
  }
  T&& value() && {
    if (!value_.has_value())
      std::abort();
    return std::move(*value_);
  }

  const T& operator*() const& { return value(); }
  T& operator*() & { return value(); }
  const T* operator->() const { return &value(); }
  T* operator->() { return &value(); }

  // Returns value when OK, otherwise `fallback`.
  T ValueOr(T fallback) const {
    return value_.has_value() ? *value_ : std::move(fallback);
  }

 private:
  std::optional<T> value_;
  Status status_;
};

// Convenience constructors used heavily in tests.
inline Status OkStatus() {
  return Status::Ok();
}

}  // namespace zonegraph

#endif  // ZONEGRAPH_STATUS_H_
