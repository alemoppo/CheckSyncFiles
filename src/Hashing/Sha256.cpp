#include "Hashing/Sha256.h"

#include <limits>
#include <vector>

#include <bcrypt.h>

#include "Filesystem/PathUtil.h"
#include "Profiling/HashProfile.h"

namespace bv {
namespace hashing {

namespace {

constexpr DWORD kiChunk = 1024 * 1024; // 1 MiB streaming buffer

// Path-opening wrapper used by the two public Sha256File overloads: open the
// file, hash the handle, close it, and report `totalTicks` over the WHOLE
// Sha256File() span (open -> close), matching the pre-refactor semantics. The
// actual ReadFile / BCryptHashData loop lives in Sha256FileFromHandle below and
// is shared with HashOneSide's unified single-handle flow.
template <bool Profile>
HashStatus Sha256FileImpl(const std::wstring& path, std::array<uint8_t, 32>& digest,
                          profiling::FileTimings* timings, const std::atomic_bool* cancel,
                          const std::function<void()>& onChunkHashed) {
    const uint64_t t0 = profiling::QpcNow();
    const std::wstring win = pathutil::AddLongPathPrefix(path);
    HANDLE h = CreateFileW(win.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if constexpr (Profile) {
            if (timings) {
                timings->readTicks = 0;
                timings->hashTicks = 0;
                timings->bytesRead = 0;
                timings->totalTicks = profiling::QpcNow() - t0;
            }
        }
        return GetLastError() == ERROR_ACCESS_DENIED ? HashStatus::NoAccess
                                                     : HashStatus::ReadError;
    }

    const HashStatus result = Sha256FileFromHandle<Profile>(
        h, digest, timings, cancel, nullptr, onChunkHashed);
    CloseHandle(h);
    if constexpr (Profile) {
        if (timings) timings->totalTicks = profiling::QpcNow() - t0;
    }
    return result;
}

} // namespace

// Read + hash of an ALREADY-OPEN handle. It NEVER closes `h` (the caller owns
// and closes the handle), so HashOneSide can reuse it after T1 and re-stat it
// at T2 without extra opens. `Profile` selects at compile time whether the QPC
// instrumentation is compiled in: the non-profiling instantiation is identical
// to the original loop with zero timing overhead, while the profiling
// instantiation records read/hash/total time and the bytes read around the
// existing ReadFile / BCryptHashData calls WITHOUT changing the loop structure
// or behaviour.
template <bool Profile>
HashStatus Sha256FileFromHandle(HANDLE h, std::array<uint8_t, 32>& digest,
                                profiling::FileTimings* timings,
                                const std::atomic_bool* cancel,
                                const partial::PartialReadPlan* plan,
                                const std::function<void()>& onChunkHashed) {
    const uint64_t t0 = profiling::QpcNow();
    const auto finalize = [&](uint64_t readT, uint64_t hashT, uint64_t bytes) {
        if constexpr (Profile) {
            if (timings) {
                timings->readTicks = readT;
                timings->hashTicks = hashT;
                timings->bytesRead = bytes;
                timings->totalTicks = profiling::QpcNow() - t0;
            }
        }
    };

    BCRYPT_ALG_HANDLE alg = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM,
                                                    nullptr, 0))) {
        finalize(0, 0, 0);
        return HashStatus::ReadError;
    }
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (!BCRYPT_SUCCESS(BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0))) {
        BCryptCloseAlgorithmProvider(alg, 0);
        finalize(0, 0, 0);
        return HashStatus::ReadError;
    }

    std::vector<uint8_t> buf(kiChunk);
    bool complete = true;
    bool cancelled = false;
    uint64_t readT = 0;
    uint64_t hashT = 0;
    uint64_t bytes = 0;
    // One chunk of work, shared by the full and partial loops below (same
    // ReadFile/BCryptHashData/timing structure). Returns false to stop.
    // `budget` caps this call's bytes; SIZE_MAX means "to EOF" (full read).
    const auto streamChunk = [&](uint64_t& budget) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            // Cancel lands: stop streaming now. The file was NOT fully hashed,
            // so this is neither Ok nor a read error -- the caller must treat
            // it as "no verdict" (exactly like a job that never started).
            cancelled = true;
            complete = false;
            return false;
        }
        uint64_t tr0 = 0;
        if constexpr (Profile) tr0 = profiling::QpcNow();
        DWORD want = static_cast<DWORD>(
            budget < buf.size() ? budget : static_cast<uint64_t>(buf.size()));
        DWORD read = 0;
        if (!ReadFile(h, buf.data(), want, &read, nullptr)) {
            complete = false;
            if constexpr (Profile) readT += profiling::QpcNow() - tr0;
            return false;
        }
        if constexpr (Profile) {
            readT += profiling::QpcNow() - tr0;
            bytes += read;
        }
        budget -= read;
        if (read == 0) return false; // EOF (or budget exhausted with no data)
        uint64_t th0 = 0;
        if constexpr (Profile) th0 = profiling::QpcNow();
        if (!BCRYPT_SUCCESS(BCryptHashData(hash, buf.data(), read, 0))) {
            complete = false;
            if constexpr (Profile) hashT += profiling::QpcNow() - th0;
            return false;
        }
        if constexpr (Profile) hashT += profiling::QpcNow() - th0;
        if (onChunkHashed) onChunkHashed();
        return true;
    };

    if (plan == nullptr || plan->isFullRead) {
        // Whole-file path: stream to EOF or cancellation.
        uint64_t budget = (std::numeric_limits<uint64_t>::max)();
        while (budget > 0 && streamChunk(budget)) {
        }
    } else {
        // Partial path: seek to each non-empty planned block and stream
        // exactly its length, feeding the SAME hash context throughout (one
        // final digest). A block never assumes a sibling exists: Center
        // yields a single block (len2 == 0 skips cleanly).
        const uint64_t offs[2] = {plan->off1, plan->off2};
        const uint64_t lens[2] = {plan->len1, plan->len2};
        for (int s = 0; s < 2 && complete && !cancelled; ++s) {
            uint64_t budget = lens[s];
            if (budget == 0) continue;
            LARGE_INTEGER li;
            li.QuadPart = static_cast<LONGLONG>(offs[s]);
            if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) {
                complete = false; // seek past a shrunk file: read error
                break;
            }
            while (budget > 0 && streamChunk(budget)) {
            }
            // Stopped early with no error and no cancel: EOF before the
            // budget ran out (the file shrank mid-read). Like the full loop,
            // EOF ends everything: hash the prefix actually read.
            if (complete && !cancelled && budget > 0) break;
        }
    }

    HashStatus result;
    if (cancelled) {
        result = HashStatus::Cancelled;
    } else if (complete &&
               BCRYPT_SUCCESS(BCryptFinishHash(hash, digest.data(),
                                               static_cast<ULONG>(digest.size()), 0))) {
        result = HashStatus::Ok;
    } else {
        result = HashStatus::ReadError;
    }

    BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg, 0);
    finalize(readT, hashT, bytes);
    return result;
}

