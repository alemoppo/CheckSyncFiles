#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

#include "FileEntry.h"
#include "Profiling/DirTiming.h"

namespace bv {

// A non-fatal error produced during enumeration. The scan continues.
struct ScanError {
    std::wstring path;    // relative path of the failing directory ("" for the root)
    std::wstring message; // human readable (localized) message
    uint32_t winError = 0;
    // Set when the underlying storage disappeared (NAS/USB disconnected) while
    // scanning. The enumerator stops afterwards: continuing would only produce
    // more noise. The caller should surface this and let the user re-attach.
    bool lostDevice = false;
    bool subtreeOnly = false; // only this non-root directory's listing is unknown
};

// Interface implemented by all enumeration back-ends:
//   - Win32Enumerator : regular FindFirstFile/FindNextFile walk (all filesystems,
//                       SMB shares included)
//   - MftEnumerator   : NTFS Master File Table scan (Phase 4)
class IFileEnumerator {
public:
    using EntryCallback = std::function<bool(FileEntry&&)>; // return false to abort
    using ErrorCallback = std::function<void(const ScanError&)>;
    // Called after each directory is finished (so the totals grow); currentPath
    // is the directory just completed (owned by the enumerator during the call).
    // `bytes` is the cumulative size of the files reported so far.
    using ProgressCallback =
        std::function<void(uint64_t files, uint64_t dirs, uint64_t bytes,
                           const std::wstring& currentPath)>;

    virtual ~IFileEnumerator() = default;

    // Enumerates every file and directory under `root` in depth-first order.
    // Directories themselves are reported as entries (with isDirectory=true).
    // Returns true on success or early abort requested by the callback;
    // false if any part of the tree could not be enumerated.
    //
    // `onProgress` (optional) is invoked periodically with running totals to
    // drive a progress bar; a default no-op is used when omitted.
    // `cancel` (optional) is polled by the enumerator so long internal passes
    // (e.g. the raw MFT record sweep) can be aborted promptly, not only when
    // the next entry callback fires.
    virtual bool enumerate(const std::wstring& root,
                           const EntryCallback& onEntry,
                           const ErrorCallback& onError,
                           const ProgressCallback& onProgress = {},
                           const std::atomic_bool* cancel = nullptr) = 0;

    // Optional per-directory listing-time sink for the "slowest directories"
    // feature. Default no-op so test doubles and back-ends without per-dir
    // timing stay untouched. `relPrefix` lets a backend that delegates a
    // subtree to another enumerator (MFT -> Win32 fallback) keep reporting
    // scan-root-relative paths.
    virtual void setDirListSink(profiling::DirListSink* sink,
                                const std::wstring& relPrefix = std::wstring()) {
        (void)sink;
        (void)relPrefix;
    }
};

} // namespace bv
