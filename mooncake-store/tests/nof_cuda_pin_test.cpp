// Test the pin callback with driver stubs and the real CUDA declarations.
#include "../src/spdk/nof_cuda_pin.h"

#include <gtest/gtest.h>

#include <atomic>
#include <thread>
#include <vector>

namespace {
constexpr CUdeviceptr kBase = 0x100000;
constexpr size_t kSize = 4096;
CUcontext context(int id) {
    static int handles[4];
    return reinterpret_cast<CUcontext>(&handles[id]);
}
thread_local CUcontext current = nullptr;
thread_local CUcontext saved = nullptr;
thread_local CUcontext owner = nullptr;
thread_local int ordinal = 1;
thread_local bool range_error = false;
thread_local bool retain_error = false;
std::atomic<int> retains[2]{}, releases[2]{};
}  // namespace

CUresult CUDAAPI cuPointerGetAttribute(void* out, CUpointer_attribute attr,
                                       CUdeviceptr) {
    if (attr == CU_POINTER_ATTRIBUTE_CONTEXT)
        *static_cast<CUcontext*>(out) = owner;
    else if (attr == CU_POINTER_ATTRIBUTE_DEVICE_ORDINAL)
        *static_cast<int*>(out) = ordinal;
    else
        return CUDA_ERROR_INVALID_VALUE;
    return CUDA_SUCCESS;
}

CUresult CUDAAPI cuDeviceGet(CUdevice* dev, int id) {
    if (id < 0 || id > 1) return CUDA_ERROR_INVALID_DEVICE;
    *dev = id;
    return CUDA_SUCCESS;
}

CUresult CUDAAPI cuDevicePrimaryCtxRetain(CUcontext* ctx, CUdevice dev) {
    if (retain_error) return CUDA_ERROR_OUT_OF_MEMORY;
    ++retains[dev];
    *ctx = context(dev);
    return CUDA_SUCCESS;
}

CUresult CUDAAPI cuDevicePrimaryCtxRelease(CUdevice dev) {
    ++releases[dev];
    return CUDA_SUCCESS;
}

CUresult CUDAAPI cuCtxPushCurrent(CUcontext ctx) {
    saved = current;
    current = ctx;
    return CUDA_SUCCESS;
}

CUresult CUDAAPI cuCtxPopCurrent(CUcontext* ctx) {
    *ctx = current;
    current = saved;
    return CUDA_SUCCESS;
}

CUresult CUDAAPI cuMemGetAddressRange(CUdeviceptr* base, size_t* size,
                                      CUdeviceptr) {
    if (current != (owner ? owner : context(ordinal)))
        return CUDA_ERROR_INVALID_CONTEXT;
    if (range_error) return CUDA_ERROR_INVALID_VALUE;
    *base = kBase;
    *size = kSize;
    return CUDA_SUCCESS;
}

namespace mooncake {
namespace {
class NofCudaPinTest : public ::testing::Test {
   protected:
    void SetUp() override {
        current = saved = owner = nullptr;
        ordinal = 1;
        range_error = retain_error = false;
        for (int i = 0; i < 2; ++i) retains[i] = releases[i] = 0;
    }
    void* ptr = reinterpret_cast<void*>(kBase + 128);
};

TEST_F(NofCudaPinTest, WorkerWithoutContext) {
    void* pin = nullptr;
    {
        CudaPrimaryContexts cache;
        ASSERT_EQ(NofCudaPin(&cache, ptr, 512, &pin), 0);
        EXPECT_EQ(current, nullptr);
        EXPECT_EQ(static_cast<NofCudaPinHandle*>(pin)->ctx, context(1));
    }
    // A pending DMA-BUF export can outlive the cache's reference.
    EXPECT_EQ(releases[1], 0);
    NofCudaUnpin(nullptr, pin);
    EXPECT_EQ(releases[1], 1);
}

TEST_F(NofCudaPinTest, OrdinaryAllocationKeepsItsOwnContext) {
    CudaPrimaryContexts cache;
    owner = context(2);
    current = context(3);
    void* pin = nullptr;
    ASSERT_EQ(NofCudaPin(&cache, ptr, 512, &pin), 0);
    EXPECT_EQ(static_cast<NofCudaPinHandle*>(pin)->ctx, owner);
    EXPECT_EQ(current, context(3));
    NofCudaUnpin(nullptr, pin);
    EXPECT_EQ(retains[1], 0);
}

TEST_F(NofCudaPinTest, FailedRetainDoesNotPoisonCache) {
    CudaPrimaryContexts cache;
    current = context(0);
    void* pin = nullptr;
    retain_error = true;
    EXPECT_EQ(NofCudaPin(&cache, ptr, 512, &pin), -EIO);
    EXPECT_EQ(pin, nullptr);
    EXPECT_EQ(releases[1], 0);
    EXPECT_EQ(current, context(0));
    retain_error = false;
    ASSERT_EQ(NofCudaPin(&cache, ptr, 512, &pin), 0);
    EXPECT_EQ(current, context(0));
    NofCudaUnpin(&cache, pin);
}

TEST_F(NofCudaPinTest, ConcurrentPinsUseOneRetainPerDevice) {
    {
        CudaPrimaryContexts cache;
        std::vector<std::thread> workers;
        for (int i = 0; i < 8; ++i) {
            workers.emplace_back([&, i] {
                ordinal = i % 2;
                current = context(1 - ordinal);
                for (int j = 0; j < 100; ++j) {
                    void* pin = nullptr;
                    auto addr = reinterpret_cast<void*>(kBase + ordinal * 256);
                    ASSERT_EQ(NofCudaPin(&cache, addr, 128, &pin), 0);
                    EXPECT_EQ(current, context(1 - ordinal));
                    NofCudaUnpin(&cache, pin);
                }
            });
        }
        for (auto& worker : workers) worker.join();
    }
    for (int i = 0; i < 2; ++i) {
        EXPECT_EQ(retains[i], 1);
        EXPECT_EQ(releases[i], 1);
    }
}

TEST_F(NofCudaPinTest, RestoresWorkerAndRejectsInvalidRanges) {
    CudaPrimaryContexts cache;
    current = context(0);
    void* pin = nullptr;
    range_error = true;
    EXPECT_EQ(NofCudaPin(&cache, ptr, 1, &pin), -EIO);
    EXPECT_EQ(current, context(0));
    range_error = false;
    EXPECT_EQ(NofCudaPin(&cache, ptr, kSize, &pin), -EIO);
    EXPECT_EQ(current, context(0));
    ordinal = -1;
    EXPECT_NE(NofCudaPin(&cache, ptr, 1, &pin), 0);
    EXPECT_EQ(current, context(0));
    EXPECT_EQ(pin, nullptr);
}
}  // namespace
}  // namespace mooncake
