// Whole-pool registrar bookkeeping with injected range/register functions.
// No GPU, SPDK, or Store runtime is required.
#include "nof_whole_pool_registrar.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr char kUrmaNs1[] =
    "trtype:URMA adrfam:IPv4 traddr:10.0.0.1 trsvcid:4420 subnqn:nqn.test ns:1";
constexpr char kUrmaNs2[] =
    "trtype:URMA adrfam:IPv4 traddr:10.0.0.1 trsvcid:4420 subnqn:nqn.test ns:2";
constexpr char kRdma[] =
    "trtype:RDMA adrfam:IPv4 traddr:10.0.0.1 trsvcid:4420 subnqn:nqn.test ns:1";

constexpr uintptr_t kBase = 0x100000000ULL;
constexpr size_t kAllocSize = 64ULL << 20;
constexpr size_t kBlock = 1ULL << 20;

using mooncake::NofWholePoolRegistrar;
using mooncake::NofWholePoolResult;

struct Backend {
    std::atomic<int> range_calls{0};
    std::atomic<int> register_calls{0};
    bool range_ok = true;
    bool register_ok = true;
    uintptr_t base = kBase;
    size_t alloc_size = kAllocSize;
    std::mutex tokens_mutex;
    std::vector<std::weak_ptr<void>> tokens;

    NofWholePoolRegistrar::RangeFn RangeFn() {
        return [this](void *, size_t, void **out_base, size_t *out_size) {
            range_calls.fetch_add(1);
            if (!range_ok) return false;
            *out_base = reinterpret_cast<void *>(base);
            *out_size = alloc_size;
            return true;
        };
    }

    NofWholePoolRegistrar::RegisterFn RegisterFn() {
        return [this](const std::string &, void *, size_t) {
            register_calls.fetch_add(1);
            if (!register_ok) return std::shared_ptr<void>();
            auto token = std::make_shared<int>(1);
            std::lock_guard<std::mutex> lock(tokens_mutex);
            tokens.push_back(token);
            return std::shared_ptr<void>(std::move(token));
        };
    }

    size_t LiveTokens() {
        std::lock_guard<std::mutex> lock(tokens_mutex);
        size_t live = 0;
        for (const auto &token : tokens) {
            if (!token.expired()) ++live;
        }
        return live;
    }
};

void *At(size_t offset) { return reinterpret_cast<void *>(kBase + offset); }

}  // namespace

TEST(NofWholePoolRegistrar, RegistersAllocationOnceForSubRanges) {
    Backend backend;
    NofWholePoolRegistrar registrar(backend.RangeFn(), backend.RegisterFn(),
                                    true, true);

    EXPECT_EQ(registrar.EnsureRegistered(kUrmaNs1, At(0), kBlock),
              NofWholePoolResult::kRegistered);
    EXPECT_EQ(backend.register_calls.load(), 1);
    EXPECT_EQ(backend.range_calls.load(), 1);

    // A different slice of the same allocation hits the covering region
    // without touching the backend.
    EXPECT_EQ(registrar.EnsureRegistered(kUrmaNs1, At(8 * kBlock), kBlock),
              NofWholePoolResult::kRegistered);
    EXPECT_EQ(backend.register_calls.load(), 1);
    EXPECT_EQ(backend.range_calls.load(), 1);
    EXPECT_EQ(registrar.RegistrationCount(), 1u);
}

TEST(NofWholePoolRegistrar, SeparateEndpointsRegisterSeparately) {
    Backend backend;
    NofWholePoolRegistrar registrar(backend.RangeFn(), backend.RegisterFn(),
                                    true, true);

    EXPECT_EQ(registrar.EnsureRegistered(kUrmaNs1, At(0), kBlock),
              NofWholePoolResult::kRegistered);
    EXPECT_EQ(registrar.EnsureRegistered(kUrmaNs2, At(0), kBlock),
              NofWholePoolResult::kRegistered);
    EXPECT_EQ(backend.register_calls.load(), 2);
    EXPECT_EQ(registrar.RegistrationCount(), 2u);
}

TEST(NofWholePoolRegistrar, DisabledDoesNotTouchBackend) {
    Backend backend;
    NofWholePoolRegistrar registrar(backend.RangeFn(), backend.RegisterFn(),
                                    false, true);

    EXPECT_EQ(registrar.EnsureRegistered(kUrmaNs1, At(0), kBlock),
              NofWholePoolResult::kDisabled);
    EXPECT_EQ(backend.range_calls.load(), 0);
    EXPECT_EQ(backend.register_calls.load(), 0);
}

TEST(NofWholePoolRegistrar, UnavailableDoesNotTouchBackend) {
    Backend backend;
    NofWholePoolRegistrar registrar(backend.RangeFn(), backend.RegisterFn(),
                                    true, false);

    EXPECT_EQ(registrar.EnsureRegistered(kUrmaNs1, At(0), kBlock),
              NofWholePoolResult::kUnavailable);
    EXPECT_EQ(backend.range_calls.load(), 0);
    EXPECT_EQ(backend.register_calls.load(), 0);
}

