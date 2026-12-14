#pragma once

#include "types.hpp"

#include <cstdint>
#include <span>
#include <vector>
#include <array>
#include <cstring>
#include <cassert>
#include <filesystem>
#include <format>

// Here we define what is meant by the prefix and suffix of an N bit hash is, for a chosen prefix_bits_count = n <= 64.
// A hash is a sequence of bytes, but we consider it to be a very large number, perhaps with N=256 bits.
// When considered this way, the sequence of bytes are stored Little Endian (LSB first).
// When a hash is displayed to a user, it is displayed Big Endian (MSB first).
// Thus we consider the prefix to be the most significant bits of the hash, and the suffix to be least significant.
// The prefix is at the beginning for the user display, but corresponds to the end of the hash in memory.
// Furthermore, n = prefix_bits_count is NOT limited to being a multiple of 8 bits (bytes), nor 4 bits (nibbles).
// We introduce PrefixBytes:
//      The whole bytes subset from the hash that are enough to contain the n bit prefix.
// We introduce SuffixBytes:
//      The whole bytes subset from the hash that are enough to contain the N-n bit suffix.
// When n is not a multiple of 8, there is a hash byte that is in both PrefixBytes and SuffixBytes.
// In such a case, len(PrefixBytes) + len(SuffixBytes) = N+1 instead of N.
// ...the PrefixBytes and SuffixBytes overlap by one byte.
// PrefixBytesMasked is PrefixBytes, but with the bits masked with zeros to only contain the n bit prefix.
// SuffixBytesMasked is SuffixBytes, but with the bits masked with zeros to only contain the N-n bit suffix.
// We introduce the concept of PrefixIndex:
//      An n bit number P, stored as a uint64_t, with 0 <= P < 2^prefix_bits_count.
//      PrefixIndex corresponds to PrefixBytesShifted zero-padded to a 64 bit number.

namespace wedding_cake {

// Strong, non-allocating view wrappers
struct MsPrefixBytes {
    MsPrefixBytes() = default; // Add default ctor (binds to empty span)
    explicit MsPrefixBytes(const std::span<const std::uint8_t> span) : bytes(span) {}
    std::span<const std::uint8_t> bytes{};

    // Explicit conversions/accessors for convenience
    [[nodiscard]] constexpr auto begin() const { return bytes.begin(); }
    [[nodiscard]] constexpr auto end() const { return bytes.end(); }
    [[nodiscard]] constexpr auto size() const { return bytes.size(); }
    constexpr auto operator[](const size_t idx) const { return bytes[idx]; }
};
struct LsSuffixBytes {
    LsSuffixBytes() = default; // Add default ctor (binds to empty span)
    explicit LsSuffixBytes(const std::span<const std::uint8_t> span) : bytes(span) {}
    std::span<const std::uint8_t> bytes{};

    [[nodiscard]] constexpr auto begin() const { return bytes.begin(); }
    [[nodiscard]] constexpr auto end() const { return bytes.end(); }
    [[nodiscard]] constexpr auto size() const { return bytes.size(); }
    constexpr auto operator[](const size_t idx) const { return bytes[idx]; }
};

// Masked byte buffers (using fixed stack buffers or std::vector depending on need)
struct MsPrefixBytesMasked {
    std::vector<std::uint8_t> bytes;

    // Explicit conversions/accessors for convenience
    [[nodiscard]] constexpr auto begin() const { return bytes.begin(); }
    [[nodiscard]] constexpr auto end() const { return bytes.end(); }
    [[nodiscard]] constexpr auto size() const { return bytes.size(); }
    constexpr auto operator[](const size_t idx) const { return bytes[idx]; }

    /// Extracts the prefix bits as a right-aligned uint64_t (assumes Little-Endian byte order).
    /// We are surprised to need this fn... its call seemed to come out of nowhere?
    [[nodiscard]] uint64_t to_uint64(const size_t prefix_bits_count) const {
        MISHAP_ASSERT(prefix_bits_count <= 64, "Prefix exceeds 64 bits");
        MISHAP_ASSERT(bytes.size() * 8 >= prefix_bits_count, "Buffer too small for prefix_bits_count");

        if (prefix_bits_count == 0 || bytes.empty()) {
            return 0;
        }

        // 1. Pack Little-Endian bytes into a uint64_t (bytes[0] is LSB)
        uint64_t raw = 0;
        for (size_t i = 0; i < bytes.size(); ++i) {
            raw |= static_cast<uint64_t>(bytes[i]) << (i * 8);
        }

        // 2. Shift down by the unused padding bits at the bottom of bytes[0]
        const size_t unused_low_bits = (bytes.size() * 8) - prefix_bits_count;
        return raw >> unused_low_bits;
    }
};
struct LsSuffixBytesMasked {
    std::vector<std::uint8_t> bytes;

