// Shim for Mooncake's mooncake-store/include/types.h.
// The upstream header pulls in yalantinglibs and cachelib's Slab.h. The
// benchmark only needs the pieces that file_interface.h, uring_file.cpp and
// posix_file.cpp use: ErrorCode, tl::expected and tl::make_unexpected.
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>

namespace mooncake {

enum class ErrorCode : int32_t {
    OK = 0,
    INTERNAL_ERROR = -1,
    FILE_NOT_FOUND = -1100,
    FILE_READ_FAIL = -1102,
    FILE_WRITE_FAIL = -1103,
    FILE_INVALID_BUFFER = -1104,
    FILE_INVALID_HANDLE = -1106,
};

}  // namespace mooncake

namespace tl {

template <class E>
class unexpected {
   public:
    explicit unexpected(E e) : e_(std::move(e)) {}
    const E& value() const& { return e_; }

   private:
    E e_;
};

template <class E>
unexpected<E> make_unexpected(E e) {
    return unexpected<E>(std::move(e));
}

template <class T, class E>
class expected {
   public:
    expected() = default;
    expected(const T& v) : v_(v) {}
    expected(T&& v) : v_(std::move(v)) {}
    expected(const unexpected<E>& u) : e_(u.value()) {}
    expected(unexpected<E>&& u) : e_(u.value()) {}

    expected& operator=(const T& v) {
        v_ = v;
        e_.reset();
        return *this;
    }
    expected& operator=(const unexpected<E>& u) {
        e_ = u.value();
        v_.reset();
        return *this;
    }

    bool has_value() const { return v_.has_value(); }
    explicit operator bool() const { return v_.has_value(); }
    T& value() & { return *v_; }
    const T& value() const& { return *v_; }
    const E& error() const& { return *e_; }

   private:
    std::optional<T> v_;
    std::optional<E> e_;
};

template <class E>
class expected<void, E> {
   public:
    expected() = default;
    expected(const unexpected<E>& u) : e_(u.value()) {}

    expected& operator=(const unexpected<E>& u) {
        e_ = u.value();
        return *this;
    }

    bool has_value() const { return !e_.has_value(); }
    explicit operator bool() const { return !e_.has_value(); }
    const E& error() const& { return *e_; }

   private:
    std::optional<E> e_;
};

}  // namespace tl
