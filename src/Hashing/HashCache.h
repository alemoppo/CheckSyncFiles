#pragma once

#include <array>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

#include "Comparison/ScanMode.h"
#include "Filesystem/FileVersion.h"

namespace bv {
namespace hashing {

// Persistent SHA-256 cache. HashOneSide supplies a verified file version.
// Synthetic keys without a version are disjoint from all production lookups.
//
// Threading contract: Lookup() and Store() may be called concurrently from any
// number of hash worker threads (the map is mutex-protected). Save() must not
// overlap with in-flight Store() calls (in practice it runs after the workers
// have been drained).
class HashCache {
public:
    // Loads `filePath` if present and valid. A missing file is fine (empty
    // cache); a corrupt file is reported through `error` and ignored so a
    // broken cache never blocks a scan.
    explicit HashCache(const std::wstring& filePath, std::wstring& error);

    // `effPercent`/`effPattern` are ALWAYS the effective level (see
    // partial::EffectiveLevel): 100/Edges for any full read, whatever was
    // requested. A digest read fully under any requested combination shares
    // one key, so cross-run lookups hit regardless of the originating level.
    bool Lookup(const std::wstring& absPath, uint64_t size, uint64_t mtime,
                std::array<uint8_t, 32>& digest, int effPercent, PartialPattern effPattern,
                const FileVersion& version = {}) const;
    void Store(const std::wstring& absPath, uint64_t size, uint64_t mtime,
               const std::array<uint8_t, 32>& digest, int effPercent,
               PartialPattern effPattern,
                const FileVersion& version = {});

    // Writes the whole cache back. Returns false and fills `error` on I/O error.
    bool Save(std::wstring& error) const;

    size_t size() const;
    bool dirty() const { return dirty_; } // after joining workers

    // Text key (path, size, mtime, percent, pattern) + fixed binary version. The
    // separator is a control character, which NTFS forbids inside file names,
    // so it cannot collide. The pattern is ALWAYS normalized to Edges when
    // the effective percent is 100 (here, not only at callers): a full read
    // must produce one key whatever pattern was requested alongside it.
    static std::string MakeKey(const std::wstring& absPath, uint64_t size, uint64_t mtime,
                               int effPercent, PartialPattern effPattern,
                               const FileVersion& version = {});

private:
    std::string filePath_; // UTF-8
    mutable bool dirty_ = false;
    std::unordered_map<std::string, std::array<uint8_t, 32>> map_;

    // Guards map_ against concurrent Lookup()/Store() from hash worker threads.
    mutable std::mutex mutex_;
};

} // namespace hashing
} // namespace bv
