// NoF pool registration for host and CUDA buffers. SPDK-free declarations
// for USE_NOF_URMA callers. Keep regions alive through completion or abort.
#pragma once

#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

namespace mooncake {

// Strict KV runs never submit an uncovered buffer or use DMA-BUF/staging.
inline bool NofWholePoolStrict() {
    static const bool strict = [] {
        const char* raw = std::getenv("MC_NOF_WHOLE_POOL_STRICT");
        return raw && std::strcmp(raw, "1") == 0;
    }();
    return strict;
}

bool NofWholePoolRegistrationAvailable();
// Caller must drain I/O, release this token, then unregister/free the buffer.
std::shared_ptr<void> RegisterNofMemoryPool(const std::string& endpoint,
                                           void* buffer, size_t size);

}  // namespace mooncake
