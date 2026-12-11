// SPDX-License-Identifier: proprietary
// durable_anchor_file.hpp -- LEDGER-01: a small authenticated record kept durable by overwriting it in place, two slots, no file replacement.
//
// DurableLogStore::write_tip_anchor() keeps an anchor durable by writing a temporary file, flushing it, renaming it over the anchor and flushing the
// directory. That is the right tool for an anchor written rarely, and it costs about a thousand times what overwriting a few hundred bytes in place does
// (spot_ledger_append_latency_probe, `primitives`: 2.1-3.5 ms against 0.33 ms). The spot ledger writes two anchors per fill on the thread that drains
// the user-data stream, and those two were most of the cost of an append. This file is the cheaper way for that caller; DurableLogStore is untouched.
//
// Layout: a file of exactly kFileSize bytes, kSlots slots of kSlotSize bytes (one disk sector each, so a torn write reaches at most the slot being
// written). A slot holds one record the CALLER authenticates (a MAC, a sequence number); this class moves bytes and knows nothing else. Which slot
// holds the newest valid record is the caller's to decide when it reads the image, and the caller must never overwrite that slot: write_slot() takes the
// slot number on purpose. The caller alternates, so a write that tears (a crash, a short write) can only hurt the slot that did not hold the newest
// record, and the previous record is still there.
//
// Durability: the file is created atomically with its first record (temporary file, flush, rename, directory flush), and after that only ever
// overwritten in place at a fixed size, so no metadata changes with a write and flushing the data is enough (fdatasync on Linux, FlushFileBuffers on
// Windows).
//
// THREAD OWNERSHIP: single writer, like every durable-log class here. No internal synchronization.

#pragma once

#include <hengyuan/durable_log_store.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>

namespace hy {

class DurableAnchorFile {
public:
    static constexpr std::size_t kSlots = 2;
    static constexpr std::size_t kSlotSize = 512;
    static constexpr std::size_t kFileSize = kSlots * kSlotSize;
    using Image = std::array<std::byte, kFileSize>;

    explicit DurableAnchorFile(std::string path) noexcept : path_(std::move(path)), tmp_path_(path_ + ".tmp") {
#if !defined(_WIN32)
        const auto slash = path_.find_last_of('/');
        dir_ = (slash == std::string::npos) ? "." : path_.substr(0, slash);
        if (dir_.empty()) dir_ = "/";
#endif
    }
    DurableAnchorFile(const DurableAnchorFile&) = delete;
    DurableAnchorFile& operator=(const DurableAnchorFile&) = delete;
    DurableAnchorFile(DurableAnchorFile&&) = delete;
    DurableAnchorFile& operator=(DurableAnchorFile&&) = delete;
    ~DurableAnchorFile() { close(); }

    [[nodiscard]] const std::string& path() const noexcept { return path_; }
    [[nodiscard]] bool is_open() const noexcept { return open_; }

#if defined(_WIN32)
    // The whole image of the file at `path`, read without keeping it open. False when the file is missing, is not exactly kFileSize bytes, or cannot be
    // read; the caller says which of those matters by checking for the file first.
    [[nodiscard]] static bool read_image(const std::string& path, Image& out) noexcept {
        HANDLE h = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER size{};
        const bool ok = GetFileSizeEx(h, &size) != 0 && static_cast<std::uint64_t>(size.QuadPart) == kFileSize &&
                        detail::read_exact(h, out.data(), out.size());
        CloseHandle(h);
        return ok;
    }

