// Whole-pool registrar bookkeeping with injected range/register functions.
// No GPU, SPDK, or Store runtime is required.
#include "nof_whole_pool_registrar.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <chrono>
#include <future>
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

// Simulate a completed synchronous transfer. Async tests retain the lease.
NofWholePoolResult Submit(NofWholePoolRegistrar &registrar,
                          const std::string &endpoint, void *ptr, size_t size) {
    std::shared_ptr<void> lease;
    return registrar.Acquire(endpoint, ptr, size, lease);
}
}  // namespace

TEST(NofWholePoolRegistrar, RegistersAllocationOnceForSubRanges) {
    Backend backend;
    NofWholePoolRegistrar registrar(backend.RangeFn(), backend.RegisterFn(),
                                    true, true);
    ASSERT_EQ(registrar.Track(At(0), kAllocSize),
              NofWholePoolResult::kRegistered);

    EXPECT_EQ(Submit(registrar, kUrmaNs1, At(0), kBlock),
              NofWholePoolResult::kRegistered);
    EXPECT_EQ(backend.register_calls.load(), 1);
    EXPECT_EQ(backend.range_calls.load(), 1);

    // A different slice of the same allocation hits the covering region
    // without touching the backend.
    EXPECT_EQ(Submit(registrar, kUrmaNs1, At(8 * kBlock), kBlock),
              NofWholePoolResult::kRegistered);
    EXPECT_EQ(backend.register_calls.load(), 1);
    EXPECT_EQ(backend.range_calls.load(), 1);
    EXPECT_EQ(backend.LiveTokens(), 1u);
}

TEST(NofWholePoolRegistrar, SeparateEndpointsRegisterSeparately) {
    Backend backend;
    NofWholePoolRegistrar registrar(backend.RangeFn(), backend.RegisterFn(),
                                    true, true);
    ASSERT_EQ(registrar.Track(At(0), kAllocSize),
              NofWholePoolResult::kRegistered);

    EXPECT_EQ(Submit(registrar, kUrmaNs1, At(0), kBlock),
              NofWholePoolResult::kRegistered);
    EXPECT_EQ(Submit(registrar, kUrmaNs2, At(0), kBlock),
              NofWholePoolResult::kRegistered);
    EXPECT_EQ(backend.register_calls.load(), 2);
    EXPECT_EQ(backend.LiveTokens(), 2u);
}

TEST(NofWholePoolRegistrar, DisabledDoesNotTouchBackend) {
    Backend backend;
    NofWholePoolRegistrar registrar(backend.RangeFn(), backend.RegisterFn(),
                                    false, true);

    EXPECT_EQ(Submit(registrar, kUrmaNs1, At(0), kBlock),
              NofWholePoolResult::kDisabled);
    EXPECT_EQ(backend.range_calls.load(), 0);
    EXPECT_EQ(backend.register_calls.load(), 0);
}

TEST(NofWholePoolRegistrar, UnavailableDoesNotTouchBackend) {
    Backend backend;
    NofWholePoolRegistrar registrar(backend.RangeFn(), backend.RegisterFn(),
                                    true, false);

    EXPECT_EQ(Submit(registrar, kUrmaNs1, At(0), kBlock),
              NofWholePoolResult::kUnavailable);
    EXPECT_EQ(backend.range_calls.load(), 0);
    EXPECT_EQ(backend.register_calls.load(), 0);
}

TEST(NofWholePoolRegistrar, NonUrmaEndpointIsSkipped) {
    Backend backend;
    NofWholePoolRegistrar registrar(backend.RangeFn(), backend.RegisterFn(),
                                    true, true);
    ASSERT_EQ(registrar.Track(At(0), kAllocSize),
              NofWholePoolResult::kRegistered);

    EXPECT_EQ(Submit(registrar, kRdma, At(0), kBlock),
              NofWholePoolResult::kNotUrma);
    EXPECT_EQ(backend.range_calls.load(), 1);
    EXPECT_EQ(backend.register_calls.load(), 0);
}

