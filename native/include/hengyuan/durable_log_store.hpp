// SPDX-License-Identifier: proprietary
// durable_log_store.hpp — shared platform file-I/O primitives for durable,
// hash-chained logs (file lock, append+fsync, tip-anchor atomic replace).
//
// Governance: L2 (real file I/O). This is NOT a spec-pinned ABI type like
// DurableControlPlaneSink -- it is an internal implementation detail shared
// by two concrete sinks (DurableAuditSink, ControlPlaneLogSink) that each
// need the identical crash-consistency discipline (single-writer exclusive
// lock, fsync-before-Ack, atomic tip-anchor replace) but persist different
// record families. Extracted this round (docs/SPEC_INVARIANTS.md's "Phase 1"
// entry) specifically to avoid two independently-maintained copies of this
// platform code drifting apart over time -- DurableAuditSink's own copy of
// this logic (pre-existing, already tested by test_durable_audit_sink.cpp)
// is refactored to delegate here in the same round; that refactor is
// required to be behavior-preserving, verified by test_durable_audit_sink.cpp
// passing unmodified.
//
// This class knows NOTHING about frame formats, MACs, keys, or record types
// -- it only moves bytes between memory and disk with the crash-consistency
// properties the callers need. Encoding/decoding (including tip-anchor MAC
// computation) stays the caller's responsibility.
//
// THREAD OWNERSHIP: single-writer use from one owner thread, same as every
// other durable-log class in this codebase. No internal synchronization.

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>  // flock() -- see durable_audit_sink.hpp's header
                        // comment for why <sys/file.h> must be included
                        // alongside <fcntl.h> on GCC.
#include <sys/stat.h>   // fstat() for log_size()
#include <unistd.h>
#endif

