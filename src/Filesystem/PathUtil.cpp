#include "PathUtil.h"

#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <filesystem>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace bv {
namespace pathutil {

bool SameRoot(const std::wstring& a, const std::wstring& b) {
    if (a.empty() || b.empty()) return false;
    const std::wstring ca = CanonicalForCompare(a);
    const std::wstring cb = CanonicalForCompare(b);
    if (!ca.empty() && !cb.empty()) return FoldForCompare(ca) == FoldForCompare(cb);
    if (a == b) return true;
    std::error_code ec;
    return std::filesystem::equivalent(a, b, ec);
}

namespace {

// Final normalized path of an existing file/directory (resolving symlinks,
// junctions and 8.3 names). Returns false when the path cannot be opened.
bool FinalPathForExisting(const std::wstring& abs, std::wstring& out) {
    const HANDLE h = CreateFileW(AddLongPathPrefix(abs).c_str(), 0,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    std::wstring buf(512, L'\0');
    for (;;) {
        const DWORD n = GetFinalPathNameByHandleW(h, buf.data(), static_cast<DWORD>(buf.size()),
                                                  FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (n == 0) {
            CloseHandle(h);
            return false;
        }
        if (n < buf.size()) {
            buf.resize(n);
            break;
        }
        buf.resize(static_cast<size_t>(n) + 1);
    }
    CloseHandle(h);
    out = NormalizeRoot(buf);
    return !out.empty();
}

} // namespace

std::wstring CanonicalForCompare(const std::wstring& path) {
    if (path.empty()) return {};
    std::wstring input = path;
    for (wchar_t& c : input) {
        if (c == L'/') c = L'\\';
    }
    input = NormalizeRoot(input);
    if (input.empty()) return {};

    // GetFullPathNameW preserves UNC roots and resolves relative/./.. forms.
    // Absolute long inputs are prefixed so paths beyond MAX_PATH also work.
    const bool absolute =
        input.size() >= 2 &&
        ((input[0] == L'\\' && input[1] == L'\\') ||
         (iswalpha(static_cast<wint_t>(input[0])) != 0 && input[1] == L':'));
    const std::wstring fullInput = absolute ? AddLongPathPrefix(input) : input;
    const DWORD cap = GetFullPathNameW(fullInput.c_str(), 0, nullptr, nullptr);
    if (cap == 0) return {};
    std::wstring full(cap, L'\0');
    const DWORD n = GetFullPathNameW(fullInput.c_str(), cap, full.data(), nullptr);
    if (n == 0 || n >= cap) return {};
    full.resize(n);
    full = NormalizeRoot(full);
    if (full.empty()) return {};

    size_t rootLen = 0;
    if (full.rfind(L"\\\\", 0) == 0) {
        const size_t s1 = full.find(L'\\', 2);
        if (s1 == std::wstring::npos || s1 == 2) return {};
        const size_t s2 = full.find(L'\\', s1 + 1);
        if (s2 == s1 + 1) return {}; // empty share name
        rootLen = (s2 == std::wstring::npos) ? full.size() : s2;
    } else if (full.size() >= 3 && iswalpha(static_cast<wint_t>(full[0])) != 0 &&
               full[1] == L':' && full[2] == L'\\') {
        rootLen = 3;
    } else {
        return {};
    }

    std::vector<std::wstring> tail;
    std::wstring cur = full;
    for (;;) {
        std::wstring resolved;
        if (FinalPathForExisting(cur, resolved)) {
            for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
                if (resolved.back() != L'\\') resolved.push_back(L'\\');
                resolved += *it;
            }
            return NormalizeRoot(resolved);
        }
        const DWORD attrs = GetFileAttributesW(AddLongPathPrefix(cur).c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES) return {}; // exists but cannot be opened
        const DWORD err = GetLastError();
        if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) return {};
        if (cur.size() <= rootLen) return {};
        const size_t slash = cur.rfind(L'\\');
        if (slash == std::wstring::npos || slash + 1 >= cur.size()) return {};
        tail.push_back(cur.substr(slash + 1));
        std::wstring parent = cur.substr(0, slash);
        if (parent.size() < rootLen) parent = cur.substr(0, rootLen);
        else if (parent.size() == 2 && parent[1] == L':') parent += L'\\';
        if (parent == cur) return {};
        cur = std::move(parent);
    }
}

bool IsAtOrBelow(const std::wstring& path, const std::wstring& root) {
    if (path.empty() || root.empty()) return false;
    const std::wstring child = CanonicalForCompare(path);
    const std::wstring parent = CanonicalForCompare(root);
    if (child.empty() || parent.empty()) return true;
    const std::wstring foldedChild = FoldForCompare(child);
    const std::wstring foldedParent = FoldForCompare(parent);
    if (foldedChild.size() < foldedParent.size()) return false;
    if (foldedChild.compare(0, foldedParent.size(), foldedParent) != 0) return false;
    if (foldedChild.size() == foldedParent.size()) return true;
    return foldedParent.back() == L'\\' || foldedChild[foldedParent.size()] == L'\\';
}

std::wstring NormalizeRoot(const std::wstring& root) {
    if (root.empty()) return root;
    std::wstring s = root;

    // Remove an explicit long-path prefix.
    if (s.rfind(L"\\\\?\\UNC\\", 0) == 0) {
        s = L"\\\\" + s.substr(8);
    } else if (s.rfind(L"\\\\?\\", 0) == 0) {
        s = s.substr(4);
    }

    // Trim trailing backslashes, but never reduce below a root form.
    while (s.size() > 3 && s.back() == L'\\') s.pop_back();

    if (s == L"\\\\") s = L"\\";
    return s;
}

std::wstring JoinRel(const std::wstring& rel, const std::wstring& name) {
    if (rel.empty()) return name;
    return rel + L"\\" + name;
}

std::wstring MakeAbsolute(const std::wstring& rootAbs, const std::wstring& rel) {
    if (rel.empty()) return rootAbs;
    return rootAbs + L"\\" + rel;
}

std::wstring AddLongPathPrefix(const std::wstring& abs) {
    if (abs.rfind(L"\\\\?\\", 0) == 0) return abs;
    if (abs.rfind(L"\\\\", 0) == 0) return L"\\\\?\\UNC\\" + abs.substr(2);
    return L"\\\\?\\" + abs;
}

std::wstring FoldForCompare(const std::wstring& s) {
    if (s.empty()) return s;
    // Allow room for possible multi-char case-folding expansions.
    std::wstring out(s.size() * 4, L'\0');
    int n = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE,
                          s.data(), static_cast<int>(s.size()),
                          &out[0], static_cast<int>(out.size()),
                          nullptr, nullptr, 0);
    if (n > 0) {
        out.resize(n);
        return out;
    }
    // Fallback: ASCII-only uppercasing (should never happen on Windows).
    out = s;
    for (wchar_t& c : out) {
        if (c >= L'a' && c <= L'z') c = static_cast<wchar_t>(c - L'a' + L'A');
    }
    return out;
}

