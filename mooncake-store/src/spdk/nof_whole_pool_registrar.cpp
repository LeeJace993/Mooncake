/**
 * nof_whole_pool_registrar.cpp — production wiring for the NoF whole-pool
 * registrar. Compiled only with USE_NOF_URMA; see
 * include/nof_whole_pool_registrar.h for the design.
 */
#include "nof_whole_pool_registrar.h"

#include <cstdlib>
#include <strings.h>

#if defined(USE_NOF_GPU_DIRECT)
#include "nof_cuda_pin.h"
#include "spdk/nof_memory_domain.h"
#endif

namespace mooncake {
namespace {

bool WholePoolEnabledFromEnv() {
    const char *value = std::getenv("MC_NOF_WHOLE_POOL_REGISTER");
    if (value == nullptr) return false;
    return strcasecmp(value, "1") == 0 || strcasecmp(value, "true") == 0 ||
           strcasecmp(value, "yes") == 0 || strcasecmp(value, "on") == 0;
}

#if defined(USE_NOF_GPU_DIRECT)
// Resolves the CUDA allocation that owns [ptr, ptr+size). NofCudaPin already
// handles VMM pointers without an owning context and reports the allocation
// base and size, so the pin is reused instead of duplicating that logic.
bool ResolveCudaAllocation(void *ptr, size_t size, void **base,
                           size_t *alloc_size) {
    const auto info =
        NofMemoryDomainManager::GetInstance().ResolveBuffer(ptr, size);
    if (info.type != NofMemoryType::kCuda) return false;
    static CudaPrimaryContexts contexts;
    void *pin_handle = nullptr;
    if (NofCudaPin(&contexts, ptr, size, &pin_handle) != 0 ||
        pin_handle == nullptr) {
        return false;
    }
    auto *handle = static_cast<NofCudaPinHandle *>(pin_handle);
    *base = reinterpret_cast<void *>(handle->alloc_base);
    *alloc_size = handle->alloc_size;
    NofCudaUnpin(&contexts, pin_handle);
    return true;
}
#else
bool ResolveCudaAllocation(void *, size_t, void **, size_t *) { return false; }
#endif

}  // namespace

NofWholePoolRegistrar &NofWholePoolRegistrar::Instance() {
    // Keep the registry itself valid during static teardown. RealClient
    // drains and removes its regions on unregister_buffer and close.
    static auto *instance = new NofWholePoolRegistrar(
        ResolveCudaAllocation, RegisterNofMemoryPool, WholePoolEnabledFromEnv(),
        NofWholePoolRegistrationAvailable(), NofWholePoolStrict());
    static const bool logged = [] {
        LOG(INFO) << "NoF whole-pool registration "
                  << (instance->enabled()
                          ? "enabled"
                          : "disabled (set MC_NOF_WHOLE_POOL_REGISTER=1 to "
                            "enable)")
                  << " strict=" << instance->strict()
                  << " spdk_whole_pool_available="
                  << (instance->available_ ? 1 : 0);
        return true;
    }();
    (void)logged;
    return *instance;
}

}  // namespace mooncake
