#include "PathUtil.h"

#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <filesystem>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace bv {
namespace pathutil {

namespace {

bool ContainsPath(const std::wstring& parent, const std::wstring& child) {
    return child.compare(0, parent.size(), parent) == 0 &&
           (child.size() == parent.size() || parent.back() == L'\\' ||
            child[parent.size()] == L'\\');
}

// Compare directory identities across different drive/share spellings. Some
// SMB servers don't supply reliable IDs, so canonical paths remain essential.
struct DirectoryId {
    DWORD volume = 0;
    ULONGLONG index = 0;
    bool matches(const DirectoryId& other) const {
        return index && volume == other.volume && index == other.index;
    }
};

DirectoryId Identify(const std::wstring& path) {
    HANDLE h = CreateFileW(AddLongPathPrefix(path).c_str(), 0,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = GetFileInformationByHandle(h, &info) != FALSE;
    CloseHandle(h);
    if (!ok || !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return {};
    return {info.dwVolumeSerialNumber,
            (static_cast<ULONGLONG>(info.nFileIndexHigh) << 32) | info.nFileIndexLow};
}

bool HasAncestor(std::wstring path, DirectoryId id) {
    if (!id.index) return false;
    size_t boundary = 3; // X:\ drive root
    if (path.rfind(L"\\\\", 0) == 0) {
        const auto server = path.find(L'\\', 2);
        if (server == std::wstring::npos) return false;
        boundary = path.find(L'\\', server + 1); // never open just the server
    }
    while (path.size() > boundary) {
        const auto slash = path.rfind(L'\\');
        if (slash == std::wstring::npos) break;
        path.resize(slash < boundary ? boundary : slash);
        if (id.matches(Identify(path))) return true;
    }
    return false;
}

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
    // Apply the extended prefix only after resolving dot components.
    std::wstring full = NormalizeRoot(AbsolutePath(input));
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

bool SameRoot(const std::wstring& a, const std::wstring& b) {
    if (a.empty() || b.empty()) return false;
    if (a == b) return true;
    const auto ca = CanonicalForCompare(a), cb = CanonicalForCompare(b);
    if (ca.empty() || cb.empty()) return false;
    return FoldForCompare(ca) == FoldForCompare(cb) || Identify(ca).matches(Identify(cb));
}

std::wstring LiveRootError(const std::wstring& a, const std::wstring& b, bool* unavailable) {
    const auto ca = CanonicalForCompare(a), cb = CanonicalForCompare(b);
    if (unavailable) *unavailable = ca.empty() || cb.empty();
    if (ca.empty() || cb.empty())
        return L"Impossibile verificare i percorsi. Controlla l'accesso a entrambe le cartelle.";
    const auto fa = FoldForCompare(ca), fb = FoldForCompare(cb);
    const auto idA = Identify(ca), idB = Identify(cb);
    if (fa == fb || idA.matches(idB))
        return L"Sorgente (A) e destinazione (B) coincidono. Scegli due cartelle diverse.";
    if (ContainsPath(fa, fb) || ContainsPath(fb, fa) ||
        HasAncestor(ca, idB) || HasAncestor(cb, idA))
        return L"Una cartella contiene l'altra. Per evitare perdite di dati, scegli due cartelle non annidate.";
    return {};
}

bool IsAtOrBelow(const std::wstring& path, const std::wstring& root) {
    if (path.empty() || root.empty()) return false;
    const std::wstring child = CanonicalForCompare(path);
    const std::wstring parent = CanonicalForCompare(root);
    if (child.empty() || parent.empty()) return true;
    return ContainsPath(FoldForCompare(parent), FoldForCompare(child));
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
    if (!rootAbs.empty() && rootAbs.back() == L'\\') return rootAbs + rel;
    return rootAbs + L"\\" + rel;
}

std::wstring AbsolutePath(const std::wstring& path) {
    if (path.empty()) return {};
    // A bare drive in the GUI or CLI means its root, independent of the
    // process's per-drive current directory. Keep X:relative unchanged.
    if (path.size() == 2 && path[1] == L':' &&
        ((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z')))
        return path + L"\\";
    const DWORD cap = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (!cap) return {};
    std::wstring full(cap, L'\0');
    const DWORD n = GetFullPathNameW(path.c_str(), cap, full.data(), nullptr);
    if (!n || n >= cap) return {};
    full.resize(n);
    return full;
}

std::wstring AddLongPathPrefix(const std::wstring& abs) {
    if (abs.rfind(L"\\\\?\\", 0) == 0) return abs;
    if (abs.empty()) return {};
    if ((abs.rfind(L"\\\\", 0) != 0 &&
         (abs.size() < 3 || abs[1] != L':' || abs[2] != L'\\')) ||
        abs.find(L'/') != std::wstring::npos) {
        const auto full = AbsolutePath(abs);
        if (full.empty()) return {};
        return full.rfind(L"\\\\", 0) == 0 ? L"\\\\?\\UNC\\" + full.substr(2) : L"\\\\?\\" + full;
    }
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
