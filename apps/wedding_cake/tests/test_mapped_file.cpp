#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <vector>

#include <gtest/gtest.h>

#include "mapped_file.hpp"

namespace wedding_cake {
namespace {

class ScopedFileCleanup {
public:
    explicit ScopedFileCleanup(std::filesystem::path path) : path_(std::move(path)) {}
    ~ScopedFileCleanup() {
        std::error_code ec;
        std::filesystem::remove(path_, ec);
    }
    ScopedFileCleanup(const ScopedFileCleanup&) = delete;
    ScopedFileCleanup& operator=(const ScopedFileCleanup&) = delete;

private:
    std::filesystem::path path_;
};

void WriteSequentialUint64File(const std::filesystem::path& path, const std::size_t total_count) {
    constexpr std::size_t kChunkElements = (4ULL * 1024ULL * 1024ULL) / sizeof(std::uint64_t); // 4 MiB buffer
    std::vector<std::uint64_t> buffer(kChunkElements);

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        throw std::runtime_error("Failed to open output file for writing: " + path.string());
    }

    std::uint64_t next_val = 0;
    std::size_t remaining = total_count;
    while (remaining > 0) {
        const std::size_t batch = std::min(remaining, kChunkElements);
        for (std::size_t i = 0; i < batch; ++i) {
            buffer[i] = next_val++;
        }
        out.write(reinterpret_cast<const char*>(buffer.data()),
                  static_cast<std::streamsize>(batch * sizeof(std::uint64_t)));
        if (!out) {
            throw std::runtime_error("Write failed while creating test file: " + path.string());
        }
        remaining -= batch;
    }

    out.flush();
    out.close();
}

} // namespace

TEST(MappedFileTest, Large64GiBSequentialUint64s) {
    // 64 GiB = 8 * 8 GiB = 8,589,934,592 uint64_t values (0 .. 8589934591)
    constexpr std::uint64_t kTargetBytes = 64ULL * 1024ULL * 1024ULL * 1024ULL;
    constexpr std::size_t kElementCount = static_cast<std::size_t>(kTargetBytes / sizeof(std::uint64_t));

    if constexpr (sizeof(std::size_t) < 8) {
        GTEST_SKIP() << "64 GiB mapping test requires a 64-bit address space";
    }

    const std::filesystem::path test_file = std::filesystem::temp_directory_path() / "wedding_cake_64gib_seq.bin";
    ScopedFileCleanup cleanup(test_file);

    // Check available free disk space before writing 64 GiB
    std::error_code space_ec;
    const auto space_info = std::filesystem::space(test_file.parent_path(), space_ec);
    if (!space_ec && space_info.available < kTargetBytes + (1024ULL * 1024ULL * 1024ULL)) {
        GTEST_SKIP() << "Insufficient free disk space for 64 GiB test file (available: "
                     << space_info.available << " bytes)";
    }

    ASSERT_NO_THROW(WriteSequentialUint64File(test_file, kElementCount));
    ASSERT_EQ(std::filesystem::file_size(test_file), kTargetBytes);

    // Map, verify a broad selection of indices across the entire 64 GiB file, then close
    {
        MappedFile mapped;
        ASSERT_NO_THROW(mapped.open(test_file));
        EXPECT_TRUE(mapped.is_open());
        EXPECT_EQ(mapped.size(), kTargetBytes);

        // Select indices across start, every 16 MiB boundary, near the end, and the final element
        std::vector<std::size_t> indices_to_check;
        indices_to_check.reserve(4200);

        constexpr std::size_t kStepElements = (16ULL * 1024ULL * 1024ULL) / sizeof(std::uint64_t); // Every 16 MiB
        for (std::size_t idx = 0; idx < kElementCount; idx += kStepElements) {
            indices_to_check.push_back(idx);
        }
        indices_to_check.push_back(1);
        indices_to_check.push_back(kElementCount / 2);
        indices_to_check.push_back(kElementCount - 2);
        indices_to_check.push_back(kElementCount - 1);

        const auto bytes = mapped.span();
        for (const std::size_t idx : indices_to_check) {
            const std::size_t byte_offset = idx * sizeof(std::uint64_t);
            std::uint64_t actual = 0;
            std::memcpy(&actual, bytes.data() + byte_offset, sizeof(std::uint64_t));
            EXPECT_EQ(actual, static_cast<std::uint64_t>(idx))
                << "Mismatch at element index " << idx << " (byte offset " << byte_offset << ")";
        }

        // Verify a contiguous slice across a page/chunk boundary
        const std::size_t slice_start_idx = (32ULL * 1024ULL * 1024ULL * 1024ULL) / sizeof(std::uint64_t) - 3;
        constexpr std::size_t kSliceElements = 8;
        const auto slice_bytes = mapped.slice(slice_start_idx * sizeof(std::uint64_t),
                                                kSliceElements * sizeof(std::uint64_t));
        for (std::size_t j = 0; j < kSliceElements; ++j) {
            std::uint64_t actual = 0;
            std::memcpy(&actual, slice_bytes.data() + (j * sizeof(std::uint64_t)), sizeof(std::uint64_t));
            EXPECT_EQ(actual, static_cast<std::uint64_t>(slice_start_idx + j));
        }

        mapped.close();
        EXPECT_FALSE(mapped.is_open());
        EXPECT_EQ(mapped.size(), 0u);
        EXPECT_EQ(mapped.data(), nullptr);
    }
}

TEST(MappedFileTest, EmptyFileAndMoveSemantics) {
    const std::filesystem::path empty_file = std::filesystem::temp_directory_path() / "wedding_cake_empty.bin";
    const std::filesystem::path small_file = std::filesystem::temp_directory_path() / "wedding_cake_small.bin";
    ScopedFileCleanup cleanup_empty(empty_file);
    ScopedFileCleanup cleanup_small(small_file);

    {
        std::ofstream(empty_file, std::ios::binary | std::ios::trunc).close();
        MappedFile mapped_empty(empty_file);
        EXPECT_FALSE(mapped_empty.is_open());
        EXPECT_EQ(mapped_empty.size(), 0u);
    }

    ASSERT_NO_THROW(WriteSequentialUint64File(small_file, 16));

    MappedFile first;
    ASSERT_NO_THROW(first.open(small_file));
    EXPECT_TRUE(first.is_open());

    MappedFile second(std::move(first));
    EXPECT_FALSE(first.is_open());
    EXPECT_EQ(first.size(), 0u);
    EXPECT_TRUE(second.is_open());
    EXPECT_EQ(second.size(), 16u * sizeof(std::uint64_t));

    std::uint64_t val10 = 0;
    const auto s = second.slice(10 * sizeof(std::uint64_t), sizeof(std::uint64_t));
    std::memcpy(&val10, s.data(), sizeof(std::uint64_t));
    EXPECT_EQ(val10, 10u);

    EXPECT_THROW((void)second.slice(15 * sizeof(std::uint64_t), 2 * sizeof(std::uint64_t)), std::out_of_range);

    second.close();
}

} // namespace wedding_cake