namespace hy {

// Upper bound on a durable log this process is willing to load into memory.
//
// AUDIT REC-NOEXCEPT-006: read_whole_log() sizes its buffer straight from
// lseek/GetFileSizeEx with no bound, and the whole recovery path above it is
// noexcept -- so a log larger than available memory turned a designed-to-be
// fail-closed startup into std::terminate() via an escaping std::bad_alloc. Since
// this class deliberately has no compaction (see durable_audit_sink.hpp's scope
// note), the log grows without limit in normal operation, which makes that
// reachable by ordinary use rather than only by corruption.
//
// 1 GiB is roughly 4.2 million OrderEvent frames (256 bytes each: kOrderEventFrameSize,
// durable_frame_codec.hpp; test_durable_audit_sink.cpp pins it). It is a
// diagnostic tripwire, not a design capacity: a log approaching it means
// compaction is genuinely needed, and failing closed with IoError says so, where
// terminate() said nothing at all.
inline constexpr std::uint64_t kMaxDurableLogBytes = 1024ull * 1024ull * 1024ull;

namespace detail {

// std::vector::resize can throw bad_alloc/length_error. Every caller in this file
// is noexcept and must fail closed rather than let the exception escape into a
// std::terminate() (audit REC-NOEXCEPT-006).
inline bool try_resize(std::vector<std::byte>& v, std::size_t n) noexcept {
    try {
        v.resize(n);
        return true;
    } catch (...) {
        return false;
    }
}

#if defined(_WIN32)
// Reads exactly `n` bytes from the handle's current position, or fails: an error, or the end of the file before `n`
// bytes (a short read here means the file is not the size it was just measured to be). ReadFile takes a DWORD
// length and may return fewer bytes than asked for, so this loops -- the same contract the POSIX read_whole_log() /
// read_tip_anchor() already give with their read() loops, and read_chunk() below gives on this platform (audit
// IO-READCHUNK-036). Audit F-B-008: read_whole_log() and read_tip_anchor() each made ONE ReadFile call and compared
// the count; that failed closed on a short read, but turned a legal short read into a recovery failure.
inline bool read_exact(HANDLE h, std::byte* dst, std::size_t n) noexcept {
    std::size_t total = 0;
    while (total < n) {
        const std::size_t left = n - total;
        const DWORD chunk = left > 0x40000000u ? DWORD{0x40000000u} : static_cast<DWORD>(left);  // 1 GiB per call: well inside a DWORD
        DWORD read_bytes = 0;
        if (!ReadFile(h, dst + total, chunk, &read_bytes, nullptr)) return false;
        if (read_bytes == 0) return false;  // end of file before `n` bytes
        total += static_cast<std::size_t>(read_bytes);
    }
    return true;
}

// Positions the handle with SetFilePointerEx. The legacy SetFilePointer reports failure as INVALID_SET_FILE_POINTER
// (0xFFFFFFFF) in its 32-bit return value, which is also a legitimate position (4 GiB - 1) when the high word is not
// passed -- an error code that is a valid answer. The Ex form returns a real success flag (audit F-B-009).
inline bool seek_to(HANDLE h, std::int64_t offset, DWORD method) noexcept {
    LARGE_INTEGER pos{};
    pos.QuadPart = offset;
    return SetFilePointerEx(h, pos, nullptr, method) != 0;
}
#else
// AUDIT IO-EINTR-021: read/write/fsync/pread can all return -1/EINTR when a signal
// is delivered without SA_RESTART, and every one of them here treated that as a
// hard failure. In this codebase a "hard failure" on the append path permanently
// FENCES the sink (durable_audit_sink.hpp), so a single stray signal could retire a
// perfectly healthy writer for the rest of the process's life. There is no signal
// handler in the library today, but watchdog_daemon.cpp installs SIGINT/SIGTERM
// handlers and any embedder may install more -- this is precisely the class of
// assumption that holds until it silently does not.
//
// Deliberately NOT applied to fsync's own retry semantics beyond EINTR: on Linux a
// failed fsync may have already dropped the dirty page, so retrying a NON-EINTR
// fsync failure would be unsound (the PostgreSQL fsyncgate problem). EINTR is the
// one case where the operation provably did not run.
template <typename Fn>
inline auto retry_on_eintr(Fn&& fn) noexcept -> decltype(fn()) {
    for (;;) {
        const auto rc = fn();
        if (rc < 0 && errno == EINTR) continue;
        return rc;
    }
}
#endif

}  // namespace detail

// TODO 1A.3 follow-up: classifies WHY the most recent append_and_fsync()/
// write_tip_anchor() call returned false, without changing either method's
// existing bool return -- every call site in this codebase (DurableAuditSink,
// ControlPlaneLogSink) keeps compiling and behaving identically. Disk-full
// and every other I/O failure (corruption, permissions, hardware fault) used
// to collapse into the same plain `false`, indistinguishable to an operator
// after DurableAuditSink permanently fences on either. This does NOT change
// that fencing policy -- still unconditional and permanent on any failure
// including DiskFull -- it only makes the reason diagnosable. Loosening
// fencing (e.g. retrying after ENOSPC clears) is a separate, materially
// riskier state-machine change against ADR-019 D10's fail-closed invariant,
// explicitly out of scope here.
enum class IoWriteStatus : std::uint8_t {
    Ok = 0,
    DiskFull = 1,   // ENOSPC/EDQUOT (POSIX), ERROR_DISK_FULL/ERROR_HANDLE_DISK_FULL (Windows)
    OtherError = 2,  // anything else -- corruption, permissions, hardware fault, etc.
};

class DurableLogStore {
public:
    // log_path: the durable log file itself. lock_path: OS-level exclusive
    // lock sidecar. tip_path: tip-anchor file, atomically replaced on every
    // write_tip_anchor() call. Callers derive these three paths however suits
    // them (e.g. DurableAuditSink uses path+".lock"/path+".tip";
    // ControlPlaneLogSink uses path+".cp.lock"/path+".cp.tip" so the two
    // sinks can coexist over sibling base paths without colliding).
    //
    // The tip anchor's temporary name (and, on POSIX, the directory that is fsynced after the rename) are built HERE, once: every durable
    // append rewrites the anchor, so a std::string built inside write_tip_anchor() was two or three heap allocations per append on the order
    // path (Engineering Mandate 1; test_live_submit_orchestrator's OrderPathAllocation tests count them).
    DurableLogStore(std::string log_path, std::string lock_path, std::string tip_path) noexcept
        : log_path_(std::move(log_path)), lock_path_(std::move(lock_path)), tip_path_(std::move(tip_path)),
          tip_tmp_path_(tip_path_ + ".tmp") {
#if !defined(_WIN32)
        const auto slash = tip_path_.find_last_of('/');
        tip_dir_ = (slash == std::string::npos) ? "." : tip_path_.substr(0, slash);
#endif
    }

