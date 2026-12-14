#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <stdexcept>
#include <string>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace wedding_cake {

/// Read-only memory-mapped file supporting Windows (_WIN32) and POSIX (Linux / macOS).
class MappedFile {
public:
    MappedFile() = default;

    explicit MappedFile(const std::filesystem::path& path) {
        open(path);
    }

    ~MappedFile() {
        close();
    }

    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;

    MappedFile(MappedFile&& other) noexcept {
        move_from(other);
    }

    MappedFile& operator=(MappedFile&& other) noexcept {
        if (this != &other) {
            close();
            move_from(other);
        }
        return *this;
    }

    void open(const std::filesystem::path& path) {
        close();

        std::error_code ec_ignored{};
        const auto file_size_u64 = std::filesystem::file_size(path, ec_ignored);
        if (!std::filesystem::exists(path)) {
            throw std::runtime_error("MappedFile::open: file does not exist: " + path.string());
        }

        // Zero-length files cannot be mapped on POSIX or Windows; treat as empty view.
        if (file_size_u64 == 0) {
            size_ = 0;
            return;
        }

#ifdef _WIN32
        const std::wstring wide_path = path.wstring();
        HANDLE file_handle = ::CreateFileW(
            wide_path.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_READONLY,
            nullptr);
        if (file_handle == INVALID_HANDLE_VALUE) {
            throw std::runtime_error("MappedFile::open: CreateFileW failed for: " + path.string());
        }

        LARGE_INTEGER li_size{};
        if (!::GetFileSizeEx(file_handle, &li_size) || li_size.QuadPart <= 0) {
            ::CloseHandle(file_handle);
            throw std::runtime_error("MappedFile::open: GetFileSizeEx failed for: " + path.string());
        }

        HANDLE mapping_handle = ::CreateFileMappingW(
            file_handle,
            nullptr,
            PAGE_READONLY,
            0,
            0,
            nullptr);
        if (mapping_handle == nullptr) {
            ::CloseHandle(file_handle);
            throw std::runtime_error("MappedFile::open: CreateFileMappingW failed for: " + path.string());
        }

        void* view = ::MapViewOfFile(mapping_handle, FILE_MAP_READ, 0, 0, 0);
        if (view == nullptr) {
            ::CloseHandle(mapping_handle);
            ::CloseHandle(file_handle);
            throw std::runtime_error("MappedFile::open: MapViewOfFile failed for: " + path.string());
        }

        file_handle_ = file_handle;
        mapping_handle_ = mapping_handle;
        data_ = static_cast<const std::uint8_t*>(view);
        size_ = static_cast<std::size_t>(li_size.QuadPart);
#else
        const int fd = ::open(path.c_str(), O_RDONLY);
        if (fd < 0) {
            throw std::runtime_error("MappedFile::open: open() failed for: " + path.string());
        }

        struct stat st{};
        if (::fstat(fd, &st) != 0) {
            ::close(fd);
            throw std::runtime_error("MappedFile::open: fstat() failed for: " + path.string());
        }

        const auto mapped_size = static_cast<std::size_t>(st.st_size);
        // MAP_PRIVATE + PROT_READ works across Linux and macOS for read-only views.
        void* addr = ::mmap(nullptr, mapped_size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (addr == MAP_FAILED) {
            ::close(fd);
            throw std::runtime_error("MappedFile::open: mmap() failed for: " + path.string());
        }

        fd_ = fd;
        data_ = static_cast<const std::uint8_t*>(addr);
        size_ = mapped_size;
#endif
    }

    void close() noexcept {
#ifdef _WIN32
        if (data_ != nullptr) {
            ::UnmapViewOfFile(data_);
            data_ = nullptr;
        }
        if (mapping_handle_ != nullptr) {
            ::CloseHandle(mapping_handle_);
            mapping_handle_ = nullptr;
        }
        if (file_handle_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(file_handle_);
            file_handle_ = INVALID_HANDLE_VALUE;
        }
#else
        if (data_ != nullptr && size_ > 0) {
            ::munmap(const_cast<std::uint8_t*>(data_), size_);
            data_ = nullptr;
        }
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
#endif
        size_ = 0;
    }

    [[nodiscard]] bool is_open() const noexcept { return data_ != nullptr && size_ > 0; }
    [[nodiscard]] const std::uint8_t* data() const noexcept { return data_; }
    [[nodiscard]] std::size_t size() const noexcept { return size_; }

    [[nodiscard]] std::span<const std::uint8_t> span() const noexcept {
        return {data_, size_};
    }

    [[nodiscard]] std::span<const std::uint8_t> slice(const std::size_t offset, const std::size_t count) const {
        if (offset > size_ || count > size_ - offset) {
            throw std::out_of_range("MappedFile::slice: out of bounds");
        }
        return {data_ + offset, count};
    }

private:
#ifdef _WIN32
    HANDLE file_handle_{INVALID_HANDLE_VALUE};
    HANDLE mapping_handle_{nullptr};
#else
    int fd_{-1};
#endif
    const std::uint8_t* data_{nullptr};
    std::size_t size_{0};

    void move_from(MappedFile& other) noexcept {
#ifdef _WIN32
        file_handle_ = other.file_handle_;
        mapping_handle_ = other.mapping_handle_;
        other.file_handle_ = INVALID_HANDLE_VALUE;
        other.mapping_handle_ = nullptr;
#else
        fd_ = other.fd_;
        other.fd_ = -1;
#endif
        data_ = other.data_;
        size_ = other.size_;
        other.data_ = nullptr;
        other.size_ = 0;
    }
};

} // namespace wedding_cake