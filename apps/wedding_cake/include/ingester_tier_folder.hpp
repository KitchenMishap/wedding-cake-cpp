#pragma once

#include <evolving_disk_state/buffer_room.hpp>
#include <evolving_disk_state/tier_folder.hpp>

#include <condition_variable>
#include <mutex>
#include <utility>

#include "ingester_tier_hydrator.hpp"
#include "lookupable_buffer_room.hpp"

namespace wedding_cake {

template<size_t HashBytesCount>
class IngesterTierFolder {
public:
    static constexpr auto Folder = "Ingester";
    // Create folder if doesn't exist, otherwise hydrate
    explicit IngesterTierFolder(const std::filesystem::path& base_path);

    IngesterTierFolder() = delete;

    template<typename Func>
    void set_on_full_callback(Func&& cb) {
        buffer_room_.set_on_full_callback(std::forward<Func>(cb));
    }

    // --- Thread-Safe Hatchling Accessors ---

    /// Executes worker_lambda while holding an exclusive lock on hatchling_
    template<typename Func>
    decltype(auto) with_hatchling_for_write(Func&& worker_lambda) {
        std::unique_lock<std::mutex> lock(hatchling_mutex_);
        return std::forward<Func>(worker_lambda)(hatchling_);
    }

    /// Executes reader_lambda while holding the lock on hatchling_ (const view)
    template<typename Func>
    decltype(auto) with_hatchling_for_read(Func&& reader_lambda) const {
        std::unique_lock<std::mutex> lock(hatchling_mutex_);
        return std::forward<Func>(reader_lambda)(std::as_const(hatchling_));
    }

    // --- Lookup Pinning (Blocks promote_hatchling_and_spawn_next while pinned) ---

    void pin_for_lookup() const {
        std::lock_guard<std::mutex> lock(pin_mutex_);
        ++pin_count_;
    }

    void unpin_after_lookup() const {
        {
            std::lock_guard<std::mutex> lock(pin_mutex_);
            assert(pin_count_ > 0 && "IngesterTierFolder::unpin_after_lookup() called when not pinned");
            --pin_count_;
        }
        unpinned_cv_.notify_all();
    }

    // Keep for single-threaded initialization / diagnostics (prefer with_hatchling_for_* in concurrent code)
    [[nodiscard]] auto& hatchling() noexcept { return hatchling_; }
    [[nodiscard]] const auto& hatchling() const noexcept { return hatchling_; }
    [[nodiscard]] auto& buffer_room() noexcept {return buffer_room_;}
    [[nodiscard]] const auto& buffer_room() const noexcept {return buffer_room_;}

    void promote_hatchling_and_spawn_next();    // Worker's responsibility to call this when hatchling is full
    void flush_manifest_to_disk();

    // ToDo reconsider...
    [[nodiscard]] GlobalPi first_offset() const {
        if (!buffer_room_.empty()) {
            return buffer_room_.first_offset();
        }
        std::lock_guard<std::mutex> lock(hatchling_mutex_);
        return hatchling_.first_offset();
    }

    // ToDo reconsider...
    [[nodiscard]] GlobalPi next_offset() const {
        std::lock_guard<std::mutex> lock(hatchling_mutex_);
        return hatchling_.next_offset();
    }

private:
    std::filesystem::path tier_path_;
    const std::vector<uint64_t> sorted_offsets_found_at_startup_;

    mutable std::mutex hatchling_mutex_;
    Ingester_ST00_RemainderDonut<HashBytesCount> hatchling_;
    LookupableBufferRoom<Ingester_ST01_FilledDonut<HashBytesCount>, tier_fanout, HashBytesCount> buffer_room_;

    mutable std::mutex pin_mutex_;
    mutable std::condition_variable unpinned_cv_;
    mutable size_t pin_count_{0};

