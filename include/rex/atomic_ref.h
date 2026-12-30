#pragma once
// rex::atomic_ref: std::atomic_ref where the standard library has it, otherwise
// (libc++ before 19, e.g. the Android NDK r27) a minimal equivalent on the
// GCC/Clang __atomic builtins covering the operations the SDK and games use.

#include <atomic>
#include <cstddef>

namespace rex {

#if defined(__cpp_lib_atomic_ref)
template <typename T>
using atomic_ref = std::atomic_ref<T>;
#else
namespace detail {
constexpr int BuiltinMemoryOrder(std::memory_order o) {
  return o == std::memory_order_relaxed   ? __ATOMIC_RELAXED
         : o == std::memory_order_consume ? __ATOMIC_CONSUME
         : o == std::memory_order_acquire ? __ATOMIC_ACQUIRE
         : o == std::memory_order_release ? __ATOMIC_RELEASE
         : o == std::memory_order_acq_rel ? __ATOMIC_ACQ_REL
                                          : __ATOMIC_SEQ_CST;
}
constexpr std::memory_order CasFailureOrder(std::memory_order o) {
  return o == std::memory_order_acq_rel   ? std::memory_order_acquire
         : o == std::memory_order_release ? std::memory_order_relaxed
                                          : o;
}
}  // namespace detail

template <typename T>
class atomic_ref {
 public:
  static constexpr bool is_always_lock_free = __atomic_always_lock_free(sizeof(T), 0);
  static constexpr std::size_t required_alignment = alignof(T) > sizeof(T) ? alignof(T) : sizeof(T);

  explicit atomic_ref(T& ref) noexcept : p_(&ref) {}

  T load(std::memory_order o = std::memory_order_seq_cst) const noexcept {
    return __atomic_load_n(p_, detail::BuiltinMemoryOrder(o));
  }
  void store(T v, std::memory_order o = std::memory_order_seq_cst) const noexcept {
    __atomic_store_n(p_, v, detail::BuiltinMemoryOrder(o));
  }
  T exchange(T v, std::memory_order o = std::memory_order_seq_cst) const noexcept {
    return __atomic_exchange_n(p_, v, detail::BuiltinMemoryOrder(o));
  }
  bool compare_exchange_weak(T& expected, T desired, std::memory_order s,
                             std::memory_order f) const noexcept {
    return __atomic_compare_exchange_n(p_, &expected, desired, true,
                                       detail::BuiltinMemoryOrder(s), detail::BuiltinMemoryOrder(f));
  }
  bool compare_exchange_weak(T& expected, T desired,
                             std::memory_order o = std::memory_order_seq_cst) const noexcept {
    return compare_exchange_weak(expected, desired, o, detail::CasFailureOrder(o));
  }
  bool compare_exchange_strong(T& expected, T desired, std::memory_order s,
                               std::memory_order f) const noexcept {
    return __atomic_compare_exchange_n(p_, &expected, desired, false,
                                       detail::BuiltinMemoryOrder(s), detail::BuiltinMemoryOrder(f));
  }
  bool compare_exchange_strong(T& expected, T desired,
                               std::memory_order o = std::memory_order_seq_cst) const noexcept {
    return compare_exchange_strong(expected, desired, o, detail::CasFailureOrder(o));
  }
  T fetch_add(T v, std::memory_order o = std::memory_order_seq_cst) const noexcept {
    return __atomic_fetch_add(p_, v, detail::BuiltinMemoryOrder(o));
  }
  T fetch_sub(T v, std::memory_order o = std::memory_order_seq_cst) const noexcept {
    return __atomic_fetch_sub(p_, v, detail::BuiltinMemoryOrder(o));
  }
  T fetch_or(T v, std::memory_order o = std::memory_order_seq_cst) const noexcept {
    return __atomic_fetch_or(p_, v, detail::BuiltinMemoryOrder(o));
  }
  T fetch_and(T v, std::memory_order o = std::memory_order_seq_cst) const noexcept {
    return __atomic_fetch_and(p_, v, detail::BuiltinMemoryOrder(o));
  }

 private:
  T* p_;
};
#endif

}  // namespace rex
