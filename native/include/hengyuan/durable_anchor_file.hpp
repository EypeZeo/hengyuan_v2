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
// AUDIT-TIP-01: DurableAuditSink keeps its main tip anchor in this file too. Its tip used to be a 77-byte file replaced whole on every append; stores
// written that way are still read (the caller sees a file of another size and says what that means), and replace_with() is how the first write
// after such a read turns the file into this layout: it is create_with() that is allowed to replace what is there. last_write_status() tells a
// caller which kind of failure the last write or publish was (DiskFull or not), as DurableLogStore::last_write_status() does.
//
// THREAD OWNERSHIP: single writer, like every durable-log class here. No internal synchronization.

#pragma once

#include <hengyuan/durable_log_store.hpp>

#include <array>
#include <atomic>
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
    [[nodiscard]] bool create_with(std::span<const std::byte> record) noexcept { return publish(record, /*replace=*/false); }

    // The same, except that it replaces a file already there and a leftover temporary (what a crash in the middle of an earlier publish leaves). For the
    // one caller that knows the file at `path` is an older layout of the same anchor.
    [[nodiscard]] bool replace_with(std::span<const std::byte> record) noexcept { return publish(record, /*replace=*/true); }

    // Overwrites slot `slot` with `record` in place and flushes. The caller picked a slot that does not hold the newest valid record.
    [[nodiscard]] bool write_slot(std::size_t slot, std::span<const std::byte> record) noexcept {
        if (!open_ || slot >= kSlots || record.empty() || record.size() > kSlotSize) return false;
        last_write_status_ = IoWriteStatus::Ok;
        if (take_test_write_failure()) return false;
        LARGE_INTEGER pos{};
        pos.QuadPart = static_cast<LONGLONG>(slot * kSlotSize);
        if (!SetFilePointerEx(handle_, pos, nullptr, FILE_BEGIN)) return note_failure();
        DWORD written = 0;
        if (WriteFile(handle_, record.data(), static_cast<DWORD>(record.size()), &written, nullptr) == 0) return note_failure();
        if (written != record.size()) return note_short_write();
        return FlushFileBuffers(handle_) != 0 || note_failure();
    }

    void close() noexcept {
        if (handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
        }
        open_ = false;
    }

private:
    [[nodiscard]] bool publish(std::span<const std::byte> record, bool replace) noexcept {
        if (open_ || record.empty() || record.size() > kSlotSize) return false;
        last_write_status_ = IoWriteStatus::Ok;
        if (take_test_write_failure()) return false;
        Image image{};
        for (std::size_t i = 0; i < record.size(); ++i) image[i] = record[i];
        HANDLE h = CreateFileA(tmp_path_.c_str(), GENERIC_WRITE, 0, nullptr, replace ? CREATE_ALWAYS : CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return note_failure();
        DWORD written = 0;
        bool wrote = WriteFile(h, image.data(), static_cast<DWORD>(image.size()), &written, nullptr) != 0;
        if (!wrote) {
            note_failure();
        } else if (written != image.size()) {
            wrote = false;
            note_short_write();
        } else if (FlushFileBuffers(h) == 0) {
            wrote = false;
            note_failure();
        }
        CloseHandle(h);
        if (!wrote) {
            DeleteFileA(tmp_path_.c_str());
            return false;
        }
        // Without `replace`, no MOVEFILE_REPLACE_EXISTING: an existing anchor is never replaced by a creation.
        const DWORD flags = MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0);
        if (MoveFileExA(tmp_path_.c_str(), path_.c_str(), flags) == 0) {
            note_failure();
            DeleteFileA(tmp_path_.c_str());
            return false;
        }
        return open_existing();
    }

    bool note_failure() noexcept {
        const DWORD err = GetLastError();
        last_write_status_ = (err == ERROR_DISK_FULL || err == ERROR_HANDLE_DISK_FULL) ? IoWriteStatus::DiskFull : IoWriteStatus::OtherError;
        return false;
    }
    bool note_short_write() noexcept {
        last_write_status_ = IoWriteStatus::OtherError;  // a short write has no Win32 error to classify
        return false;
    }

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

    [[nodiscard]] bool create_with(std::span<const std::byte> record) noexcept { return publish(record, /*replace=*/false); }
    [[nodiscard]] bool replace_with(std::span<const std::byte> record) noexcept { return publish(record, /*replace=*/true); }

    [[nodiscard]] bool write_slot(std::size_t slot, std::span<const std::byte> record) noexcept {
        if (!open_ || slot >= kSlots || record.empty() || record.size() > kSlotSize) return false;
        last_write_status_ = IoWriteStatus::Ok;
        if (take_test_write_failure()) return false;
        std::size_t total = 0;
        while (total < record.size()) {
            const ssize_t n = detail::retry_on_eintr([&] {
                return ::pwrite(fd_, record.data() + total, record.size() - total, static_cast<off_t>(slot * kSlotSize + total));
            });
            if (n <= 0) return note_failure(n == 0 ? 0 : errno);
            total += static_cast<std::size_t>(n);
        }
#if defined(__linux__)
        const int rc = detail::retry_on_eintr([&] { return ::fdatasync(fd_); });
#else
        const int rc = detail::retry_on_eintr([&] { return ::fsync(fd_); });
#endif
        return rc == 0 || note_failure(errno);
    }

    void close() noexcept {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
        open_ = false;
    }