std::wstring SanitizeFilePrefix(const std::wstring& source, size_t maxChars) {
    const std::wstring raw = source.substr(0, maxChars);
    std::wstring out;
    out.reserve(raw.size());
    bool lastWasGap = false;
    for (wchar_t c : raw) {
        const bool keep = (c == L'-' || c == L'_' || c == L'.' || iswalnum(c) != 0);
        if (keep) {
            out.push_back(c);
            lastWasGap = false;
        } else if (!lastWasGap) {
            out.push_back(L'_');
            lastWasGap = true;
        }
    }
    if (out.empty()) return L"backup";
    return out;
}

std::wstring MakeSessionBaseName(const std::wstring& source, int day, int month, int year,
                                 int hour, int minute) {
    std::wstring prefix = SanitizeFilePrefix(source, 7);
    while (!prefix.empty() && prefix.back() == L'_') prefix.pop_back();
    if (prefix.empty()) prefix = L"backup";
    wchar_t stamp[32];
    swprintf(stamp, 32, L"%02d_%02d_%04d_%02d_%02d", day, month, year, hour, minute);
    return prefix + L"_" + stamp;
}

std::wstring MakeSessionBaseNameNow(const std::wstring& source) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    return MakeSessionBaseName(source, static_cast<int>(st.wDay), static_cast<int>(st.wMonth),
                               static_cast<int>(st.wYear), static_cast<int>(st.wHour),
                               static_cast<int>(st.wMinute));
}

bool HasDescendant(const std::vector<std::wstring>& keys, const std::wstring& dirKey) {
    const std::wstring prefix = dirKey + L"\\";
    auto it = std::lower_bound(keys.begin(), keys.end(), prefix);
    for (; it != keys.end() && it->size() >= prefix.size() &&
                it->compare(0, prefix.size(), prefix) == 0;
         ++it) {
        return true;
    }
    return false;
}

std::string ToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                        nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), len,
                        nullptr, nullptr);
    return out;
}

std::wstring FromUtf8(const std::string& s) {
    if (s.empty()) return {};
    const int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                                        nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

} // namespace pathutil
} // namespace bv
