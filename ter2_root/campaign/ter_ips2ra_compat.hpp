#pragma once

// Translation-unit boundary for the unmodified IPS2Ra ef34076 headers. Enable
// their std::thread API on Windows and map GNU-specific intrinsics to C++20.
// TBB comes first so no compatibility macros enter another dependency.
// sampling.hpp returns a byte width (sizeof(uint64_t) minus a byte
// index, always in [0,8]) as the second field of std::pair<int,int>.
// MSVC emits C4267 at the definition of std::pair in <utility>.
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(push)
#pragma warning(disable : 4267)
#include <utility>
#pragma warning(pop)
#endif
#include <atomic>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <tbb/concurrent_queue.h>

#if !defined(_REENTRANT)
#define TER_IPS2RA_UNDEF_REENTRANT
#define _REENTRANT 1
#endif
#if defined(_MSC_VER) && !defined(__clang__)
#define __attribute__(attr)
#define __builtin_unreachable() __assume(0)
#define __builtin_clz(n) std::countl_zero(n)
#define __builtin_clzl(n) std::countl_zero(n)
#define __builtin_clzll(n) std::countl_zero(n)
#define __builtin_ctz(n) std::countr_zero(n)
#define __builtin_ctzl(n) std::countr_zero(n)
#define __builtin_ctzll(n) std::countr_zero(n)
#define __atomic_fetch_add(p, v, order) std::atomic_ref(*(p)).fetch_add((v), std::memory_order_relaxed)
// MSVC requires an explicit empty template argument list after
// "->template classify" (local_classification.hpp:56).
#include <ips2ra/classifier.hpp>
#define classify(...) classify<>(__VA_ARGS__)
#include <ips2ra/local_classification.hpp>
#undef classify
#endif

#include <ips2ra.hpp>

#if defined(_MSC_VER) && !defined(__clang__)
#undef __atomic_fetch_add
#undef __builtin_ctzll
#undef __builtin_ctzl
#undef __builtin_ctz
#undef __builtin_clzll
#undef __builtin_clzl
#undef __builtin_clz
#undef __builtin_unreachable
#undef __attribute__
#endif
#ifdef TER_IPS2RA_UNDEF_REENTRANT
#undef _REENTRANT
#undef TER_IPS2RA_UNDEF_REENTRANT
#endif