private:
    [[nodiscard]] bool publish(std::span<const std::byte> record, bool replace) noexcept {
        if (open_ || record.empty() || record.size() > kSlotSize) return false;
        last_write_status_ = IoWriteStatus::Ok;
        if (take_test_write_failure()) return false;
        if (!replace && ::access(path_.c_str(), F_OK) == 0) return false;  // an existing anchor is never replaced by a creation
        Image image{};
        for (std::size_t i = 0; i < record.size(); ++i) image[i] = record[i];
        const int fd = ::open(tmp_path_.c_str(), O_CREAT | (replace ? O_TRUNC : O_EXCL) | O_WRONLY, 0600);
        if (fd < 0) return note_failure(errno);
        std::size_t total = 0;
        bool ok = true;
        int err = 0;
        while (ok && total < image.size()) {
            const ssize_t n = detail::retry_on_eintr([&] { return ::write(fd, image.data() + total, image.size() - total); });
            if (n <= 0) {
                ok = false;
                err = n == 0 ? 0 : errno;
                break;
            }
            total += static_cast<std::size_t>(n);
        }
        if (ok && detail::retry_on_eintr([&] { return ::fsync(fd); }) != 0) {
            ok = false;
            err = errno;
        }
        ::close(fd);
        if (!ok) {
            ::unlink(tmp_path_.c_str());
            return note_failure(err);
        }
        if (::rename(tmp_path_.c_str(), path_.c_str()) != 0) {
            err = errno;
            ::unlink(tmp_path_.c_str());
            return note_failure(err);
        }
        // The rename is a directory change: it must be durable before the anchor counts as created.
        const int dir_fd = ::open(dir_.c_str(), O_RDONLY);
        if (dir_fd < 0) return note_failure(errno);
        const bool dir_ok = detail::retry_on_eintr([&] { return ::fsync(dir_fd); }) == 0;
        err = errno;
        ::close(dir_fd);
        if (!dir_ok) return note_failure(err);
        return open_existing();
    }

    bool note_failure(int err) noexcept {
        last_write_status_ = (err == ENOSPC || err == EDQUOT) ? IoWriteStatus::DiskFull : IoWriteStatus::OtherError;
        return false;
    }

    int fd_{-1};
    std::string dir_;
#endif
public:
    // DiskFull when the most recent write_slot()/create_with()/replace_with() ran out of space, OtherError for any other failure, Ok after a success.
    [[nodiscard]] IoWriteStatus last_write_status() const noexcept { return last_write_status_; }

private:
    // Test seam: the next N write_slot()/create_with()/replace_with() calls -- on any instance -- fail with OtherError before touching the disk, the way a
    // write the OS refuses would. Process-wide; driven by DurableLogStoreTestHooks, a class defined only under native/tests/ (the friend declaration is
    // unconditional and literal-identical across every TU, like DurableLogStore's truncate seam). It replaces the obstacle the tests used to put at
    // <tip>.tmp: an in-place write never creates that file.
    friend class DurableLogStoreTestHooks;
    static inline std::atomic<std::uint32_t> test_fail_writes_{0};
    bool take_test_write_failure() noexcept {
        std::uint32_t n = test_fail_writes_.load(std::memory_order_relaxed);
        while (n > 0) {
            if (test_fail_writes_.compare_exchange_weak(n, n - 1, std::memory_order_relaxed)) {
                last_write_status_ = IoWriteStatus::OtherError;
                return true;
            }
        }
        return false;
    }

    std::string path_;
    std::string tmp_path_;
    bool open_{false};
    IoWriteStatus last_write_status_{IoWriteStatus::Ok};
};

}  // namespace hy
