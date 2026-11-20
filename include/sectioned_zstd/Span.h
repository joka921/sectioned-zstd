// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#ifndef SECTIONED_ZSTD_SPAN_H
#define SECTIONED_ZSTD_SPAN_H

#include <cstddef>
#include <iterator>
#include <type_traits>
#include <utility>

#include "sectioned_zstd/detail/Assert.h"

namespace sectioned_zstd {

// A non-owning view of a contiguous sequence of `T`s, like `std::span<T>` from
// C++20 (the library only requires C++17). It implicitly converts from every
// contiguous container with `data()` and `size()` (`std::vector`,
// `std::string`, `std::array`, `std::span`, ...), so callers can pass their
// own types. Unlike `std::span`, out-of-range accesses via `first`, `last`, and
// `subspan` are detected (they are bugs, see `detail/Assert.h`).
template <typename T>
class Span {
 public:
  using element_type = T;
  using value_type = std::remove_cv_t<T>;
  using iterator = T*;

  // The default `count` of `subspan`: everything until the end.
  static constexpr size_t npos = static_cast<size_t>(-1);

 private:
  T* data_ = nullptr;
  size_t size_ = 0;

 public:
  // An empty span.
  constexpr Span() noexcept = default;

  // A span of the `size` elements starting at `data`.
  constexpr Span(T* data, size_t size) noexcept : data_{data}, size_{size} {}

  // A span of all the elements of the contiguous `container`.
  template <typename Container,
            typename = std::enable_if_t<
                !std::is_same_v<std::decay_t<Container>, Span> &&
                std::is_convertible_v<std::remove_pointer_t<decltype(std::data(
                                          std::declval<Container&>()))> (*)[],
                                      T (*)[]>>>
  constexpr Span(Container&& container) noexcept
      : data_{std::data(container)}, size_{std::size(container)} {}

  constexpr T* data() const noexcept { return data_; }
  constexpr size_t size() const noexcept { return size_; }
  constexpr bool empty() const noexcept { return size_ == 0; }
  constexpr T* begin() const noexcept { return data_; }
  constexpr T* end() const noexcept { return data_ + size_; }
  constexpr T& operator[](size_t i) const noexcept { return data_[i]; }

  // Return the first `count` elements.
  Span first(size_t count) const {
    SZ_ASSERT(count <= size_);
    return {data_, count};
  }

  // Return the last `count` elements.
  Span last(size_t count) const {
    SZ_ASSERT(count <= size_);
    return {data_ + (size_ - count), count};
  }

  // Return the `count` elements starting at `offset` (all of them until the
  // end for `count == npos`).
  Span subspan(size_t offset, size_t count = npos) const {
    SZ_ASSERT(offset <= size_);
    if (count == npos) {
      count = size_ - offset;
    }
    SZ_ASSERT(count <= size_ - offset);
    return {data_ + offset, count};
  }
};

// Deduce the element type from a container, e.g. `Span{vector}`.
template <typename Container>
Span(Container&)
    -> Span<
        std::remove_pointer_t<decltype(std::data(std::declval<Container&>()))>>;

// The most common spans of this library: bytes to read and bytes to write.
using ConstBytes = Span<const char>;
using MutableBytes = Span<char>;

}  // namespace sectioned_zstd

#endif  // SECTIONED_ZSTD_SPAN_H
