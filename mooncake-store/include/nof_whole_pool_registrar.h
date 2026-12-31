// Whole-pool registration for explicitly registered CUDA buffers. The
// allocation may contain other tensors. Only the caller-owned KV range
// is published, and only until its last owner unregisters it.
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>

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
    kUntracked,    ///< no live register_buffer covers the request
    kClosing,      ///< unregister is draining this buffer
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
        case NofWholePoolResult::kUntracked:
            return "untracked";
        case NofWholePoolResult::kClosing:
            return "closing";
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
                          bool enabled, bool available, bool strict = false)
        : range_fn_(std::move(range_fn)),
          register_fn_(std::move(register_fn)),
          enabled_(enabled),
          available_(available),
          strict_(strict) {}

    static NofWholePoolRegistrar &Instance();
    bool enabled() const { return enabled_; }
    bool strict() const { return strict_; }

    // A strict run requires a managed GPU pool for every NoF data transfer.
    // Control queues and heartbeats do not use the KV submission path.
    bool CanSubmit(NofWholePoolResult result) const {
        if (strict_) return result == NofWholePoolResult::kRegistered;
        return result != NofWholePoolResult::kClosing;
    }

    // Called once per successful register_buffer. Do not infer ownership of
    // an allocation from an arbitrary I/O pointer (which may be transient).
    NofWholePoolResult Track(void *ptr, size_t size) {
        if (!enabled_) return NofWholePoolResult::kDisabled;
        if (!available_) return NofWholePoolResult::kUnavailable;
        const auto start = reinterpret_cast<uintptr_t>(ptr);
        if (!Valid(start, size)) return NofWholePoolResult::kFailed;

        void *base = nullptr;
        size_t length = 0;
        if (!range_fn_ || !range_fn_(ptr, size, &base, &length))
            return NofWholePoolResult::kNotCuda;
        const auto address = reinterpret_cast<uintptr_t>(base);
        if (!Valid(address, length) || start < address ||
            start + size > address + length)
            return NofWholePoolResult::kFailed;

        std::lock_guard<std::mutex> lock(mutex_);
        auto next = pools_.lower_bound(start);
        if (next != pools_.end() && next->first == start &&
            next->second->size == size && !next->second->closing) {
            ++next->second->owners;
        } else {
            if (next != pools_.end() && next->first < start + size)
                return NofWholePoolResult::kFailed;
            if (next != pools_.begin()) {
                const auto &prev = *std::prev(next);
                if (prev.first + prev.second->size > start)
                    return NofWholePoolResult::kFailed;
            }
            pools_.emplace(start, std::make_shared<Pool>(ptr, size));
        }
        return NofWholePoolResult::kRegistered;
    }

    // Hold lease from before registration until all SPDK sub-I/Os complete
    // or abort. The same lease protects a concurrent prewarm from teardown.
    NofWholePoolResult Acquire(const std::string &endpoint, void *ptr,
                               size_t size, std::shared_ptr<void> &lease) {
        lease.reset();
        if (!enabled_) return NofWholePoolResult::kDisabled;
        if (!available_) return NofWholePoolResult::kUnavailable;
        const auto start = reinterpret_cast<uintptr_t>(ptr);
        if (endpoint.empty() || !Valid(start, size))
            return NofWholePoolResult::kFailed;
        if (!NofWholePoolEndpointIsUrma(endpoint))
            return NofWholePoolResult::kNotUrma;

        std::shared_ptr<Slot> slot;
        std::shared_ptr<Pool> pool;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto next = pools_.upper_bound(start);
            if (next == pools_.begin()) return NofWholePoolResult::kUntracked;
            auto it = std::prev(next);
            pool = it->second;
            if (start + size > it->first + pool->size)
                return NofWholePoolResult::kUntracked;
            if (pool->closing) return NofWholePoolResult::kClosing;
            auto &entry = pool->slots[endpoint];
            if (!entry) entry = std::make_shared<Slot>();
            slot = entry;
            lease = std::make_shared<Borrow>(pool);
        }

        // Only other first users of this endpoint/buffer wait for the driver.
        // Cache failures until re-registration to avoid a retry storm.
        std::call_once(slot->once, [&] {
            const auto t0 = std::chrono::steady_clock::now();
            if (register_fn_)
                slot->token = register_fn_(endpoint, pool->ptr, pool->size);
            const auto elapsed =
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0)
                    .count();
            if (!slot->token) {
                LOG(ERROR) << "NoF whole-pool registration failed endpoint="
                           << endpoint << " base=" << pool->ptr
                           << " size=" << pool->size << " strict=" << strict_;
                return;
            }
            LOG(INFO) << "NoF whole-pool registered endpoint=" << endpoint
                      << " base=" << pool->ptr << " size=" << pool->size
                      << " elapsed_us=" << elapsed;
        });
        return slot->token ? NofWholePoolResult::kRegistered
                           : NofWholePoolResult::kFailed;
    }

    void Untrack(void *ptr) {
        const auto start = reinterpret_cast<uintptr_t>(ptr);
        std::shared_ptr<Pool> pool;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = pools_.find(start);
            if (it == pools_.end() || it->second->closing) return;
            pool = it->second;
            if (--pool->owners) return;
            pool->closing = true;
        }
        {
            std::unique_lock<std::mutex> lock(pool->mutex);
            pool->drained.wait(lock, [&] { return pool->users == 0; });
        }
        // Keep the closing range visible until SPDK has removed the region.
        pool->slots.clear();
        std::lock_guard<std::mutex> lock(mutex_);
        pools_.erase(start);
    }

   private:
    static bool Valid(uintptr_t base, size_t size) {
        return base != 0 && size != 0 && size <= UINTPTR_MAX - base;
    }

    struct Slot {
        std::once_flag once;
        std::shared_ptr<void> token;
    };

    struct Pool {
        Pool(void *p, size_t n) : ptr(p), size(n) {}
        void *const ptr;
        const size_t size;
        bool closing = false;
        size_t owners = 1;
        std::unordered_map<std::string, std::shared_ptr<Slot>> slots;
        std::mutex mutex;
        std::condition_variable drained;
        size_t users = 0;
    };

    struct Borrow {
        explicit Borrow(std::shared_ptr<Pool> p) : pool(std::move(p)) {
            std::lock_guard<std::mutex> lock(pool->mutex);
            ++pool->users;
        }
        ~Borrow() {
            std::lock_guard<std::mutex> lock(pool->mutex);
            if (--pool->users == 0) pool->drained.notify_all();
        }
        std::shared_ptr<Pool> pool;
    };

    const RangeFn range_fn_;
    const RegisterFn register_fn_;
    const bool enabled_;
    const bool available_;
    const bool strict_;
    std::mutex mutex_;
    std::map<uintptr_t, std::shared_ptr<Pool>> pools_;
};

}  // namespace mooncake