    const std::string& log_path() const noexcept { return log_path_; }

    ~DurableLogStore() {
        close_log();
        release_lock();
    }

    DurableLogStore(const DurableLogStore&) = delete;
    DurableLogStore& operator=(const DurableLogStore&) = delete;
    DurableLogStore(DurableLogStore&&) = delete;
    DurableLogStore& operator=(DurableLogStore&&) = delete;

    bool is_log_open() const noexcept { return log_open_; }

    // Reflects the outcome of the MOST RECENT append_and_fsync()/
    // write_tip_anchor()/truncate_log() call only -- Ok after a successful one, DiskFull/
    // OtherError after a failed one. Not sticky across calls (a later
    // successful write resets it to Ok), so callers that want to record a
    // failure's reason must read this immediately after that call returns
    // false, before making any other call on this object.
    IoWriteStatus last_write_status() const noexcept { return last_write_status_; }

    // --- Platform I/O (verbatim port of DurableAuditSink's pre-existing
    // platform branches, one file lower so ControlPlaneLogSink can share it
    // without duplicating the crash-consistency logic) ---
#if defined(_WIN32)
    bool acquire_lock() noexcept {
        // No-sharing CreateFileA is itself an OS-enforced exclusive lock: a
        // second handle opened anywhere for this path fails with a sharing
        // violation.
        lock_handle_ = CreateFileA(lock_path_.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                    OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        return lock_handle_ != INVALID_HANDLE_VALUE;
    }
    void release_lock() noexcept {
        if (lock_handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(lock_handle_);
            lock_handle_ = INVALID_HANDLE_VALUE;
        }
    }
    bool open_log() noexcept {
        log_handle_ = CreateFileA(log_path_.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                   OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        log_open_ = log_handle_ != INVALID_HANDLE_VALUE;
        return log_open_;
    }
    void close_log() noexcept {
        if (log_handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(log_handle_);
            log_handle_ = INVALID_HANDLE_VALUE;
        }
        log_open_ = false;
    }
    bool read_whole_log(std::vector<std::byte>& out) noexcept {
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(log_handle_, &size)) return false;
        if (static_cast<std::uint64_t>(size.QuadPart) > kMaxDurableLogBytes) return false;
        if (!detail::try_resize(out, static_cast<std::size_t>(size.QuadPart))) return false;
        if (out.empty()) return true;
        if (!detail::seek_to(log_handle_, 0, FILE_BEGIN)) return false;
        return detail::read_exact(log_handle_, out.data(), out.size());
    }
    bool append_and_fsync(std::span<const std::byte> bytes) noexcept {
        last_write_status_ = IoWriteStatus::Ok;
        if (!detail::seek_to(log_handle_, 0, FILE_END)) {
            record_write_failure();
            return false;
        }
        DWORD written = 0;
        if (!WriteFile(log_handle_, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr)) {
            record_write_failure();
            return false;
        }
        if (static_cast<std::size_t>(written) != bytes.size()) {
            // Short write with no Win32 error reported (rare, but the API
            // permits it) -- not attributable to a specific errno-like cause,
            // classify as OtherError rather than guessing DiskFull.
            last_write_status_ = IoWriteStatus::OtherError;
            return false;
        }
        if (FlushFileBuffers(log_handle_) == 0) {
            record_write_failure();
            return false;
        }
        return true;
    }
    // Shrinks the log file to exactly `new_size` bytes and makes the new size durable (SAFE-03 crash-window slice,
    // blueprint L-36). It exists for ONE caller: a recovery scan that has just proven the log up to `new_size` and
    // found a torn tail after it (see detail::discard_torn_tail). append_and_fsync() appends at the PHYSICAL end of
    // the file, so a torn tail that is only skipped logically sits between the last valid frame and the next one
    // and turns the NEXT start into Corrupt.
    //   * never extends: new_size > the current size returns false and touches nothing;
    //   * new_size == the current size is a successful no-op;
    //   * idempotent and crash-safe: a crash before the new size is durable leaves the torn tail, which the next
    //     scan drops again; the file is never left shorter than `new_size`.
    // false = the file may still hold the tail (the caller must fence); last_write_status() says why.
    bool truncate_log(std::uint64_t new_size) noexcept {
        last_write_status_ = IoWriteStatus::Ok;
        if (take_test_truncate_failure()) {
            last_write_status_ = IoWriteStatus::OtherError;
            return false;
        }
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(log_handle_, &size)) {
            record_write_failure();
            return false;
        }
        const auto current = static_cast<std::uint64_t>(size.QuadPart);
        if (new_size > current) {
            last_write_status_ = IoWriteStatus::OtherError;  // a truncate never extends a log
            return false;
        }
        if (new_size == current) return true;
        LARGE_INTEGER pos{};
        pos.QuadPart = static_cast<LONGLONG>(new_size);
        if (!SetFilePointerEx(log_handle_, pos, nullptr, FILE_BEGIN)) {
            record_write_failure();
            return false;
        }
        if (!SetEndOfFile(log_handle_)) {
            record_write_failure();
            return false;
        }
        if (FlushFileBuffers(log_handle_) == 0) {
            record_write_failure();
            return false;
        }
        return true;
    }
    std::uint64_t log_size() const noexcept {
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(log_handle_, &size)) return 0;
        return static_cast<std::uint64_t>(size.QuadPart);
    }
    bool read_chunk(std::uint64_t offset, std::span<std::byte> buffer, std::size_t want,
                     std::size_t& out_read) noexcept {
        out_read = 0;
        const std::size_t effective_want = want < buffer.size() ? want : buffer.size();
        if (effective_want == 0) return true;
        LARGE_INTEGER pos{};
        pos.QuadPart = static_cast<LONGLONG>(offset);
        if (!SetFilePointerEx(log_handle_, pos, nullptr, FILE_BEGIN)) return false;
        // AUDIT IO-READCHUNK-036: this was a single ReadFile with no retry,
        // while the POSIX branch below loops until either effective_want bytes
        // are read or true EOF ("short read is legal, caller decides"). A short
        // read here is not benign: run_recovery_scan() would see a truncated
        // frame, classify it as a torn tail, stop scanning, and then be caught
        // by the tip-anchor cross-check -- reporting Corrupt for a log that is
        // perfectly intact. Loop so both platforms deliver the same contract.
        std::size_t total = 0;
        while (total < effective_want) {
            DWORD read_bytes = 0;
            const DWORD chunk = static_cast<DWORD>(effective_want - total);
            if (!ReadFile(log_handle_, buffer.data() + total, chunk, &read_bytes, nullptr)) {
                return false;
            }
            if (read_bytes == 0) break;  // EOF -- short read is legal, caller decides
            total += static_cast<std::size_t>(read_bytes);
        }
        out_read = total;
        return true;
    }
    bool write_tip_anchor(std::span<const std::byte> anchor_bytes) noexcept {
        last_write_status_ = IoWriteStatus::Ok;
        const std::string& tmp_path = tip_tmp_path_;
        HANDLE h = CreateFileA(tmp_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            record_write_failure();
            return false;
        }
        DWORD written = 0;
        if (!WriteFile(h, anchor_bytes.data(), static_cast<DWORD>(anchor_bytes.size()), &written, nullptr)) {
            record_write_failure();
            CloseHandle(h);
            return false;
        }
        if (static_cast<std::size_t>(written) != anchor_bytes.size()) {
            last_write_status_ = IoWriteStatus::OtherError;  // short write, no Win32 error to classify
            CloseHandle(h);
            return false;
        }
        if (!FlushFileBuffers(h)) {
            record_write_failure();
            CloseHandle(h);
            return false;
        }
        CloseHandle(h);

        // MOVEFILE_WRITE_THROUGH: NTFS + FlushFileBuffers on the file handle
        // above is the honest contract here -- this is NOT POSIX directory-
        // fsync equivalence (no parent-directory metadata flush on Windows).
        if (MoveFileExA(tmp_path.c_str(), tip_path_.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
            record_write_failure();
            return false;
        }
        return true;
    }
    bool read_tip_anchor(std::vector<std::byte>& out) noexcept {
        // FILE_SHARE_WRITE as well (AUDIT-TIP-01): the writer of an in-place tip (DurableAnchorFile) keeps it open for writing for the life of the
        // sink, and a re-scan by the SAME sink (prepare_cancel_handoff) reads the tip with that handle still open. A read that overlaps a write is
        // not a hazard here: the caller authenticates every record it takes from what it read.
        HANDLE h = CreateFileA(tip_path_.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(h, &size)) {
            CloseHandle(h);
            return false;
        }
        if (static_cast<std::uint64_t>(size.QuadPart) > kMaxDurableLogBytes ||
            !detail::try_resize(out, static_cast<std::size_t>(size.QuadPart))) {
            CloseHandle(h);
            return false;
        }
        const bool ok = out.empty() || detail::read_exact(h, out.data(), out.size());
        CloseHandle(h);
        return ok;
    }

private:
    void record_write_failure() noexcept {
        const DWORD err = GetLastError();
        last_write_status_ = (err == ERROR_DISK_FULL || err == ERROR_HANDLE_DISK_FULL)
                                  ? IoWriteStatus::DiskFull
                                  : IoWriteStatus::OtherError;
    }

    HANDLE lock_handle_{INVALID_HANDLE_VALUE};
    HANDLE log_handle_{INVALID_HANDLE_VALUE};

public:
#else
    bool acquire_lock() noexcept {
        lock_fd_ = ::open(lock_path_.c_str(), O_CREAT | O_RDWR, 0600);
        if (lock_fd_ < 0) return false;
        if (::flock(lock_fd_, LOCK_EX | LOCK_NB) != 0) {
            ::close(lock_fd_);
            lock_fd_ = -1;
            return false;
        }
        return true;
    }
    void release_lock() noexcept {
        if (lock_fd_ >= 0) {
            ::flock(lock_fd_, LOCK_UN);
            ::close(lock_fd_);
            lock_fd_ = -1;
        }
    }
    bool open_log() noexcept {
        log_fd_ = ::open(log_path_.c_str(), O_CREAT | O_RDWR, 0600);
        log_open_ = log_fd_ >= 0;
        return log_open_;
    }
    void close_log() noexcept {
        if (log_fd_ >= 0) {
            ::close(log_fd_);
            log_fd_ = -1;
        }
        log_open_ = false;
    }
    bool read_whole_log(std::vector<std::byte>& out) noexcept {
        const off_t size = ::lseek(log_fd_, 0, SEEK_END);
        if (size < 0) return false;
        if (static_cast<std::uint64_t>(size) > kMaxDurableLogBytes) return false;
        if (!detail::try_resize(out, static_cast<std::size_t>(size))) return false;
        if (out.empty()) return true;
        if (::lseek(log_fd_, 0, SEEK_SET) < 0) return false;
        std::size_t total = 0;
        while (total < out.size()) {
            const ssize_t n = detail::retry_on_eintr(
                [&] { return ::read(log_fd_, out.data() + total, out.size() - total); });
            if (n <= 0) return false;
            total += static_cast<std::size_t>(n);
        }
        return true;
    }
    bool append_and_fsync(std::span<const std::byte> bytes) noexcept {
        last_write_status_ = IoWriteStatus::Ok;
        if (::lseek(log_fd_, 0, SEEK_END) < 0) {
            record_write_failure();
            return false;
        }
        std::size_t total = 0;
        while (total < bytes.size()) {
            const ssize_t written = detail::retry_on_eintr(
                [&] { return ::write(log_fd_, bytes.data() + total, bytes.size() - total); });
            if (written <= 0) {
                // written == 0 (no error, nothing written) is as unrecoverable
                // here as a real error -- there is no legal "short write, try
                // again later" for a regular file -- but errno is not
                // meaningful in that case, so don't misattribute it to
                // whatever errno happens to hold.
                if (written < 0) {
                    record_write_failure();
                } else {
                    last_write_status_ = IoWriteStatus::OtherError;
                }
                return false;
            }
            total += static_cast<std::size_t>(written);
        }
        if (detail::retry_on_eintr([&] { return ::fsync(log_fd_); }) != 0) {
            record_write_failure();
            return false;
        }
        return true;
    }
    // Shrinks the log file to exactly `new_size` bytes and makes the new size durable (SAFE-03 crash-window slice,
    // blueprint L-36). It exists for ONE caller: a recovery scan that has just proven the log up to `new_size` and
    // found a torn tail after it (see detail::discard_torn_tail). append_and_fsync() appends at the PHYSICAL end of
    // the file, so a torn tail that is only skipped logically sits between the last valid frame and the next one
    // and turns the NEXT start into Corrupt.
    //   * never extends: new_size > the current size returns false and touches nothing;
    //   * new_size == the current size is a successful no-op;
    //   * idempotent and crash-safe: a crash before the new size is durable leaves the torn tail, which the next
    //     scan drops again; the file is never left shorter than `new_size`.
    // false = the file may still hold the tail (the caller must fence); last_write_status() says why.
    bool truncate_log(std::uint64_t new_size) noexcept {
        last_write_status_ = IoWriteStatus::Ok;
        if (take_test_truncate_failure()) {
            last_write_status_ = IoWriteStatus::OtherError;
            return false;
        }
        struct stat st{};
        if (::fstat(log_fd_, &st) != 0) {
            record_write_failure();
            return false;
        }
        const auto current = static_cast<std::uint64_t>(st.st_size);
        if (new_size > current) {
            last_write_status_ = IoWriteStatus::OtherError;  // a truncate never extends a log
            return false;
        }
        if (new_size == current) return true;
        if (detail::retry_on_eintr([&] { return ::ftruncate(log_fd_, static_cast<off_t>(new_size)); }) != 0) {
            record_write_failure();
            return false;
        }
        if (detail::retry_on_eintr([&] { return ::fsync(log_fd_); }) != 0) {
            record_write_failure();
            return false;
        }
        return true;
    }
    std::uint64_t log_size() const noexcept {
        struct stat st{};
        if (::fstat(log_fd_, &st) != 0) return 0;
        return static_cast<std::uint64_t>(st.st_size);
    }
    bool read_chunk(std::uint64_t offset, std::span<std::byte> buffer, std::size_t want,
                     std::size_t& out_read) noexcept {
        out_read = 0;
        const std::size_t effective_want = want < buffer.size() ? want : buffer.size();
        if (effective_want == 0) return true;
        std::size_t total = 0;
        while (total < effective_want) {
            const ssize_t n = detail::retry_on_eintr([&] {
                return ::pread(log_fd_, buffer.data() + total, effective_want - total,
                               static_cast<off_t>(offset + total));
            });
            if (n < 0) return false;
            if (n == 0) break;  // EOF -- short read is legal, caller decides
            total += static_cast<std::size_t>(n);
        }
        out_read = total;
        return true;
    }
    bool write_tip_anchor(std::span<const std::byte> anchor_bytes) noexcept {
        last_write_status_ = IoWriteStatus::Ok;
        const std::string& tmp_path = tip_tmp_path_;
        int fd = ::open(tmp_path.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0600);
        if (fd < 0) {
            record_write_failure();
            return false;
        }
        std::size_t total = 0;
        bool ok = true;
        while (ok && total < anchor_bytes.size()) {
            const ssize_t written = detail::retry_on_eintr([&] {
                return ::write(fd, anchor_bytes.data() + total, anchor_bytes.size() - total);
            });
            if (written <= 0) {
                if (written < 0) {
                    record_write_failure();
                } else {
                    last_write_status_ = IoWriteStatus::OtherError;  // 0 bytes, errno not meaningful
                }
                ok = false;
                break;
            }
            total += static_cast<std::size_t>(written);
        }
        if (ok && detail::retry_on_eintr([&] { return ::fsync(fd); }) != 0) {
            record_write_failure();
            ok = false;
        }
        ::close(fd);
        if (!ok) return false;

        if (::rename(tmp_path.c_str(), tip_path_.c_str()) != 0) {
            record_write_failure();
            return false;
        }

        // Directory-entry fsync: the rename itself needs the containing
        // directory's metadata flushed for crash-durability, not just the
        // file's own contents.
        const std::string& dir = tip_dir_;
        int dir_fd = ::open(dir.c_str(), O_RDONLY);
        if (dir_fd < 0) {
            record_write_failure();
            return false;
        }
        const bool dir_ok = (detail::retry_on_eintr([&] { return ::fsync(dir_fd); }) == 0);
        if (!dir_ok) record_write_failure();
        ::close(dir_fd);
        return dir_ok;
    }
    bool read_tip_anchor(std::vector<std::byte>& out) noexcept {
        int fd = ::open(tip_path_.c_str(), O_RDONLY);
        if (fd < 0) return false;
        const off_t size = ::lseek(fd, 0, SEEK_END);
        if (size < 0) {
            ::close(fd);
            return false;
        }
        if (static_cast<std::uint64_t>(size) > kMaxDurableLogBytes ||
            !detail::try_resize(out, static_cast<std::size_t>(size))) {
            ::close(fd);
            return false;
        }
        bool ok = true;
        if (!out.empty()) {
            if (::lseek(fd, 0, SEEK_SET) < 0) {
                ok = false;
            } else {
                std::size_t total = 0;
                while (ok && total < out.size()) {
                    const ssize_t n = detail::retry_on_eintr(
                        [&] { return ::read(fd, out.data() + total, out.size() - total); });
                    if (n <= 0) {
                        ok = false;
                        break;
                    }
                    total += static_cast<std::size_t>(n);
                }
            }
        }
        ::close(fd);
        return ok;
    }

private:
    void record_write_failure() noexcept {
        last_write_status_ =
            (errno == ENOSPC || errno == EDQUOT) ? IoWriteStatus::DiskFull : IoWriteStatus::OtherError;
    }

    int lock_fd_{-1};
    int log_fd_{-1};
#endif

private:
    // Test seam for truncate_log(): the next N calls fail the way a truncate the OS refuses would. Process-wide and
    // consumed by truncate_log() alone; driven by DurableLogStoreTestHooks, a class defined only under native/tests/.
    // The friend declaration is unconditional and literal-identical across every TU, like every other TestHooks
    // class in this tree.
    friend class DurableLogStoreTestHooks;
    static inline std::atomic<std::uint32_t> test_fail_truncates_{0};
    static bool take_test_truncate_failure() noexcept {
        std::uint32_t n = test_fail_truncates_.load(std::memory_order_relaxed);
        while (n > 0) {
            if (test_fail_truncates_.compare_exchange_weak(n, n - 1, std::memory_order_relaxed)) return true;
        }
        return false;
    }

    std::string log_path_;
    std::string lock_path_;
    std::string tip_path_;
    std::string tip_tmp_path_;  // tip_path_ + ".tmp", built once by the constructor
#if !defined(_WIN32)
    std::string tip_dir_;  // the directory of tip_path_ ("." when it has none), built once by the constructor
#endif
    bool log_open_{false};
    IoWriteStatus last_write_status_{IoWriteStatus::Ok};
};

namespace detail {

// What recovery did with the bytes after the last complete frame (SAFE-03 crash-window slice, blueprint L-36).
enum class TornTail : std::uint8_t {
    None = 0,     // the file ends exactly at the last complete frame
    Dropped = 1,  // a torn tail was cut off and the new size is durable
    TooLong = 2,  // the bytes after the last frame are at least one whole frame: no torn append leaves that
    IoError = 3,  // the truncate failed (or the offsets are impossible): the caller must fence
};

// The ONLY place a log is ever shortened. Called by a recovery scan AFTER its anchor check passed, with `valid_end`
// = the end of the last complete frame it verified. A log that fails the anchor check, or that holds a frame which
// is complete but wrong (Corrupt), is never passed here: it is left byte-for-byte as it was, because those bytes
// are evidence, not debris.
//
// `max_tail_bytes` is the size of the largest frame the log can hold. A crash in the middle of ONE append leaves
// strictly fewer bytes than one frame, so a longer tail cannot be a torn append and is refused (TooLong) instead of
// being cut -- defense in depth against a scan bug turning into data loss. The torn bytes are discarded, not kept
// (owner decision, 2026-10-14).
inline TornTail discard_torn_tail(DurableLogStore& store, std::uint64_t valid_end, std::uint64_t file_size,
                                  std::uint64_t max_tail_bytes, std::uint64_t& dropped) noexcept {
    dropped = 0;
    if (valid_end > file_size) return TornTail::IoError;
    const std::uint64_t tail = file_size - valid_end;
    if (tail == 0) return TornTail::None;
    if (tail >= max_tail_bytes) return TornTail::TooLong;
    if (!store.truncate_log(valid_end)) return TornTail::IoError;
    dropped = tail;
    return TornTail::Dropped;
}

}  // namespace detail

}  // namespace hy