TEST(NofWholePoolRegistrar, StrictRejectsMissingOrUnknownBuffers) {
    Backend backend;
    NofWholePoolRegistrar registrar(backend.RangeFn(), backend.RegisterFn(),
                                    true, true, true);
    EXPECT_FALSE(
        registrar.CanSubmit(Submit(registrar, kUrmaNs1, At(0), kBlock)));
    backend.range_ok = false;
    EXPECT_EQ(registrar.Track(At(0), kBlock), NofWholePoolResult::kNotCuda);
    for (auto result :
         {NofWholePoolResult::kUnavailable, NofWholePoolResult::kDisabled,
          NofWholePoolResult::kNotUrma, NofWholePoolResult::kFailed,
          NofWholePoolResult::kClosing, NofWholePoolResult::kNotCuda}) {
        EXPECT_FALSE(registrar.CanSubmit(result));
    }
    EXPECT_TRUE(registrar.CanSubmit(NofWholePoolResult::kRegistered));
    EXPECT_EQ(backend.register_calls.load(), 0);
}

TEST(NofWholePoolRegistrar, RegistrationFailureIsStickyUntilNewOwner) {
    Backend backend;
    backend.register_ok = false;
    NofWholePoolRegistrar registrar(backend.RangeFn(), backend.RegisterFn(),
                                    true, true, true);
    ASSERT_EQ(registrar.Track(At(0), kAllocSize),
              NofWholePoolResult::kRegistered);
    EXPECT_EQ(Submit(registrar, kUrmaNs1, At(0), kBlock),
              NofWholePoolResult::kFailed);
    backend.register_ok = true;
    EXPECT_FALSE(
        registrar.CanSubmit(Submit(registrar, kUrmaNs1, At(0), kBlock)));
    EXPECT_EQ(backend.register_calls.load(), 1);
    registrar.Untrack(At(0));
    ASSERT_EQ(registrar.Track(At(0), kAllocSize),
              NofWholePoolResult::kRegistered);
    EXPECT_EQ(Submit(registrar, kUrmaNs1, At(0), kBlock),
              NofWholePoolResult::kRegistered);
    EXPECT_EQ(backend.register_calls.load(), 2);
}

TEST(NofWholePoolRegistrar, RejectsEmptyOutsideOrWrappedRanges) {
    Backend backend;
    NofWholePoolRegistrar registrar(backend.RangeFn(), backend.RegisterFn(),
                                    true, true, true);
    auto *last = reinterpret_cast<void *>(UINTPTR_MAX - 3);
    EXPECT_EQ(registrar.Track(last, 8), NofWholePoolResult::kFailed);
    EXPECT_EQ(registrar.Track(nullptr, 1), NofWholePoolResult::kFailed);
    EXPECT_EQ(registrar.Track(At(0), 0), NofWholePoolResult::kFailed);
    EXPECT_EQ(backend.range_calls.load(), 0);
    backend.alloc_size = SIZE_MAX;
    EXPECT_EQ(registrar.Track(At(0), kBlock), NofWholePoolResult::kFailed);
    backend.alloc_size = kBlock / 2;
    EXPECT_EQ(registrar.Track(At(0), kBlock), NofWholePoolResult::kFailed);
    backend.alloc_size = kAllocSize;
    ASSERT_EQ(registrar.Track(At(kBlock), kBlock),
              NofWholePoolResult::kRegistered);
    EXPECT_EQ(registrar.Track(At(0), kAllocSize), NofWholePoolResult::kFailed);
    EXPECT_EQ(Submit(registrar, kUrmaNs1, last, 8),
              NofWholePoolResult::kFailed);
    EXPECT_EQ(Submit(registrar, "", At(kBlock), kBlock),
              NofWholePoolResult::kFailed);
    EXPECT_EQ(Submit(registrar, kUrmaNs1, At(kBlock), kBlock + 1),
              NofWholePoolResult::kUntracked);
    EXPECT_EQ(backend.register_calls.load(), 0);
}

