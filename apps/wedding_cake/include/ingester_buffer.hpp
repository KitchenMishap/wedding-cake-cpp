#pragma once

#include "types.hpp"

#include <algorithm>
#include <cassert>
#include <concepts>
#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>
#include <ranges>
#include <shared_mutex>
#include <vector>

#include "concepts_lookup.hpp"

namespace wedding_cake {

template<size_t HashBytesCount>
class IngesterBuffer {
public:
    using HashItem = std::optional<HashBytes<HashBytesCount>>;
    using BatchType = std::vector<HashItem>;

    explicit IngesterBuffer(
        size_t initial_downstream_remaining_capacity,
        GlobalPi initial_first_global_pi,
        std::mutex& pin_and_lock_mutex);

    IngesterBuffer(const IngesterBuffer&) = delete;
    IngesterBuffer& operator=(const IngesterBuffer&) = delete;

    // =========================================================================
    // PASSIVE INPUT INTERFACE (For Client Feed Thread)
    // =========================================================================

    /// Feeds a block of hashes into the RAM buffer.
    /// BLOCKS when buffer_.size() >= downstream_remaining_capacity_ (Backpressure).
    void feed_block_of_hashes(BatchType block);

    /// Requests an immediate flush of queued hashes (e.g., end-of-stream signal).
    /// BLOCKS until the worker processes the batch and completes physical flush.
    void flush();

    /// Wakes all waiting threads for clean pipeline shutdown.
    void stop();

    // =========================================================================
    // PASSIVE OUTPUT INTERFACE (For IngesterTransitionWorker Thread)
    // =========================================================================

    /// Blocks until buffer holds >= downstream_remaining_capacity_ hashes OR flush() is requested.
    /// Executes `func` INSIDE the lock to guarantee atomic backpressure updates.
    ///
    /// @tparam Func Signature: size_t(BatchType& batch, bool is_flushing)
    ///         MUST RETURN the new remaining capacity of the downstream target!
    template<typename Func>
    requires std::invocable<Func, BatchType&, bool>
    void with_at_least_n_hashes(Func&& func);

    [[nodiscard]] size_t size() const;
    [[nodiscard]] size_t downstream_remaining_capacity() const;

    //---------------------------
    // Support Lookupable concept
    //---------------------------
    [[nodiscard]] GlobalPi first_offset() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return first_offset_unlocked();
    }
    [[nodiscard]] GlobalPi next_offset() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return next_offset_unlocked();
    }
    [[nodiscard]] std::optional<HashBytes<HashBytesCount>> forward_lookup(GlobalPi global_pi) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return forward_lookup_unlocked(global_pi);
    }
    [[nodiscard]] GlobalPi reverse_lookup(const HashBytes<HashBytesCount>& hash) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return reverse_lookup_unlocked(hash);
    }

    // And these for when you already obtained the lock
    [[nodiscard]] GlobalPi first_offset_unlocked() const;
    [[nodiscard]] GlobalPi next_offset_unlocked() const;
    [[nodiscard]] std::optional<HashBytes<HashBytesCount>> forward_lookup_unlocked(GlobalPi global_pi) const;
    [[nodiscard]] GlobalPi reverse_lookup_unlocked(const HashBytes<HashBytesCount>& hash) const;

private:
    size_t downstream_remaining_capacity_;
    BatchType buffer_;
    std::map<HashBytes<HashBytesCount>, LocalPi> reverse_lookup_map_;
    GlobalPi first_global_pi_;

    std::mutex& mutex_;

    std::condition_variable can_feed_cv_;
    std::condition_variable has_items_cv_;
    std::condition_variable flush_done_cv_;

    bool please_flush_{false};
    bool stopping_{false};
};

static_assert(Lookupable<IngesterBuffer<32>, 32>,
              "IngesterBuffer<32> must fulfill the Lookupable concept");

template <size_t HashBytesCount>
IngesterBuffer<HashBytesCount>::IngesterBuffer(
    size_t initial_downstream_remaining_capacity,
    const GlobalPi initial_first_global_pi,
    std::mutex& pin_and_lock_mutex)
    : downstream_remaining_capacity_(initial_downstream_remaining_capacity)
    , first_global_pi_(initial_first_global_pi)
    , mutex_(pin_and_lock_mutex)
{
    assert(downstream_remaining_capacity_ > 0
        // ToDo: not currently convinced that this is a valid invariant
        && "IngestorBuffer: We should always find some downstream capacity at startup");
}

/// Feeds a block of hashes into the RAM buffer.
/// BLOCKS when buffer_.size() >= downstream_remaining_capacity_ (Backpressure).
template <size_t HashBytesCount>
void IngesterBuffer<HashBytesCount>::feed_block_of_hashes(BatchType block)
{
    if (block.empty()) return;

    std::unique_lock lock(mutex_);

    // Backpressure: Block while queued RAM items meet or exceed current target capacity
    can_feed_cv_.wait(lock, [this]() {
        return buffer_.size() < downstream_remaining_capacity_ || stopping_;
    });

    if (stopping_) return;

    // Insert for reverse lookup
    auto local_pi_int = buffer_.size();
    for (const auto& optional_hash : block) {
        if (optional_hash.has_value()) {
            reverse_lookup_map_[optional_hash.value()] = LocalPi(local_pi_int);
        }
        ++local_pi_int;
    }

    // Insert (move) for forward lookup & downstream consumption
    buffer_.insert(
        buffer_.end(),
        std::make_move_iterator(block.begin()),
        std::make_move_iterator(block.end())
    );

    has_items_cv_.notify_one();
}