    // Opens an existing anchor for in-place writes. False when it is missing or is not exactly kFileSize bytes.
    [[nodiscard]] bool open_existing() noexcept {
        if (open_) return true;
        HANDLE h = CreateFileA(path_.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER size{};
        if (GetFileSizeEx(h, &size) == 0 || static_cast<std::uint64_t>(size.QuadPart) != kFileSize) {
            CloseHandle(h);
            return false;
        }
        handle_ = h;
        open_ = true;
        return true;
    }

    // Creates the anchor with `record` in slot 0 and slot 1 empty, atomically: a temporary file is written and flushed, then renamed to the final
    // name. Fails, touching nothing, when the file or the temporary already exists. The anchor is open afterwards.
    [[nodiscard]] bool create_with(std::span<const std::byte> record) noexcept {
        if (open_ || record.empty() || record.size() > kSlotSize) return false;
        Image image{};
        for (std::size_t i = 0; i < record.size(); ++i) image[i] = record[i];
        HANDLE h = CreateFileA(tmp_path_.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        DWORD written = 0;
        const bool wrote = WriteFile(h, image.data(), static_cast<DWORD>(image.size()), &written, nullptr) != 0 && written == image.size() &&
                           FlushFileBuffers(h) != 0;
        CloseHandle(h);
        if (!wrote) {
            DeleteFileA(tmp_path_.c_str());
            return false;
        }
        // No MOVEFILE_REPLACE_EXISTING: an existing anchor is never replaced by a creation.
        if (MoveFileExA(tmp_path_.c_str(), path_.c_str(), MOVEFILE_WRITE_THROUGH) == 0) {
            DeleteFileA(tmp_path_.c_str());
            return false;
        }
        return open_existing();
    }

    // Overwrites slot `slot` with `record` in place and flushes. The caller picked a slot that does not hold the newest valid record.
    [[nodiscard]] bool write_slot(std::size_t slot, std::span<const std::byte> record) noexcept {
        if (!open_ || slot >= kSlots || record.empty() || record.size() > kSlotSize) return false;
        LARGE_INTEGER pos{};
        pos.QuadPart = static_cast<LONGLONG>(slot * kSlotSize);
        if (!SetFilePointerEx(handle_, pos, nullptr, FILE_BEGIN)) return false;
        DWORD written = 0;
        return WriteFile(handle_, record.data(), static_cast<DWORD>(record.size()), &written, nullptr) != 0 && written == record.size() &&
               FlushFileBuffers(handle_) != 0;
    }

    void close() noexcept {
        if (handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
        }
        open_ = false;
    }

private:
    HANDLE handle_{INVALID_HANDLE_VALUE};
#else
    [[nodiscard]] static bool read_image(const std::string& path, Image& out) noexcept {
        const int fd = ::open(path.c_str(), O_RDONLY);
        if (fd < 0) return false;
        struct stat st {};
        bool ok = ::fstat(fd, &st) == 0 && static_cast<std::uint64_t>(st.st_size) == kFileSize;
        std::size_t total = 0;
        while (ok && total < out.size()) {
            const ssize_t n = detail::retry_on_eintr([&] { return ::pread(fd, out.data() + total, out.size() - total, static_cast<off_t>(total)); });
            if (n <= 0) {
                ok = false;
                break;
            }
            total += static_cast<std::size_t>(n);
        }
        ::close(fd);
        return ok;
    }

    [[nodiscard]] bool open_existing() noexcept {
        if (open_) return true;
        const int fd = ::open(path_.c_str(), O_RDWR);
        if (fd < 0) return false;
        struct stat st {};
        if (::fstat(fd, &st) != 0 || static_cast<std::uint64_t>(st.st_size) != kFileSize) {
            ::close(fd);
            return false;
        }
        fd_ = fd;
        open_ = true;
        return true;
    }

    [[nodiscard]] bool create_with(std::span<const std::byte> record) noexcept {
        if (open_ || record.empty() || record.size() > kSlotSize) return false;
        if (::access(path_.c_str(), F_OK) == 0) return false;  // an existing anchor is never replaced by a creation
        Image image{};
        for (std::size_t i = 0; i < record.size(); ++i) image[i] = record[i];
        const int fd = ::open(tmp_path_.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0600);
        if (fd < 0) return false;
        std::size_t total = 0;
        bool ok = true;
        while (ok && total < image.size()) {
            const ssize_t n = detail::retry_on_eintr([&] { return ::write(fd, image.data() + total, image.size() - total); });
            if (n <= 0) {
                ok = false;
                break;
            }
            total += static_cast<std::size_t>(n);
        }
        if (ok && detail::retry_on_eintr([&] { return ::fsync(fd); }) != 0) ok = false;
        ::close(fd);
        if (!ok || ::rename(tmp_path_.c_str(), path_.c_str()) != 0) {
            ::unlink(tmp_path_.c_str());
            return false;
        }
        // The rename is a directory change: it must be durable before the anchor counts as created.
        const int dir_fd = ::open(dir_.c_str(), O_RDONLY);
        if (dir_fd < 0) return false;
        const bool dir_ok = detail::retry_on_eintr([&] { return ::fsync(dir_fd); }) == 0;
        ::close(dir_fd);
        return dir_ok && open_existing();
    }

    [[nodiscard]] bool write_slot(std::size_t slot, std::span<const std::byte> record) noexcept {
        if (!open_ || slot >= kSlots || record.empty() || record.size() > kSlotSize) return false;
        std::size_t total = 0;
        while (total < record.size()) {
            const ssize_t n = detail::retry_on_eintr([&] {
                return ::pwrite(fd_, record.data() + total, record.size() - total, static_cast<off_t>(slot * kSlotSize + total));
            });
            if (n <= 0) return false;
            total += static_cast<std::size_t>(n);
        }
#if defined(__linux__)
        return detail::retry_on_eintr([&] { return ::fdatasync(fd_); }) == 0;
#else
        return detail::retry_on_eintr([&] { return ::fsync(fd_); }) == 0;
#endif
    }

    void close() noexcept {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
        open_ = false;
    }

private:
    int fd_{-1};
    std::string dir_;
#endif
    std::string path_;
    std::string tmp_path_;
    bool open_{false};
};

}  // namespace hy
