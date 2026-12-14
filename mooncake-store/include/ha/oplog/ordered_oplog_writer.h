#pragma once

#include <cstddef>
#include <cstdint>
#include <chrono>
#include <functional>
#include <memory>

#include <ylt/util/tl/expected.hpp>

#include "ha/oplog/oplog_batch_types.h"
#include "types.h"

namespace mooncake {

struct OrderedOpLogWriterConfig {
    size_t max_entries_per_batch{1024};
    // etcd 默认 --max-request-bytes 为 1.5MiB；按 base64 编码后的估算字节
    // 提前封批，避免多条中等记录拼成超过 etcd 上限的单个 value。
    size_t max_batch_bytes{1024 * 1024};
    DurablePrefix initial_durable_prefix{};
};

class OrderedOpLogWriter {
   public:
    using DurableCallback = std::function<void(const OpLogEntry&)>;
    using WriteBatchFn =
        std::function<ErrorCode(const OpLogBatchRecord&, const DurablePrefix&)>;

    class Reservation {
       public:
        Reservation();
        Reservation(Reservation&& other) noexcept;
        Reservation& operator=(Reservation&& other) noexcept;
        Reservation(const Reservation&) = delete;
        Reservation& operator=(const Reservation&) = delete;
        ~Reservation();

       private:
        friend class OrderedOpLogWriter;
        Reservation(OrderedOpLogWriter* writer, uint64_t id);

        OrderedOpLogWriter* writer_{nullptr};
        uint64_t id_{0};
    };

    class PendingHandle {
       public:
        PendingHandle();
        uint64_t sequence_id() const;

       private:
        friend class OrderedOpLogWriter;
        explicit PendingHandle(uint64_t sequence_id);

        uint64_t sequence_id_{0};
    };

    OrderedOpLogWriter(OrderedOpLogWriterConfig config,
                       WriteBatchFn write_batch);
    ~OrderedOpLogWriter();

    tl::expected<Reservation, ErrorCode> Reserve();
    tl::expected<PendingHandle, ErrorCode> Commit(Reservation&& reservation,
                                                  OpLogEntry entry,
                                                  DurableCallback callback);
    void Abort(Reservation&& reservation);

    bool IsAccepting() const;
    bool IsCallbackThread() const;
    // Waits for storage durability, independently of the callback queue.
    ErrorCode WaitDurable(uint64_t sequence_id,
                          std::chrono::milliseconds warning_interval);
    ErrorCode LastError() const;
    void Start();
    void Stop();

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace mooncake
