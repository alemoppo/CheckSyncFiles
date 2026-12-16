#include "Hashing/HashUtil.h"

#include "Filesystem/PathUtil.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace bv {
namespace hashing {

void HashOneSide(const std::wstring& absPath, uint64_t expectedSize, uint64_t expectedMtime,
                 bool& changed, HashStatus& status, Digest& digest, bool valid,
                 HashCache* cache, std::atomic<size_t>& cacheHits,
                 profiling::HashSession* session, profiling::Side side,
                 const std::atomic_bool* cancel, profiling::DirHashTop* dirHash,
                 const partial::PartialReadPlan* plan, int effPercent,
                 PartialPattern effPattern, FileVersion* observed) {
    if (observed) *observed = {};
    if (!valid) {
        status = HashStatus::ReadError;
        return;
    }
    const bool prof = session && session->prof && session->prof->enabled();

    // Unified single-handle flow:
    //
    //   CreateFile
    //     -> GetFileInformationByHandle (T1)
    //     -> cache lookup (hit => return WITHOUT hashing AND without T2)
    //     -> ReadFile + BCryptHashData
    //     -> GetFileInformationByHandle (T2)
    //     -> CloseHandle
    //
    // replaces the previous StatFile/Sha256File/StatFile sequence (which opened
    // and closed the file three times). Exclude concurrent writers and
    // renames for the lifetime of the read and metadata checks.
    const std::wstring win = pathutil::AddLongPathPrefix(absPath);
    HANDLE h = CreateFileW(win.c_str(), GENERIC_READ,
                           FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        // Same verdict as the old T1 StatFile() failure: NoAccess.
        status = HashStatus::NoAccess;
        return;
    }

    // T1: metadata BEFORE hashing, read from the shared handle.
    uint64_t sz = 0;
    uint64_t mt = 0;
    const uint64_t t1Start = prof ? profiling::QpcNow() : 0;
    FileVersion before;
    const bool wantVersion = cache || observed;
    if (!StatHandle(h, sz, mt, wantVersion ? &before : nullptr)) {
        if (prof) session->prof->NoteStatBefore(*session, side, profiling::QpcNow() - t1Start);
        CloseHandle(h);
        status = HashStatus::NoAccess;
        return;
    }
    if (prof) session->prof->NoteStatBefore(*session, side, profiling::QpcNow() - t1Start);
    changed = (sz != expectedSize) || (mt != expectedMtime);

    // No reliable version or stale enumeration: bypass the cache.
    // The Lookup() wall time is profiled (mutex-protected map) only when a
    // cache exists and profiling is on; otherwise one false branch.
    const bool wantCacheTiming = prof && cache;
    const uint64_t c0 = wantCacheTiming ? profiling::QpcNow() : 0;
    const bool cacheHit =
        cache && !changed && before.usable() &&
        cache->Lookup(absPath, sz, mt, digest, effPercent, effPattern, before);
    if (wantCacheTiming) {
        session->prof->NoteCacheLookup(*session, side, profiling::QpcNow() - c0);
    }
    if (cacheHit) {
        if (observed) *observed = before;
        CloseHandle(h);
        status = HashStatus::Ok;
        cacheHits.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    // FileTimings are collected whenever the hash profiler OR the
    // slowest-directories sink needs them; only the profiler's FileBegin/End
    // events stay gated on `prof`.
    const bool wantFt = prof || dirHash != nullptr;
    profiling::FileTimings ft;
    if (prof) session->prof->FileBegin(*session, side, absPath, expectedSize);
    if (wantFt) {
        status = Sha256FileFromHandle<true>(h, digest, &ft, cancel, plan);
    } else {
        status = Sha256FileFromHandle<false>(h, digest, nullptr, cancel, plan);
    }
    if (prof) session->prof->FileEnd(*session, side, absPath, expectedSize, ft,
                                     status == HashStatus::Ok);
    // Cache hits returned above without hashing, so reaching this point means
    // real read+hash work happened. Fed regardless of `status`: failed reads
    // still cost I/O time on this directory.
    if (dirHash) {
        dirHash->add(side, profiling::DirParent(absPath),
                     profiling::QpcToSeconds(ft.totalTicks));
    }
    if (status != HashStatus::Ok) {
        CloseHandle(h);
        return;
    }

    // T2: metadata AFTER hashing, read from the SAME handle.
    uint64_t szAfter = 0;
    uint64_t mtAfter = 0;
    const uint64_t t2Start = prof ? profiling::QpcNow() : 0;
    FileVersion after;
    const bool checked = StatHandle(h, szAfter, mtAfter, wantVersion ? &after : nullptr);
    if (prof) session->prof->NoteStatAfter(*session, side, profiling::QpcNow() - t2Start);
    CloseHandle(h);
    if (!checked) {
        status = HashStatus::ReadError;
        return;
    }
    if (HashMetadataChanged(sz, mt, szAfter, mtAfter) || !(before == after)) changed = true;
    if (changed || !before.usable()) return;
    if (observed) *observed = before;
    if (cache) cache->Store(absPath, sz, mt, digest, effPercent, effPattern, before);
}

} // namespace hashing
} // namespace bv