/// Requests an immediate flush of queued hashes (e.g., end-of-stream signal).
/// BLOCKS until the worker processes the batch and completes physical flush.
template <size_t HashBytesCount>
void IngesterBuffer<HashBytesCount>::flush()
{
    std::unique_lock lock(mutex_);
    if (buffer_.empty()) return;

    please_flush_ = true;
    has_items_cv_.notify_one();

    flush_done_cv_.wait(lock, [this]() {
        return !please_flush_ || stopping_;
    });
}

/// Wakes all waiting threads for clean pipeline shutdown.
template <size_t HashBytesCount>
void IngesterBuffer<HashBytesCount>::stop()
{
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
        please_flush_ = false;
    }
    can_feed_cv_.notify_all();
    has_items_cv_.notify_all();
    flush_done_cv_.notify_all();
}

template<size_t HashBytesCount>
template<typename Func>
requires std::invocable<Func, typename IngesterBuffer<HashBytesCount>::BatchType&, bool>
void IngesterBuffer<HashBytesCount>::with_at_least_n_hashes(Func&& func) {
    static_assert(
        std::same_as<std::invoke_result_t<Func, BatchType&, bool>, size_t>,
        "IngestorBuffer::with_at_least_n_hashes callback must return size_t");
    std::unique_lock lock(mutex_);

    // 1. Wait until buffer reaches current target capacity OR a flush is requested
    has_items_cv_.wait(lock, [this]() {
        return buffer_.size() >= downstream_remaining_capacity_ || please_flush_ || stopping_;
    });

    if (stopping_ && buffer_.empty()) return;   // ToDo: Do we really want to wait for buffer empty when stopping?

    bool is_flush_active = please_flush_;

    // 2. Execute consumer lambda UNDER THE LOCK
    // Passes buffer_ reference directly; func() consumes items from buffer_
    const size_t buffer_size_sent = buffer_.size();
    const size_t new_remaining_capacity = func(buffer_, is_flush_active);
    assert(buffer_.empty()
        && "IngestorBuffer: Lambda should always empty the buffer");
    assert(new_remaining_capacity > 0
        && "IngestorBuffer: We should always find some remaining downstream capacity after lambda");

    // 3. Atomically update target capacity from returned remaining space
    downstream_remaining_capacity_ = new_remaining_capacity;

    // 4. Update our first_global_pi_ which has now changed
    first_global_pi_ = GlobalPi(first_global_pi_.to_int() + buffer_size_sent);

    // 5. Empty the reverse lookup map too
    reverse_lookup_map_.clear();

    if (is_flush_active) {
        please_flush_ = false;
        flush_done_cv_.notify_all();
    }

    // 6. Notify any producer threads waiting on backpressure
    can_feed_cv_.notify_all();
}


template <size_t HashBytesCount>
[[nodiscard]] size_t IngesterBuffer<HashBytesCount>::size() const {
    std::lock_guard lock(mutex_);
    return buffer_.size();
}

template <size_t HashBytesCount>
[[nodiscard]] size_t IngesterBuffer<HashBytesCount>::downstream_remaining_capacity() const {
    std::lock_guard lock(mutex_);
    return downstream_remaining_capacity_;
}

template <size_t HashBytesCount>
GlobalPi IngesterBuffer<HashBytesCount>::first_offset_unlocked() const
{
    return first_global_pi_;
}

template <size_t HashBytesCount>
GlobalPi IngesterBuffer<HashBytesCount>::next_offset_unlocked() const
{
    return first_global_pi_ + LocalPi(buffer_.size());
}

template <size_t HashBytesCount>
std::optional<HashBytes<HashBytesCount>> IngesterBuffer<HashBytesCount>::forward_lookup_unlocked(GlobalPi global_pi) const
{
    MISHAP_ASSERT(global_pi >= first_offset_unlocked(), "Cannot forward lookup on global pi that is outside buffer");
    MISHAP_ASSERT(global_pi <= next_offset_unlocked(), "Cannot forward lookup on global pi that is outside buffer");
    {
        const auto local_pi_int = distance(global_pi, first_global_pi_);
        return buffer_[local_pi_int];
    }
}

template <size_t HashBytesCount>
GlobalPi IngesterBuffer<HashBytesCount>::reverse_lookup_unlocked(const HashBytes<HashBytesCount>& hash) const
{
    auto it = reverse_lookup_map_.find(hash);
    if (it != reverse_lookup_map_.end()) {
        return it->second + first_global_pi_;
    }
    return GLOBAL_PI_NO_MATCH;
}

} // namespace wedding_cake