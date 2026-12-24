#pragma once

#include <string>
#include <utility>
#include <variant>

namespace quicktrade::core {

struct Error {
  enum class Code {
    ParseError,
    ConfigError,
    StateError,
    NotFound,
    NetworkError,
    Unknown,
  };
  Code code{Code::Unknown};
  std::string message;
};

// Lightweight zero-dependency Result<T> (replaces external tl::expected).
template <typename T>
class Result {
 public:
  Result(T value) : storage_(std::move(value)) {}
  Result(Error err) : storage_(std::move(err)) {}

  bool has_value() const noexcept { return std::holds_alternative<T>(storage_); }
  explicit operator bool() const noexcept { return has_value(); }

  T& value() { return std::get<T>(storage_); }
  const T& value() const { return std::get<T>(storage_); }
  T& operator*() { return value(); }
  const T& operator*() const { return value(); }
  T* operator->() { return &value(); }
  const T* operator->() const { return &value(); }

  template <typename U>
  T value_or(U&& fallback) const {
    return has_value() ? value() : static_cast<T>(std::forward<U>(fallback));
  }

  const Error& error() const { return std::get<Error>(storage_); }

 private:
  std::variant<T, Error> storage_;
};

inline Error make_error(Error::Code c, std::string msg) {
  return Error{c, std::move(msg)};
}

}  // namespace quicktrade::core
