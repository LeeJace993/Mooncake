/**
 * nof_whole_pool_registrar.h — process-wide NoF whole-pool registration.
 *
 * SPDK's URMA initiator registers the payload of every I/O unless a region
 * that covers the buffer was registered up front. GPU KV cache traffic reads
 * and writes a different slice of one large allocation on every I/O, so the
 * per-qpair registration cache (exact (va, len) match, fill-only) never hits
 * and each I/O pays a full GPU registration plus a target-side segment
 * import. Registering the whole allocation once per NoF endpoint removes
 * both costs: SPDK adopts the covering region at submit time and the target
 * imports the segment once.
 *
 * Opt-in through MC_NOF_WHOLE_POOL_REGISTER=1 so one wheel build can serve
 * both the per-I/O and the whole-pool configuration. Only CUDA device memory
 * is registered; host buffers keep their existing path.
 *
 * This header is SPDK-free and CUDA-free so the bookkeeping can be unit
 * tested without hardware. The production range/register functions are
 * installed by src/spdk/nof_whole_pool_registrar.cpp.
 */
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <glog/logging.h>

#include "nof_memory_pool.h"

namespace mooncake {

enum class NofWholePoolResult {
    kRegistered,   ///< a region covering the buffer is registered
    kDisabled,     ///< MC_NOF_WHOLE_POOL_REGISTER is not enabled
    kUnavailable,  ///< this SPDK build has no whole-pool API
    kNotUrma,      ///< endpoint is not a URMA NoF endpoint
    kNotCuda,      ///< buffer is not CUDA device memory, or its range is
                   ///< unknown: nothing to register
    kFailed,       ///< registration was attempted and failed
};

inline const char *NofWholePoolResultName(NofWholePoolResult result) {
    switch (result) {
        case NofWholePoolResult::kRegistered:
            return "registered";
        case NofWholePoolResult::kDisabled:
            return "disabled";
        case NofWholePoolResult::kUnavailable:
            return "unavailable";
        case NofWholePoolResult::kNotUrma:
            return "not_urma";
        case NofWholePoolResult::kNotCuda:
            return "not_cuda";
        case NofWholePoolResult::kFailed:
            return "failed";
    }
    return "unknown";
}

/// True when the endpoint string carries the trtype:URMA token.
inline bool NofWholePoolEndpointIsUrma(const std::string &endpoint) {
    std::istringstream fields(endpoint);
    std::string field;
    while (fields >> field) {
        if (field == "trtype:URMA") return true;
    }
    return false;
}

class NofWholePoolRegistrar {
   public:
    /// Resolves the allocation that owns [ptr, ptr+size). Returns false when
    /// the buffer is not CUDA device memory or the range cannot be queried.
    using RangeFn = std::function<bool(void *ptr, size_t size, void **base,
                                       size_t *alloc_size)>;
    /// Registers [base, base+alloc_size) for one endpoint. An empty token
    /// means failure. The registrar keeps the token alive.
    using RegisterFn = std::function<std::shared_ptr<void>(
        const std::string &endpoint, void *base, size_t alloc_size)>;

    NofWholePoolRegistrar(RangeFn range_fn, RegisterFn register_fn,
                          bool enabled, bool available)
        : range_fn_(std::move(range_fn)),
          register_fn_(std::move(register_fn)),
          enabled_(enabled),
          available_(available) {}

    NofWholePoolRegistrar(const NofWholePoolRegistrar &) = delete;
    NofWholePoolRegistrar &operator=(const NofWholePoolRegistrar &) = delete;

    /// Production instance: CUDA allocation range, SPDK whole-pool
    /// registration, MC_NOF_WHOLE_POOL_REGISTER and SPDK build capability.
    static NofWholePoolRegistrar &Instance();

    bool enabled() const { return enabled_; }