    static Ingester_ST00_RemainderDonut<HashBytesCount> create_or_hydrate_hatchling(
        const std::filesystem::path& tier_path, const std::vector<uint64_t>& sorted_offsets_found);
    void hydrate_buffer_room(const std::filesystem::path& tier_path, const std::vector<uint64_t>& sorted_offsets_found);
};

static std::vector<uint64_t> find_sorted_offsets_or_create_folder(const std::filesystem::path &tier_path);

template<size_t HashBytesCount>
inline IngesterTierFolder<HashBytesCount>::IngesterTierFolder(const std::filesystem::path& base_path)
    : tier_path_(base_path / Folder)
    , sorted_offsets_found_at_startup_(find_sorted_offsets_or_create_folder(tier_path_))
    , hatchling_(create_or_hydrate_hatchling(tier_path_, sorted_offsets_found_at_startup_))
    , buffer_room_()
{
    hydrate_buffer_room(tier_path_, sorted_offsets_found_at_startup_);
}

template<size_t HashBytesCount>
inline Ingester_ST00_RemainderDonut<HashBytesCount> IngesterTierFolder<HashBytesCount>::create_or_hydrate_hatchling(
    const std::filesystem::path& tier_path, const std::vector<uint64_t>& sorted_offsets_found) {
    // The hatchling has the highest (ie latest) offset
    if (sorted_offsets_found.empty()) {
        // If no objects exist on disk, create a RemainderDonut with offset 0
        return Ingester_ST00_RemainderDonut<HashBytesCount>(
            tier_path / evolving_disk_state::object_folder_name(0), ingester_donut_capacity);
    }
    const auto highest_offset = sorted_offsets_found.back();
    const auto hatchling_object_path = tier_path / evolving_disk_state::object_folder_name(highest_offset);
    // ToDo: What if it has evolved?
    return Ingester_ST00_RemainderDonut<HashBytesCount>(hatchling_object_path, ingester_donut_capacity);
}

template<size_t HashBytesCount>
inline void IngesterTierFolder<HashBytesCount>::hydrate_buffer_room(
    const std::filesystem::path& tier_path, const std::vector<uint64_t>& sorted_offsets_found) {
    // sorted_offsets_found should as a maximum contain IngestorFanout+1 entries (the +1 is for the hatchling)
    MISHAP_ASSERT(sorted_offsets_found.size() <= tier_fanout + 1,
        "create_or_hydrate_buffer_room(): Too many object folders found in tier");
    if (sorted_offsets_found.size() > tier_fanout + 1) {
        throw std::runtime_error("create_or_hydrate_buffer_room(): Too many object folders found in tier");
    }
    if (sorted_offsets_found.size() <= 1) {
        // No buffer room entries on disk
        return;
    }
    // The buffer room objects are all except the highest offset
    for (size_t i = 0; i < sorted_offsets_found.size() - 1; ++i) {
        const auto offset = sorted_offsets_found[i];
        const auto object_path = tier_path / evolving_disk_state::object_folder_name(offset);
        auto object_variant = ingester_hydrate_evolver_from_disk<HashBytesCount>(object_path);
        assert(std::holds_alternative<Ingester_ST01_FilledDonut<HashBytesCount>>(object_variant) &&
                   "hydrate_buffer_room(): BufferRoom on disk should only hold Ingester_ST01_FilledDonut's");
        buffer_room_.InitializeAdd(std::get<Ingester_ST01_FilledDonut<HashBytesCount>>(std::move(object_variant)));
    }
}

    template<size_t HashBytesCount>
    inline void IngesterTierFolder<HashBytesCount>::promote_hatchling_and_spawn_next() {
    // 1. Wait until no lookup currently has this tier pinned.
    //    (Do NOT hold hatchling_mutex_ while waiting, so readers can inspect hatchling_ and unpin!)
    {
        std::unique_lock<std::mutex> pin_lock(pin_mutex_);
        unpinned_cv_.wait(pin_lock, [this]() { return pin_count_ == 0; });
    }

    // 2. Atomically promote hatchling_ to ST01 and install the replacement ST00 under hatchling_mutex_.
    //    That way with_hatchling_for_read() NEVER observes a moved-from hatchling_!
    Ingester_ST01_FilledDonut<HashBytesCount> promoted_hatchling = [&]() {
        std::lock_guard<std::mutex> hatchling_lock(hatchling_mutex_);
        auto prev_offset = evolving_disk_state::object_folder_single_offset(hatchling_.object_path());
        auto new_offset = prev_offset + hatchling_.capacity();

        Ingester_ST01_FilledDonut<HashBytesCount> promoted(std::move(hatchling_));
        hatchling_ = Ingester_ST00_RemainderDonut<HashBytesCount>(
            tier_path_ / evolving_disk_state::object_folder_name(new_offset), ingester_donut_capacity);
        return promoted;
    }();

    // 3. Feed the promoted donut into BufferRoom outside hatchling_mutex_.
    //    Note: Because pin_count_ was 0 in step 1 (and Foreman pins before searching),
    //    no lookup is expecting this donut to still be in hatchling_.
    buffer_room_.Feed(std::move(promoted_hatchling));
}

template<size_t HashBytesCount>
inline void IngesterTierFolder<HashBytesCount>::flush_manifest_to_disk() {
    // ToDo
}

inline std::vector<uint64_t> find_sorted_offsets_or_create_folder(const std::filesystem::path &tier_path) {
    // This is our first chance to create the folder if it doesn't exist
    std::filesystem::create_directories(tier_path);
    // Finds and sorts offsets NNN based on subfolders named Offset_NNN/
    return evolving_disk_state::object_folder_offsets(tier_path);
}

}
