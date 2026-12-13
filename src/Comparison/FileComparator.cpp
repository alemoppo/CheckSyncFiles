#include "FileComparator.h"

#include <algorithm>

#include "Comparison/HashPhase.h"
#include "Filesystem/PathUtil.h"

namespace bv {

namespace {

constexpr uint32_t kWinErrorAccessDenied = 5; // ERROR_ACCESS_DENIED

bool UnderGap(const std::wstring& rel, const std::vector<std::wstring>& gaps) {
    if (gaps.empty()) return false;
    const auto key = pathutil::FoldForCompare(rel);
    for (const auto& folded : gaps) {
        if (key == folded || (key.size() > folded.size() &&
            key.compare(0, folded.size(), folded) == 0 && key[folded.size()] == L'\\'))
            return true;
    }
    return false;
}

} // namespace

bool FileComparator::run(const std::wstring& destRoot,
                         IFileEnumerator& destEnumerator,
                         ResultSet& out,
                         const IFileEnumerator::ProgressCallback& onProgress,
                         const std::atomic_bool* cancel) {
    std::vector<std::wstring> extraFolded; // every extra path (files + dirs), folded
    std::vector<std::wstring> gaps;
    bool unknownExtent = false;

    if (!source_.complete()) {
        out.markIncomplete();
        return false;
    }
    destRoot_ = destRoot;
    const bool destOk = destEnumerator.enumerate(
        destRoot,
        [&](FileEntry&& e) {
            if (cancel && cancel->load(std::memory_order_relaxed)) {
                return false; // stop the comparison early
            }
            if (e.isDirectory) {
                ++out.stats.destDirs;
            } else {
                ++out.stats.destFiles;
                out.stats.bytesDest += e.size;
            }

            FileEntry src;
            if (source_.tryErase(e.relativePath, src)) {
                classifyMatched(src, e, out);
            } else {
                FileResult r;
                r.status = Status::Extra;
                r.fullPath = pathutil::MakeAbsolute(destRoot_, e.relativePath);
                r.relativePath = std::move(e.relativePath);
                r.sizeDest = e.size;
                r.mtimeDest = e.lastWriteTime;
                r.isDirectory = e.isDirectory;
                r.reparseKind = e.reparseKind;
                r.dstIsDirectory = e.isDirectory; // source absent
                extraFolded.push_back(pathutil::FoldForCompare(r.relativePath));
                if (e.isDirectory) {
                    ++out.stats.extraDirs;
                } else {
                    ++out.stats.extraFiles;
                }
                out.problems.push_back(std::move(r));
            }
            return true;
        },
         [&](const ScanError& err) {
            out.enumerationComplete = false;
            if (err.subtreeOnly && !err.lostDevice)
                gaps.push_back(pathutil::FoldForCompare(err.path));
            else unknownExtent = true;
            FileResult r;
            r.isDirectory = true; // errors occur on directories we cannot read
            r.fullPath = pathutil::MakeAbsolute(destRoot_, err.path);
            r.relativePath = err.path;
            r.errorMessage = err.message;
            if (err.winError == kWinErrorAccessDenied) {
                r.status = Status::AccessDenied;
                ++out.stats.accessDenied;
            } else {
                r.status = Status::ReadError;
                ++out.stats.readErrors;
            }
            out.problems.push_back(std::move(r));
        },
        onProgress, cancel);

    if (unknownExtent || (cancel && cancel->load()) || (!destOk && gaps.empty())) {
        out.markIncomplete();
        // Extra rows are provisional until both listings are complete.
        out.problems.erase(std::remove_if(out.problems.begin(), out.problems.end(),
            [](const FileResult& r) { return r.status == Status::Extra; }), out.problems.end());
        out.stats.extraFiles = out.stats.extraDirs = 0;
        return false;
    }

    if (!gaps.empty()) {
        out.problems.erase(std::remove_if(out.problems.begin(), out.problems.end(),
            [&](const FileResult& r) {
                if (r.status != Status::Extra || !UnderGap(r.relativePath, gaps)) return false;
                if (r.isDirectory) --out.stats.extraDirs;
                else --out.stats.extraFiles;
                ++out.stats.suppressedUnderGaps;
                return true;
            }), out.problems.end());
    }
    // Only report an extra directory if it has no extra descendant: if the
    // whole subtree is extra, its children are reported individually and a
    // "directory missing" line would just be noise. Empty extra dirs matter.
    if (!extraFolded.empty()) {
        std::sort(extraFolded.begin(), extraFolded.end());
        extraFolded.erase(std::unique(extraFolded.begin(), extraFolded.end()), extraFolded.end());

        std::vector<FileResult> filtered;
        filtered.reserve(out.problems.size());
        for (FileResult& r : out.problems) {
            const bool redundantDir =
                r.status == Status::Extra && r.isDirectory &&
                pathutil::HasDescendant(extraFolded, pathutil::FoldForCompare(r.relativePath));
            if (!redundantDir) {
                filtered.push_back(std::move(r));
            }
        }
        out.problems = std::move(filtered);
    }

    recordMissing(out, gaps);
    if (!gaps.empty()) out.markIncomplete();
    return true;
}

void FileComparator::classifyMatched(FileEntry& src, FileEntry& dst, ResultSet& out) {
    // Same link semantics as the concurrent path (see TryClassifyLinks).
    if (LinkDecision link = TryClassifyLinks(src, dst, sourceRoot_, destRoot_); link.handled) {
        if (link.identical) {
            if (link.identicalIsDir) {
                ++out.stats.identicalDirs;
            } else {
                ++out.stats.identicalFiles;
            }
        } else {
            switch (link.row.status) {
                case Status::ContentMismatch: ++out.stats.contentMismatch; break;
                case Status::ReadError: ++out.stats.readErrors; break;
                default: ++out.stats.sizeMismatch; break;
            }
            out.problems.push_back(std::move(link.row));
        }
        return;
    }

    const bool srcDir = src.isDirectory;
    const bool dstDir = dst.isDirectory;

    if (srcDir && dstDir) {
        ++out.stats.identicalDirs;
        return;
    }
    if (srcDir != dstDir) {
        // File where a directory is expected (or vice versa): definitely
        // different, classified as a size/type mismatch. The row carries the
        // SOURCE side type (sync converges destination to source).
        ++out.stats.sizeMismatch;
        FileResult r;
        r.status = Status::SizeMismatch;
        r.fullPath = pathutil::MakeAbsolute(destRoot_, dst.relativePath);
        r.relativePath = std::move(dst.relativePath);
        r.sizeSource = src.size;
        r.mtimeSource = src.lastWriteTime;
        r.sizeDest = dst.size;
        r.mtimeDest = dst.lastWriteTime;
        r.isDirectory = srcDir;
        r.srcIsDirectory = srcDir;
        r.srcReparseKind = ReparseKind::None; // links never reach here
        r.dstIsDirectory = dstDir;
        out.problems.push_back(std::move(r));
        return;
    }

    switch (mode_) {
        case ScanMode::Presence:
            ++out.stats.identicalFiles;
            break;
        case ScanMode::Size:
            if (src.size == dst.size) {
                ++out.stats.identicalFiles;
            } else {
                ++out.stats.sizeMismatch;
                FileResult r;
                r.status = Status::SizeMismatch;
                r.fullPath = pathutil::MakeAbsolute(destRoot_, dst.relativePath);
                r.relativePath = std::move(dst.relativePath);
                r.sizeSource = src.size;
                r.mtimeSource = src.lastWriteTime;
                r.sizeDest = dst.size;
                r.mtimeDest = dst.lastWriteTime;
                r.isDirectory = src.isDirectory; // file-file here, always false
                r.srcIsDirectory = false; // file-file here (dirs/links above)
                r.srcReparseKind = ReparseKind::None;
                r.dstIsDirectory = false;
                out.problems.push_back(std::move(r));
            }
            break;
        case ScanMode::Content:
            if (src.size == dst.size) {
                // Same path + size: defer to the hash phase. The relative path
                // is taken from `dst` before either entry is moved/used later.
                ContentCandidate hp;
                hp.relativePath = dst.relativePath;
                hp.sizeSource = src.size;
                hp.sizeDest = dst.size;
                hp.srcMtime = src.lastWriteTime; // for change-detection + cache key
                hp.dstMtime = dst.lastWriteTime;
                pendingHashes_.push_back(std::move(hp));
            } else {
                ++out.stats.sizeMismatch;
                FileResult r;
                r.status = Status::SizeMismatch;
                r.fullPath = pathutil::MakeAbsolute(destRoot_, dst.relativePath);
                r.relativePath = dst.relativePath;
                r.sizeSource = src.size;
                r.mtimeSource = src.lastWriteTime;
                r.sizeDest = dst.size;
                r.mtimeDest = dst.lastWriteTime;
                r.isDirectory = src.isDirectory; // file-file here, always false
                r.srcIsDirectory = false; // file-file here (dirs/links above)
                r.srcReparseKind = ReparseKind::None;
                r.dstIsDirectory = false;
                out.problems.push_back(std::move(r));
            }
            break;
    }
}

void FileComparator::runHashing(
    ThreadPool& pool, ResultSet& out, const std::atomic_bool* cancel,
    const std::function<void(uint64_t done, uint64_t total)>& onProgress,
    hashing::HashCache* cache, ContentVerifyLevel verify) {
    cacheHits_.store(0, std::memory_order_relaxed);
    const bool offline = sourceRoot_.empty(); // digests live in the index
    RunHashPhase(pendingHashes_, pool, offline, &source_, sourceRoot_, destRoot_, out, cancel,
                 onProgress, cache, cacheHits_, nullptr, nullptr, verify);
}

void FileComparator::recordMissing(ResultSet& out, const std::vector<std::wstring>& gaps) {
    struct Item {
        std::wstring key;
        const FileEntry* entry;
    };

    std::vector<Item> items;
    items.reserve(source_.size());
    for (const auto& kv : source_.entries()) {
        if (UnderGap(kv.second.relativePath, gaps)) {
            ++out.stats.suppressedUnderGaps;
            continue;
        }
        items.push_back({kv.first, &kv.second});
    }
    std::sort(items.begin(), items.end(),
              [](const Item& a, const Item& b) { return a.key < b.key; });

    std::vector<std::wstring> keys;
    keys.reserve(items.size());
    for (const auto& it : items) keys.push_back(it.key);

    for (const auto& it : items) {
        const FileEntry& e = *it.entry;
        if (e.isDirectory) {
            ++out.stats.missingDirs;
        } else {
            ++out.stats.missingFiles;
            FileResult r;
            r.status = Status::Missing;
            r.fullPath = pathutil::MakeAbsolute(sourceRoot_, e.relativePath);
            r.relativePath = e.relativePath;
            r.sizeSource = e.size;
            r.mtimeSource = e.lastWriteTime;
            r.isDirectory = false;
            r.reparseKind = e.reparseKind;
            r.srcIsDirectory = e.isDirectory;
            r.srcReparseKind = e.reparseKind; // destination absent
            out.problems.push_back(std::move(r));
        }
    }

    // Report only empty missing directories (children are reported separately).
    for (const auto& it : items) {
        if (!it.entry->isDirectory) continue;
        if (pathutil::HasDescendant(keys, it.key)) continue;
        FileResult r;
        r.status = Status::Missing;
        r.fullPath = pathutil::MakeAbsolute(sourceRoot_, it.entry->relativePath);
        r.relativePath = it.entry->relativePath;
        r.isDirectory = true;
        r.reparseKind = it.entry->reparseKind;
        r.mtimeSource = it.entry->lastWriteTime;
        r.srcIsDirectory = true;
        r.srcReparseKind = it.entry->reparseKind; // destination absent
        out.problems.push_back(std::move(r));
    }
}

} // namespace bv