    /// Makes sure a region covering [ptr, ptr+size) is registered for the
    /// endpoint. Safe to call on every I/O: the common case is one lookup
    /// under a shared lock. The first caller for an allocation registers the
    /// whole allocation; concurrent callers wait for it and then observe the
    /// covering region.
    NofWholePoolResult EnsureRegistered(const std::string &endpoint, void *ptr,
                                        size_t size) {
        if (!enabled_) return NofWholePoolResult::kDisabled;
        if (!available_) return NofWholePoolResult::kUnavailable;
        if (endpoint.empty() || ptr == nullptr || size == 0) {
            return NofWholePoolResult::kFailed;
        }
        if (!NofWholePoolEndpointIsUrma(endpoint)) {
            return NofWholePoolResult::kNotUrma;
        }

        const uintptr_t start = reinterpret_cast<uintptr_t>(ptr);
        const uintptr_t end = start + size;
        {
            std::shared_lock<std::shared_mutex> lock(mutex_);
            if (CoversLocked(endpoint, start, end)) {
                return NofWholePoolResult::kRegistered;
            }
        }

        void *base = nullptr;
        size_t alloc_size = 0;
        if (!range_fn_ || !range_fn_(ptr, size, &base, &alloc_size) ||
            base == nullptr || alloc_size == 0) {
            return NofWholePoolResult::kNotCuda;
        }
        if (alloc_size < size || reinterpret_cast<uintptr_t>(base) > start ||
            reinterpret_cast<uintptr_t>(base) + alloc_size < end) {
            LOG(ERROR) << "NoF whole-pool: allocation does not cover the "
                          "buffer endpoint="
                       << endpoint << " base=" << base
                       << " alloc_size=" << alloc_size << " ptr=" << ptr
                       << " size=" << size;
            return NofWholePoolResult::kFailed;
        }

        std::unique_lock<std::shared_mutex> lock(mutex_);
        if (CoversLocked(endpoint, start, end)) {
            return NofWholePoolResult::kRegistered;
        }
        if (!register_fn_) return NofWholePoolResult::kFailed;
        const auto t0 = std::chrono::steady_clock::now();
        std::shared_ptr<void> token = register_fn_(endpoint, base, alloc_size);
        const auto elapsed_us =
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - t0)
                .count();
        if (!token) {
            if (failed_endpoints_.insert(endpoint).second) {
                LOG(ERROR) << "NoF whole-pool registration failed endpoint="
                           << endpoint << " base=" << base
                           << " size=" << alloc_size
                           << "; NoF I/O keeps per-I/O registration";
            }
            return NofWholePoolResult::kFailed;
        }
        tokens_.push_back(std::move(token));
        ranges_[endpoint].push_back(
            Range{reinterpret_cast<uintptr_t>(base),
                  reinterpret_cast<uintptr_t>(base) + alloc_size});
        LOG(INFO) << "NoF whole-pool registered endpoint=" << endpoint
                  << " base=" << base << " size=" << alloc_size
                  << " elapsed_us=" << elapsed_us
                  << " registrations=" << tokens_.size();
        return NofWholePoolResult::kRegistered;
    }

    /// Number of registrations this registrar owns.
    size_t RegistrationCount() const {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        return tokens_.size();
    }

   private:
    struct Range {
        uintptr_t start;
        uintptr_t end;
    };

    bool CoversLocked(const std::string &endpoint, uintptr_t start,
                      uintptr_t end) const {
        auto it = ranges_.find(endpoint);
        if (it == ranges_.end()) return false;
        for (const auto &range : it->second) {
            if (start >= range.start && end <= range.end) return true;
        }
        return false;
    }

    const RangeFn range_fn_;
    const RegisterFn register_fn_;
    const bool enabled_;
    const bool available_;

    mutable std::shared_mutex mutex_;
    std::unordered_map<std::string, std::vector<Range>> ranges_;
    std::unordered_set<std::string> failed_endpoints_;
    std::vector<std::shared_ptr<void>> tokens_;
};

}  // namespace mooncake
