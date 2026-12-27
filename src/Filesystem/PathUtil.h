#pragma once

#include <string>
#include <vector>
#include <unordered_set>

namespace bv {
namespace pathutil {

// True for two non-empty paths naming the same live comparison root.
bool SameRoot(const std::wstring& a, const std::wstring& b);

// Empty only when the two live roots can be used together.
std::wstring LiveRootError(const std::wstring& a, const std::wstring& b,
                           bool* unavailable = nullptr);

// Resolves a path to an absolute canonical form (long path prefix and UNC
// aware) for case-insensitive containment/identity checks. Missing tail
// components are kept lexically after resolving the existing prefix.
// Returns an empty string when the path cannot be resolved.
std::wstring CanonicalForCompare(const std::wstring& path);

// True when `path` is at or below `root` (both canonicalized). Also returns
// true on resolution failure, so safety checks fail closed.
bool IsAtOrBelow(const std::wstring& path, const std::wstring& root);

// Cleans a user-supplied root path:
//  - strips a leading "\\?\" or "\\?\UNC\" prefix if present
//  - removes trailing backslashes (keeping roots like "D:\\" and "\\\\server\\share")
// Returns an empty string for an empty input.
std::wstring NormalizeRoot(const std::wstring& root);

// Resolve relative paths and dot components without following links.
std::wstring AbsolutePath(const std::wstring& path);

// Joins a relative path and a single path component with '\\'.
// JoinRel(L"", L"a") == L"a", JoinRel(L"a", L"b") == L"a\\b".
std::wstring JoinRel(const std::wstring& rel, const std::wstring& name);

// Returns the absolute path for root + relative path (no long-path prefix).
std::wstring MakeAbsolute(const std::wstring& rootAbs, const std::wstring& rel);

// Prepends the "\\?\" long-path prefix (or "\\?\UNC\" for UNC paths) so that
// Win32 APIs accept paths longer than MAX_PATH and UNC paths.
std::wstring AddLongPathPrefix(const std::wstring& abs);

// Case-folds a string for comparison. Windows/SMB filesystems are
// case-insensitive; this mirrors NTFS behaviour (uppercase, invariant locale).
// Used as the key normalization for case-insensitive matching.
std::wstring FoldForCompare(const std::wstring& s);

class ListingGaps {
    std::unordered_set<std::wstring> paths_;
public:
    explicit ListingGaps(const std::vector<std::wstring>& paths) {
        for (const auto& p : paths) paths_.insert(FoldForCompare(p));
    }
    bool contains(const std::wstring& rel) const {
        if (paths_.empty()) return false;
        auto key = FoldForCompare(rel);
        for (;;) {
            if (paths_.count(key)) return true;
            const auto slash = key.rfind(L'\\');
            if (slash == std::wstring::npos) return false;
            key.resize(slash);
        }
    }
};

// True if the sorted (ascending) `keys` list contains an entry that is a strict
// descendant of `dirKey`, i.e. starts with dirKey + "\\". Used to suppress
// redundant "directory" lines when the whole subtree is already reported.
bool HasDescendant(const std::vector<std::wstring>& keys, const std::wstring& dirKey);

// Wide (UTF-16 on Windows) <-> UTF-8 conversion via CP_UTF8, used by the
// exporters and the binary snapshot / hash-cache formats.
std::string ToUtf8(const std::wstring& w);
std::wstring FromUtf8(const std::string& s);

// Sanitizes the first `maxChars` characters of `source` for use inside a file
// name: every character that is not a letter, digit, '-', '_' or '.' becomes
// '_', collapsing consecutive replacements into a single '_'. Returns
// L"backup" when nothing usable remains (empty source or only specials).
std::wstring SanitizeFilePrefix(const std::wstring& source, size_t maxChars);

// Default session base name (no extension; the session store appends
// .bvss/.bvj): <prefix>_<DD>_<MM>_<YYYY>_<HH>_<mm>, with trailing '_' of the
// prefix trimmed so the separator is exactly one '_'.
std::wstring MakeSessionBaseName(const std::wstring& source, int day, int month, int year,
                                 int hour, int minute);
// Same with the current local day/month/year/hour/minute.
std::wstring MakeSessionBaseNameNow(const std::wstring& source);

} // namespace pathutil
} // namespace bv