    [[nodiscard]] constexpr auto begin() const { return bytes.begin(); }
    [[nodiscard]] constexpr auto end() const { return bytes.end(); }
    [[nodiscard]] constexpr auto size() const { return bytes.size(); }
    constexpr auto operator[](const size_t idx) const { return bytes[idx]; }
};

struct MsPrefixIndex {
    explicit constexpr MsPrefixIndex(const uint64_t val) : value(val) {}
    uint64_t value;

    constexpr auto operator<=>(const MsPrefixIndex&) const = default;
};

// ============================================================================
// ZERO-COPY SPAN SLICERS
// ============================================================================

template<size_t HashBytesCount>
MsPrefixBytes ms_prefix_bytes(const HashBytes<HashBytesCount>& hash, const uint8_t prefix_bits_count) {
    const auto prefix_bytes_count = (prefix_bits_count + 7) / 8;
    std::span<const uint8_t> full_span(hash.bytes.data(), HashBytesCount);
    return MsPrefixBytes(full_span.subspan(HashBytesCount - prefix_bytes_count, prefix_bytes_count));
}

template<size_t HashBytesCount>
LsSuffixBytes ls_suffix_bytes(const HashBytes<HashBytesCount>& hash, const uint8_t prefix_bits_count) {
    const auto suffix_bits_count = HashBytesCount * 8 - prefix_bits_count;
    const auto suffix_bytes_count = (suffix_bits_count + 7) / 8;
    std::span<const uint8_t> full_span(hash.bytes.data(), HashBytesCount);
    return LsSuffixBytes(full_span.subspan(0, suffix_bytes_count));
}

// A utility for constructing an MsPrefixBytes given a prefix index
template<size_t HashBytesCount>
[[nodiscard]] MsPrefixBytes ms_prefix_bytes(
        const uint64_t prefix_index,
        const uint8_t prefix_bits_count,
        HashBytes<HashBytesCount>& scratch) noexcept
{
    assert(prefix_bits_count <= 64 && "Prefix exceeds 64 bits");
    assert(prefix_bits_count <= HashBytesCount * 8 && "Prefix exceeds hash bit width");

    if (prefix_bits_count == 0) {
        return MsPrefixBytes{};
    }

    const size_t prefix_bytes_count = (prefix_bits_count + 7) / 8;
    const size_t unused_low_bits = (prefix_bytes_count * 8) - prefix_bits_count;

    const uint64_t max_bits_mask = (prefix_bits_count == 64)
        ? ~0ULL
        : ((1ULL << prefix_bits_count) - 1);
    const uint64_t shifted = (prefix_index & max_bits_mask) << unused_low_bits;

    const size_t start_offset = HashBytesCount - prefix_bytes_count;
    for (size_t i = 0; i < prefix_bytes_count; ++i) {
        scratch.bytes[start_offset + i] = static_cast<std::uint8_t>((shifted >> (i * 8)) & 0xFFu);
    }

    std::span<const std::uint8_t> full_span(scratch.bytes.data(), HashBytesCount);
    return MsPrefixBytes(full_span.subspan(start_offset, prefix_bytes_count));
}

// ============================================================================
// MASKED BYTE EXTRACTORS
// ============================================================================

template<size_t HashBytesCount>
MsPrefixBytesMasked ms_prefix_bytes_masked(const HashBytes<HashBytesCount>& hash, const uint8_t prefix_bits_count) {
    const auto prefix_bytes_count = (prefix_bits_count + 7) / 8;
    auto span = ms_prefix_bytes(hash, prefix_bits_count);

    MsPrefixBytesMasked vec{std::vector<std::uint8_t>(span.begin(), span.end())};
    const auto num_zero_bits = prefix_bytes_count * 8 - prefix_bits_count;
    if (num_zero_bits > 0) {
        // Zero out the lowest unused bits in the least significant byte of the prefix
        const uint8_t mask = static_cast<uint8_t>(0xFFu << num_zero_bits);
        vec.bytes[0] &= mask;
    }
    return vec;
}

template<size_t HashBytesCount>
LsSuffixBytesMasked ls_suffix_bytes_masked(const HashBytes<HashBytesCount>& hash, const uint8_t prefix_bits_count) {
    auto span = ls_suffix_bytes(hash, prefix_bits_count); // Line 123 fixed!
    LsSuffixBytesMasked vec{std::vector<std::uint8_t>(span.begin(), span.end())};

    const auto suffix_bits_count = HashBytesCount * 8 - prefix_bits_count;
    const auto suffix_bytes_count = vec.size();
    const auto num_zero_bits = suffix_bytes_count * 8 - suffix_bits_count;
    if (num_zero_bits > 0) {
        // Zero out the highest unused bits in the most significant byte of the suffix
        const uint8_t mask = static_cast<uint8_t>(0xFFu >> num_zero_bits);
        vec.bytes[suffix_bytes_count - 1] &= mask;
    }
    return vec;
}

// ============================================================================
// FAST O(1) ZERO-ALLOCATION PREFIX INDEX COMPUTATION
// ============================================================================
static_assert(std::endian::native == std::endian::little, "ms_prefix_index() requires a Little-Endian architecture");

template<size_t HashBytesCount>
MsPrefixIndex ms_prefix_index(const HashBytes<HashBytesCount>& hash, const uint8_t prefix_bits_count) {
    assert(prefix_bits_count <= 64 && "Prefix index cannot exceed 64 bits");
    if (prefix_bits_count == 0) return MsPrefixIndex(0);

    // Read up to 8 bytes from the tail (MSB side) of the Little-Endian hash array
    uint64_t msb_window = 0;
    const size_t bytes_to_copy = std::min<size_t>(HashBytesCount, 8);

    std::memcpy(&msb_window, hash.bytes.data() + (HashBytesCount - bytes_to_copy), bytes_to_copy);

    // Shift window right to align the n-bit prefix to LSB of uint64_t
    const size_t unused_bits_in_window = (bytes_to_copy * 8) - prefix_bits_count;
    uint64_t result = msb_window >> unused_bits_in_window;

    return MsPrefixIndex(result);
}

constexpr MsPrefixIndex ms_prefix_index_max(const uint8_t prefix_bits_count)
{
    assert(prefix_bits_count <= 64 && "Prefix index cannot exceed 64 bits");
    if (prefix_bits_count == 0) return MsPrefixIndex(0);

    const uint64_t max_bits_mask = (prefix_bits_count == 64)
        ? ~0ULL
        : ((1ULL << prefix_bits_count) - 1);
    return MsPrefixIndex(max_bits_mask);
}

constexpr auto HASHES_ORDER_FILENAME = "HashesOrder.bin";

// Make a path such as MsPrefix/12/34/56_LsSuffixEntries.bin for an MsPrefixIndex such as 0x123456
[[nodiscard]] inline std::filesystem::path make_ms_prefix_path(
const std::filesystem::path& base_dir,
const uint8_t prefix_bits_count,
const MsPrefixIndex ms_prefix_index)
{
    if (prefix_bits_count > 64) {
        throw std::invalid_argument("prefix_bits_count cannot exceed 64");
    }

    // Case n=0: Uncompressed complete hashes stored at root of base_dir folder
    if (prefix_bits_count == 0) {
        return base_dir / "HashEntries.bin";
    }

    std::filesystem::path result = base_dir / "MsPrefix";

    // Determine total 8-bit levels needed to hold n bits (1..8 bits -> 1 level, 9..16 bits -> 2 levels)
    const size_t num_levels = (prefix_bits_count + 7) / 8;

    // Mask input to valid prefix bits for safety
    const uint64_t max_bits_mask = (prefix_bits_count == 64)
        ? ~0ULL
        : ((1ULL << prefix_bits_count) - 1);
    const uint64_t masked_index = ms_prefix_index.value & max_bits_mask;

    // Extract 8-bit chunks starting from MSB level down to LSB level
    const size_t total_allocated_bits = num_levels * 8;

    for (size_t level = 0; level < num_levels; ++level) {
        const size_t shift_amount = total_allocated_bits - ((level + 1) * 8);
        const uint8_t byte_val = static_cast<uint8_t>((masked_index >> shift_amount) & 0xFF);

        // Format as 2-digit uppercase Hex (e.g., 0A, EF, 80)
        std::string hex_str = std::format("{:02X}", byte_val);

        if (level == num_levels - 1) {
            // Leaf level file name
            result /= (hex_str + "_LsSuffixEntries.bin");
        } else {
            // Intermediate folder levels
            result /= hex_str;
        }
    }

    return result;
}

} // namespace wedding_cake