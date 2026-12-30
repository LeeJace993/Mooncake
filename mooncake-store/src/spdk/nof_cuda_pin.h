// CUDA portion of the NoF memory provider. Only built with USE_NOF_GPU_DIRECT.
#pragma once

#include <cuda.h>
#include <glog/logging.h>

#include <cerrno>
#include <cstddef>
#include <memory>
#include <mutex>
#include <new>
#include <unordered_map>
#include <utility>

namespace mooncake {

// The provider is process-wide. The first device to register it need not be
// the device backing a later pin. Keep a reference in each outstanding handle
// so export_dmabuf can push its context until unpin.
struct CudaPrimaryContext {
    CUdevice device{};
    CUcontext ctx{nullptr};

    CudaPrimaryContext() = default;
    CudaPrimaryContext(const CudaPrimaryContext&) = delete;
    CudaPrimaryContext& operator=(const CudaPrimaryContext&) = delete;

    ~CudaPrimaryContext() {
        if (ctx) cuDevicePrimaryCtxRelease(device);
    }
};

class CudaPrimaryContexts {
   public:
    CUresult Acquire(int ordinal, std::shared_ptr<CudaPrimaryContext>& out) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& slot = contexts_[ordinal];
        if (!slot) {
            auto entry = std::make_shared<CudaPrimaryContext>();
            CUresult rc = cuDeviceGet(&entry->device, ordinal);
            if (rc != CUDA_SUCCESS) return rc;
            CUcontext ctx = nullptr;
            rc = cuDevicePrimaryCtxRetain(&ctx, entry->device);
            if (rc != CUDA_SUCCESS) return rc;
            entry->ctx = ctx;
            slot = std::move(entry);
        }
        out = slot;
        return CUDA_SUCCESS;
    }

   private:
    std::mutex mutex_;
    std::unordered_map<int, std::shared_ptr<CudaPrimaryContext>> contexts_;
};

// The caller still owns the actual allocation until I/O completes.
struct NofCudaPinHandle {
    CUcontext ctx;
    CUdeviceptr alloc_base;
    size_t alloc_size;
    void* orig_addr;
    std::shared_ptr<CudaPrimaryContext> primary;
};

inline int NofCudaPin(void* provider_ctx, void* addr, size_t length,
                      void** pin_handle) {
    if (!pin_handle) return -EINVAL;
    *pin_handle = nullptr;
    if (!addr || !length) return -EINVAL;
    const auto address = reinterpret_cast<CUdeviceptr>(addr);
    CUcontext ctx = nullptr;
    CUresult rc =
        cuPointerGetAttribute(&ctx, CU_POINTER_ATTRIBUTE_CONTEXT, address);
    if (rc != CUDA_SUCCESS) {
        LOG_FIRST_N(ERROR, 5)
            << "NoF CUDA pin: pointer context query failed rc=" << rc;
        return -EIO;
    }

    int ordinal = -1;
    std::shared_ptr<CudaPrimaryContext> primary;
    if (!ctx) {
        // VMM pointers may have no owning context. A transfer thread can
        // have no current context, or a current context for a different GPU.
        rc = cuPointerGetAttribute(
            &ordinal, CU_POINTER_ATTRIBUTE_DEVICE_ORDINAL, address);
        if (rc != CUDA_SUCCESS || ordinal < 0 || !provider_ctx) {
            LOG_FIRST_N(ERROR, 5)
                << "NoF CUDA pin: VMM device query failed rc=" << rc
                << " device=" << ordinal;
            return -EIO;
        }
        auto* cache = static_cast<CudaPrimaryContexts*>(provider_ctx);
        try {
            rc = cache->Acquire(ordinal, primary);
        } catch (const std::bad_alloc&) {
            return -ENOMEM;
        }
        if (rc != CUDA_SUCCESS || !primary || !primary->ctx) {
            LOG_FIRST_N(ERROR, 5)
                << "NoF CUDA pin: primary context failed rc=" << rc
                << " device=" << ordinal;
            return -EIO;
        }
        ctx = primary->ctx;
    }

    rc = cuCtxPushCurrent(ctx);
    if (rc != CUDA_SUCCESS) {
        LOG_FIRST_N(ERROR, 5)
            << "NoF CUDA pin: cuCtxPushCurrent failed rc=" << rc;
        return -EIO;
    }
    CUdeviceptr base = 0;
    size_t size = 0;
    rc = cuMemGetAddressRange(&base, &size, address);
    CUcontext popped = nullptr;
    CUresult pop_rc = cuCtxPopCurrent(&popped);
    if (pop_rc != CUDA_SUCCESS || popped != ctx) {
        LOG_FIRST_N(ERROR, 5)
            << "NoF CUDA pin: cuCtxPopCurrent failed rc=" << pop_rc;
        return -EIO;
    }
    if (rc != CUDA_SUCCESS || !base || address < base ||
        address - base >= size || length > size - (address - base)) {
        LOG_FIRST_N(ERROR, 5)
            << "NoF CUDA pin: invalid mapped range rc=" << rc
            << " context=" << (primary ? "primary" : "pointer")
            << " addr=" << addr << " length=" << length << " base=" << base
            << " size=" << size;
        return -EIO;
    }
    if (primary) {
        LOG_FIRST_N(INFO, 3)
            << "NoF CUDA pin: VMM primary context device=" << ordinal
            << " base=" << base << " size=" << size
            << " offset=" << address - base << " length=" << length;
    }

    auto* handle = new (std::nothrow)
        NofCudaPinHandle{ctx, base, size, addr, std::move(primary)};
    if (!handle) return -ENOMEM;
    *pin_handle = handle;
    return 0;
}

inline void NofCudaUnpin(void*, void* pin_handle) {
    delete static_cast<NofCudaPinHandle*>(pin_handle);
}

}  // namespace mooncake