// Explicit instantiations declared in the header: make both compile-time
// variants linkable from HashUtil.cpp without putting the BCrypt/Windows types
// in the public header.
template HashStatus Sha256FileFromHandle<false>(HANDLE, std::array<uint8_t, 32>&,
                                                profiling::FileTimings*,
                                                const std::atomic_bool*,
                                                const partial::PartialReadPlan*,
                                                const std::function<void()>&);
template HashStatus Sha256FileFromHandle<true>(HANDLE, std::array<uint8_t, 32>&,
                                               profiling::FileTimings*,
                                               const std::atomic_bool*,
                                                const partial::PartialReadPlan*,
                                                const std::function<void()>&);

HashStatus Sha256File(const std::wstring& path, std::array<uint8_t, 32>& digest,
                      profiling::FileTimings* timings, const std::atomic_bool* cancel,
                      const std::function<void()>& onChunkHashed) {
    return timings ? Sha256FileImpl<true>(path, digest, timings, cancel, onChunkHashed)
                    : Sha256FileImpl<false>(path, digest, nullptr, cancel, onChunkHashed);
}

bool StatHandle(HANDLE h, uint64_t& size, uint64_t& lastWriteTime, FileVersion* version) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h, &info)) return false;
    if (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
        return false;
    if (version) {
        *version = {};
        FILE_BASIC_INFO basic{};
        if (GetFileInformationByHandleEx(h, FileBasicInfo, &basic, sizeof basic)) {
            version->volume = info.dwVolumeSerialNumber;
            version->fileId = (static_cast<uint64_t>(info.nFileIndexHigh) << 32) |
                              info.nFileIndexLow;
            version->changeTime = static_cast<uint64_t>(basic.ChangeTime.QuadPart);
        }
    }
    size = (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    lastWriteTime = (static_cast<uint64_t>(info.ftLastWriteTime.dwHighDateTime) << 32) |
                    info.ftLastWriteTime.dwLowDateTime;
    return true;
}

bool SameFileVersion(const std::wstring& path, uint64_t size, uint64_t mtime,
                     const FileVersion& expected) {
    if (!expected.usable()) return false;
    HANDLE h = CreateFileW(pathutil::AddLongPathPrefix(path).c_str(), GENERIC_READ,
                           FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    FileVersion current;
    uint64_t bytes = 0, time = 0;
    const bool ok = StatHandle(h, bytes, time, &current);
    CloseHandle(h);
    return ok && size == bytes && mtime == time && current == expected;
}

bool Sha256Bytes(const void* data, size_t size, std::array<uint8_t, 32>& digest) {
    digest.fill(0);
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM,
                                                    nullptr, 0)))
        return false;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (!BCRYPT_SUCCESS(BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0))) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return false;
    }
    const NTSTATUS hs = (size == 0)
        ? BCryptHashData(hash, nullptr, 0, 0)
        : BCryptHashData(hash, static_cast<PUCHAR>(const_cast<void*>(data)),
                         static_cast<ULONG>(size), 0);
    bool ok = BCRYPT_SUCCESS(hs);
    if (ok) {
        ok = BCRYPT_SUCCESS(
            BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0));
    }
    BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

bool StatFile(const std::wstring& path, uint64_t& size, uint64_t& lastWriteTime) {
    const std::wstring win = pathutil::AddLongPathPrefix(path);
    HANDLE h = CreateFileW(win.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const bool ok = StatHandle(h, size, lastWriteTime);
    CloseHandle(h);
    return ok;
}

} // namespace hashing
} // namespace bv