TEST(NofWholePoolRegistrar, NonUrmaEndpointIsSkipped) {
    Backend backend;
    NofWholePoolRegistrar registrar(backend.RangeFn(), backend.RegisterFn(),
                                    true, true);

    EXPECT_EQ(registrar.EnsureRegistered(kRdma, At(0), kBlock),
              NofWholePoolResult::kNotUrma);
    EXPECT_EQ(backend.range_calls.load(), 0);
    EXPECT_EQ(backend.register_calls.load(), 0);
}

TEST(NofWholePoolRegistrar, NonCudaBufferIsSkipped) {
    Backend backend;
    backend.range_ok = false;
    NofWholePoolRegistrar registrar(backend.RangeFn(), backend.RegisterFn(),
                                    true, true);

    EXPECT_EQ(registrar.EnsureRegistered(kUrmaNs1, At(0), kBlock),
              NofWholePoolResult::kNotCuda);
    EXPECT_EQ(backend.register_calls.load(), 0);
}

TEST(NofWholePoolRegistrar, RegistrationFailureIsReportedAndRetried) {
    Backend backend;
    backend.register_ok = false;
    NofWholePoolRegistrar registrar(backend.RangeFn(), backend.RegisterFn(),
                                    true, true);

    EXPECT_EQ(registrar.EnsureRegistered(kUrmaNs1, At(0), kBlock),
              NofWholePoolResult::kFailed);
    EXPECT_EQ(registrar.RegistrationCount(), 0u);

    // A failed attempt is not cached as covered: the next I/O tries again.
    backend.register_ok = true;
    EXPECT_EQ(registrar.EnsureRegistered(kUrmaNs1, At(0), kBlock),
              NofWholePoolResult::kRegistered);
    EXPECT_EQ(backend.register_calls.load(), 2);
    EXPECT_EQ(registrar.RegistrationCount(), 1u);
}

TEST(NofWholePoolRegistrar, AllocationSmallerThanBufferFails) {
    Backend backend;
    backend.alloc_size = kBlock / 2;
    NofWholePoolRegistrar registrar(backend.RangeFn(), backend.RegisterFn(),
                                    true, true);

    EXPECT_EQ(registrar.EnsureRegistered(kUrmaNs1, At(0), kBlock),
              NofWholePoolResult::kFailed);
    EXPECT_EQ(backend.register_calls.load(), 0);
}

TEST(NofWholePoolRegistrar, RejectsEmptyArguments) {
    Backend backend;
    NofWholePoolRegistrar registrar(backend.RangeFn(), backend.RegisterFn(),
                                    true, true);

    EXPECT_EQ(registrar.EnsureRegistered("", At(0), kBlock),
              NofWholePoolResult::kFailed);
    EXPECT_EQ(registrar.EnsureRegistered(kUrmaNs1, nullptr, kBlock),
              NofWholePoolResult::kFailed);
    EXPECT_EQ(registrar.EnsureRegistered(kUrmaNs1, At(0), 0),
              NofWholePoolResult::kFailed);
    EXPECT_EQ(backend.range_calls.load(), 0);
    EXPECT_EQ(backend.register_calls.load(), 0);
}

TEST(NofWholePoolRegistrar, ConcurrentCallersRegisterOnce) {
    Backend backend;
    NofWholePoolRegistrar registrar(backend.RangeFn(), backend.RegisterFn(),
                                    true, true);

    constexpr int kThreads = 8;
    constexpr int kCallsPerThread = 64;
    std::atomic<int> registered{0};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < kCallsPerThread; ++i) {
                const size_t block_index =
                    (static_cast<size_t>(t) * kCallsPerThread +
                     static_cast<size_t>(i)) %
                    (kAllocSize / kBlock);
                if (registrar.EnsureRegistered(
                        kUrmaNs1, At(block_index * kBlock), kBlock) ==
                    NofWholePoolResult::kRegistered) {
                    registered.fetch_add(1);
                }
            }
        });
    }
    for (auto &thread : threads) thread.join();

    EXPECT_EQ(registered.load(), kThreads * kCallsPerThread);
    EXPECT_EQ(backend.register_calls.load(), 1);
    EXPECT_EQ(registrar.RegistrationCount(), 1u);
}

TEST(NofWholePoolRegistrar, TokensStayAlive) {
    Backend backend;
    NofWholePoolRegistrar registrar(backend.RangeFn(), backend.RegisterFn(),
                                    true, true);

    EXPECT_EQ(registrar.EnsureRegistered(kUrmaNs1, At(0), kBlock),
              NofWholePoolResult::kRegistered);
    // The registrar owns the region until the process exits.
    EXPECT_EQ(backend.LiveTokens(), 1u);
}