TEST(NofWholePoolRegistrar, ConcurrentCallersRegisterOnce) {
    Backend backend;
    NofWholePoolRegistrar registrar(backend.RangeFn(), backend.RegisterFn(),
                                    true, true);
    ASSERT_EQ(registrar.Track(At(0), kAllocSize),
              NofWholePoolResult::kRegistered);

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
                if (Submit(registrar, kUrmaNs1, At(block_index * kBlock),
                           kBlock) == NofWholePoolResult::kRegistered) {
                    registered.fetch_add(1);
                }
            }
        });
    }
    for (auto &thread : threads) thread.join();

    EXPECT_EQ(registered.load(), kThreads * kCallsPerThread);
    EXPECT_EQ(backend.register_calls.load(), 1);
    EXPECT_EQ(backend.LiveTokens(), 1u);
}

TEST(NofWholePoolRegistrar, LastOwnerDrainsTasksAndInvalidatesReusedAddress) {
    Backend backend;
    NofWholePoolRegistrar registrar(backend.RangeFn(), backend.RegisterFn(),
                                    true, true, true);
    ASSERT_EQ(registrar.Track(At(0), kAllocSize),
              NofWholePoolResult::kRegistered);
    ASSERT_EQ(registrar.Track(At(0), kAllocSize),
              NofWholePoolResult::kRegistered);
    std::shared_ptr<void> lease;
    ASSERT_EQ(registrar.Acquire(kUrmaNs1, At(kBlock), kBlock, lease),
              NofWholePoolResult::kRegistered);
    registrar.Untrack(At(0));
    EXPECT_EQ(backend.LiveTokens(), 1u);

    auto drain =
        std::async(std::launch::async, [&] { registrar.Untrack(At(0)); });
    const auto until =
        std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (Submit(registrar, kUrmaNs1, At(0), kBlock) !=
               NofWholePoolResult::kClosing &&
           std::chrono::steady_clock::now() < until) {
        std::this_thread::yield();
    }
    EXPECT_EQ(Submit(registrar, kUrmaNs1, At(0), kBlock),
              NofWholePoolResult::kClosing);
    EXPECT_EQ(backend.LiveTokens(), 1u);
    EXPECT_EQ(registrar.Track(At(0), kAllocSize), NofWholePoolResult::kFailed);
    lease.reset();
    drain.get();
    EXPECT_EQ(backend.LiveTokens(), 0u);
    EXPECT_EQ(Submit(registrar, kUrmaNs1, At(0), kBlock),
              NofWholePoolResult::kUntracked);
    backend.range_ok = false;
    EXPECT_EQ(registrar.Track(At(0), kAllocSize), NofWholePoolResult::kNotCuda);
    backend.range_ok = true;
    ASSERT_EQ(registrar.Track(At(0), kAllocSize),
              NofWholePoolResult::kRegistered);
    EXPECT_EQ(Submit(registrar, kUrmaNs1, At(0), kBlock),
              NofWholePoolResult::kRegistered);
    EXPECT_EQ(backend.register_calls.load(), 2);
}

TEST(NofWholePoolRegistrar, SlowRegistrationDoesNotBlockOtherEndpoint) {
    Backend backend;
    std::promise<void> inside, resume;
    auto wait = resume.get_future().share();
    NofWholePoolRegistrar registrar(
        backend.RangeFn(),
        [&](const std::string &endpoint, void *p, size_t n) {
            if (endpoint == kUrmaNs1) {
                inside.set_value();
                wait.wait();
            }
            return backend.RegisterFn()(endpoint, p, n);
        },
        true, true, true);
    ASSERT_EQ(registrar.Track(At(0), kAllocSize),
              NofWholePoolResult::kRegistered);
    auto slow = std::async(std::launch::async, [&] {
        return Submit(registrar, kUrmaNs1, At(0), kBlock);
    });
    inside.get_future().wait();
    auto fast = std::async(std::launch::async, [&] {
        return Submit(registrar, kUrmaNs2, At(0), kBlock);
    });
    EXPECT_EQ(fast.wait_for(std::chrono::seconds(3)),
              std::future_status::ready);
    resume.set_value();
    EXPECT_EQ(slow.get(), NofWholePoolResult::kRegistered);
    EXPECT_EQ(fast.get(), NofWholePoolResult::kRegistered);
}
