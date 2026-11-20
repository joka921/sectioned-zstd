// Copyright 2026 The sectioned-zstd Authors, in particular:
//
// 2026 Johannes Kalmbach <kalmbach@cs.uni-freiburg.de>, UFR
//
// UFR = University of Freiburg, Chair of Algorithms and Data Structures
//
// SPDX-License-Identifier: Apache-2.0

#ifndef SECTIONED_ZSTD_BUFFER_H
#define SECTIONED_ZSTD_BUFFER_H

#include <memory>
#include <new>
#include <utility>
#include <vector>

namespace sectioned_zstd {

namespace detail {
// An allocator that default-initializes (instead of value-initializes) the
// elements that a container constructs without arguments. For `char`, this
// means that `std::vector<char, DefaultInitAllocator<char>>(n)` does not write
// `n` zero bytes, so only the pages that are actually written are touched.
template <typename T, typename Base = std::allocator<T>>
class DefaultInitAllocator : public Base {
  using Traits = std::allocator_traits<Base>;

 public:
  template <typename U>
  struct rebind {
    using other =
        DefaultInitAllocator<U, typename Traits::template rebind_alloc<U>>;
  };

  using Base::Base;
  DefaultInitAllocator() = default;
  template <typename U, typename OtherBase>
  DefaultInitAllocator(const DefaultInitAllocator<U, OtherBase>& other)
      : Base{other} {}

  // Default-initialize, see above.
  template <typename U>
  void construct(U* location) noexcept(
      std::is_nothrow_default_constructible_v<U>) {
    ::new (static_cast<void*>(location)) U;
  }
  // All other constructions are forwarded to the `Base` allocator.
  template <typename U, typename... Args>
  void construct(U* location, Args&&... args) {
    Traits::construct(static_cast<Base&>(*this), location,
                      std::forward<Args>(args)...);
  }
};
}  // namespace detail

// A byte buffer whose bytes are not zero-initialized on allocation (see
// `detail::DefaultInitAllocator`). It is used for decompressed content, which
// is completely overwritten anyway.
using UninitializedBuffer =
    std::vector<char, detail::DefaultInitAllocator<char>>;

}  // namespace sectioned_zstd

#endif  // SECTIONED_ZSTD_BUFFER_H
