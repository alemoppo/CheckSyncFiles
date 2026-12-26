#include "Sync/SyncFs.h"

#include "Filesystem/PathUtil.h"
#include "Sync/SyncPath.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>

#include "Hashing/Sha256.h"

namespace bv {
namespace sync {
namespace {

std::wstring WinFailure(const wchar_t* operation, DWORD code, const std::wstring& path) {
    wchar_t text[1024]{};
    DWORD n = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             nullptr, code, 0, text, 1024, nullptr);
    while (n && (text[n-1] == L'\r' || text[n-1] == L'\n')) --n;
    auto message = std::wstring(operation) + L" (Windows " + std::to_wstring(code) + L")";
    if (n) message += L": " + std::wstring(text, n);
    message += L"\n" + path;
    SetLastError(code);
    return message;
}

std::wstring Prefixed(const std::wstring& abs) {
    return pathutil::AddLongPathPrefix(abs);
}

struct ScopedHandle {
    HANDLE handle;
    ~ScopedHandle() {
        if (handle == INVALID_HANDLE_VALUE) return;
        const DWORD code = GetLastError();
        CloseHandle(handle);
        SetLastError(code);
    }
};

bool WasCancelled(const std::atomic_bool* cancel) {
    return cancel && cancel->load(std::memory_order_relaxed);
}

DWORD CopyProgressBridge(LARGE_INTEGER /*total*/, LARGE_INTEGER /*done*/, LARGE_INTEGER /*strmTotal*/,
                         LARGE_INTEGER /*strmDone*/, DWORD /*stream*/, DWORD /*reason*/,
                         HANDLE /*src*/, HANDLE /*dst*/, LPVOID data) {
    const auto* cancel = static_cast<const std::atomic_bool*>(data);
    if (!cancel) return PROGRESS_CONTINUE;
    return WasCancelled(cancel) ? PROGRESS_CANCEL : PROGRESS_CONTINUE;
}

bool SetAttributes(HANDLE h, DWORD attrs) {
    FILE_BASIC_INFO basic{};
    basic.FileAttributes = attrs ? attrs : FILE_ATTRIBUTE_NORMAL;
    return SetFileInformationByHandle(h, FileBasicInfo, &basic, sizeof basic) != FALSE;
}

// Windows may refuse replacement even with a delete-sharing handle open.
// Remember the identity before clearing read-only, then close before rename.
bool PublishReplacement(const std::wstring& tmp, const std::wstring& dst,
                        const std::wstring& abs, const SyncEntry& expected,
                        std::wstring& error) {
    const DWORD attrs = GetFileAttributesW(dst.c_str());
    const bool readOnly = attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY);
    const DWORD access = FILE_READ_ATTRIBUTES | (readOnly ? FILE_WRITE_ATTRIBUTES : 0);
    HANDLE h = CreateFileW(dst.c_str(), access, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    ScopedHandle guard{h};
    BY_HANDLE_FILE_INFORMATION info{};
    if (h == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(h, &info)) {
        error = WinFailure(L"Apertura destinazione fallita", GetLastError(), abs);
        return false;
    }
    if ((info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
        !MatchesEntry(abs, expected)) {
        error = L"destinazione modificata o in uso: " + abs;
        SetLastError(ERROR_INVALID_DATA);
        return false;
    }
    if (readOnly && (info.nNumberOfLinks > 1 ||
                     !SetAttributes(h, info.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY))) {
        error = L"destinazione di sola lettura preservata: " + abs;
        SetLastError(ERROR_ACCESS_DENIED);
        return false;
    }
    CloseHandle(h);
    guard.handle = INVALID_HANDLE_VALUE;
    if (MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return true;
    const DWORD code = GetLastError();
    error = WinFailure(L"Sostituzione fallita", code, abs);
    if (readOnly) {
        guard.handle = CreateFileW(dst.c_str(), access, FILE_SHARE_READ, nullptr,
                                   OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        BY_HANDLE_FILE_INFORMATION current{};
        if (guard.handle == INVALID_HANDLE_VALUE ||
            !GetFileInformationByHandle(guard.handle, &current) ||
            current.dwVolumeSerialNumber != info.dwVolumeSerialNumber ||
            current.nFileIndexHigh != info.nFileIndexHigh ||
            current.nFileIndexLow != info.nFileIndexLow ||
            !SetAttributes(guard.handle, info.dwFileAttributes))
            error += L" (ripristino attributi fallito)";
    }
    SetLastError(code);
    return false;
}

bool PreserveTimesAndAttrs(HANDLE source, const std::wstring& tmp, std::wstring& error,
                           bool forceFlush, const std::function<uint32_t(void*)>& flushOverride) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(source, &info)) {
        error = WinFailure(L"Lettura metadati sorgente fallita", GetLastError(), tmp);
        return false;
    }
    HANDLE h = CreateFileW(tmp.c_str(), FILE_WRITE_ATTRIBUTES | FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | (forceFlush ? FILE_SHARE_WRITE : 0), nullptr, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    ScopedHandle guard{h};
    BY_HANDLE_FILE_INFORMATION staged{};
    if (h == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(h, &staged)) {
        error = WinFailure(L"Apertura temporaneo fallita", GetLastError(), tmp);
        return false;
    }
    if ((staged.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
        staged.nNumberOfLinks > 1 || staged.nFileSizeHigh != info.nFileSizeHigh ||
        staged.nFileSizeLow != info.nFileSizeLow) {
        error = L"Verifica temporaneo fallita: " + tmp;
        SetLastError(ERROR_INVALID_DATA);
        return false;
    }
    ScopedHandle writer{INVALID_HANDLE_VALUE};
    if (forceFlush) {
        // CopyFileEx copies READONLY too. Clear it on the checked temporary
        // only, then reopen that same object before restoring attributes.
        if ((staged.dwFileAttributes & FILE_ATTRIBUTE_READONLY) &&
            !SetAttributes(h, staged.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY)) {
            error = WinFailure(L"Temporaneo di sola lettura", GetLastError(), tmp);
            return false;
        }
        writer.handle = ReOpenFile(h, GENERIC_WRITE, FILE_SHARE_READ, FILE_FLAG_OPEN_REPARSE_POINT);
        if (writer.handle == INVALID_HANDLE_VALUE) {
            error = WinFailure(L"Apertura per flush fallita", GetLastError(), tmp);
            return false;
        }
    }
    if (!SetFileTime(h, &info.ftCreationTime, &info.ftLastAccessTime, &info.ftLastWriteTime) ||
        !SetAttributes(h, info.dwFileAttributes & (FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_HIDDEN |
                         FILE_ATTRIBUTE_NOT_CONTENT_INDEXED | FILE_ATTRIBUTE_READONLY |
                         FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_TEMPORARY))) {
        error = WinFailure(L"Scrittura metadati temporaneo fallita", GetLastError(), tmp);
        return false;
    }
    if (forceFlush) {
        const DWORD code = flushOverride ? flushOverride(writer.handle) :
            (FlushFileBuffers(writer.handle) ? ERROR_SUCCESS : GetLastError());
        if (code != ERROR_SUCCESS) {
            error = WinFailure(L"Flush fallito, copia non pubblicata", code, tmp);
            return false;
        }
    }
    return true;
}

} // namespace

LiveKind StatLiveKind(const std::wstring& abs) {
    const std::wstring win = Prefixed(abs);
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(win.c_str(), GetFileExInfoStandard, &data)) {
        const DWORD code = GetLastError();
        // Only true absence converges to Absent; anything else (denied, ...)
        // must fail loudly instead of looking already-gone.
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
            return LiveKind::Absent;
        }
        return LiveKind::Other;
    }
    const bool isDir = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const bool isReparse = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    if (!isReparse) return isDir ? LiveKind::Dir : LiveKind::File;
    // Never mistake an unknown/unsupported reparse for a normal link: the
    // executor preserves UnsupportedReparse instead of acting on it.
    const ReparseKind kind = GetReparseKind(abs, isDir);
    if (kind == ReparseKind::SymlinkFile || kind == ReparseKind::SymlinkDir ||
        kind == ReparseKind::Junction) {
        return isDir ? LiveKind::LinkDir : LiveKind::LinkFile;
    }
    return LiveKind::UnsupportedReparse;
}

bool MatchesEntry(const std::wstring& abs, const SyncEntry& expected) {
    const auto win = Prefixed(abs);
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(win.c_str(), GetFileExInfoStandard, &data)) {
        const DWORD code = GetLastError();
        return !expected.present && (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND);
    }
    const bool dir = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const bool link = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    if (!expected.present || dir != expected.isDir ||
        link != (expected.kind != ReparseKind::None)) return false;
    if (link && GetReparseKind(abs, dir) != expected.kind) return false;
    if (dir && !link) return true;
    const auto& ft = data.ftLastWriteTime;
    const uint64_t time = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    if (expected.mtime && expected.mtime != time) return false;
    const uint64_t size = (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
    return link || size == expected.bytes;
}

namespace {

bool MatchesDigest(const std::wstring& file, const SyncEntry& entry,
                    const std::atomic_bool* cancel,
                    const std::function<void()>& onChunkHashed = {}) {
    if (!entry.digest) return true;
    SyncEntry::Digest actual{};
    return hashing::Sha256File(file, actual, nullptr, cancel, onChunkHashed) ==
               hashing::HashStatus::Ok &&
           actual == *entry.digest;
}

} // namespace

bool CopyFileStaged(const std::wstring& srcRoot, const std::wstring& srcAbs,
                    const std::wstring& dstRoot, const std::wstring& dstAbs,
                    const SyncAction& action, const std::atomic_bool* cancel,
                    std::wstring& error, uint32_t* winError,
                    const std::function<void()>& onStagedChunkHashed, bool forceFlush,
                    const std::function<uint32_t(void*)>& flushOverride) {
    if (winError) *winError = ERROR_SUCCESS;
    const auto fail = [&](DWORD code) {
        if (winError) *winError = code;
        SetLastError(code);
        return false;
    };
    const auto unchanged = [&] {
        return CheckParentChain(srcRoot, srcAbs).empty() &&
               CheckParentChain(dstRoot, dstAbs).empty() &&
               MatchesEntry(srcAbs, action.source) && MatchesEntry(dstAbs, action.destination);
    };
    if (!action.source.present || action.source.kind != ReparseKind::None ||
        action.source.isDir || !unchanged() || WasCancelled(cancel)) {
        error = L"copia interrotta o percorsi modificati: " + dstAbs;
        return fail(WasCancelled(cancel) ? ERROR_REQUEST_ABORTED : ERROR_INVALID_DATA);
    }
    // Hold off writers and renames while copying a regular source.
    const std::wstring src = Prefixed(srcAbs);
    HANDLE reader = CreateFileW(src.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (reader == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        error = WinFailure(L"Apertura sorgente fallita", code, srcAbs);
        return fail(code);
    }
    ScopedHandle guard{reader};
    uint64_t nonce = 0;
    if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&nonce), sizeof nonce,
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        error = L"creazione nome temporaneo fallita";
        return fail(ERROR_GEN_FAILURE);
    }
    const auto temp = dstAbs.substr(0, dstAbs.find_last_of(L'\\') + 1) +
                      L".bvtmp_" + std::to_wstring(nonce);
    const auto tmp = Prefixed(temp);
    const auto dst = Prefixed(dstAbs);
    if (!CopyFileExW(src.c_str(), tmp.c_str(), CopyProgressBridge,
                     const_cast<std::atomic_bool*>(cancel), nullptr, COPY_FILE_FAIL_IF_EXISTS)) {
        const DWORD code = GetLastError();
        error = WinFailure(L"Copia temporanea fallita", code, srcAbs);
        // A collision is not ours to clean up. PROGRESS_CANCEL removes the partial copy.
        return fail(code);
    }
    const auto discard = [&](DWORD code) {
        if (CheckParentChain(dstRoot, temp).empty() && StatLiveKind(temp) == LiveKind::File) {
            SetFileAttributesW(tmp.c_str(), FILE_ATTRIBUTE_NORMAL);
            if (!DeleteFileW(tmp.c_str())) error += L"; temporaneo residuo: " + temp;
        }
        return fail(code);
    };
    if (!PreserveTimesAndAttrs(reader, tmp, error, forceFlush, flushOverride))
        return discard(GetLastError());
    // The full digest (when available) also catches edits with restored mtimes.
    if (!unchanged() || !MatchesDigest(temp, action.source, cancel, onStagedChunkHashed) ||
        !MatchesDigest(dstAbs, action.destination, cancel) || !unchanged() ||
        WasCancelled(cancel)) {
        error = L"copia annullata o file modificato, ripetere il confronto: " + dstAbs;
        return discard(WasCancelled(cancel) ? ERROR_REQUEST_ABORTED : ERROR_INVALID_DATA);
    }

    if (action.destination.present && action.destination.kind == ReparseKind::None) {
        if (!PublishReplacement(tmp, dst, dstAbs, action.destination, error))
            return discard(GetLastError());
    } else {
        if (action.destination.present &&
            !DeletePlannedLeaf(dstRoot, dstAbs, action.destination, error))
            return discard(ERROR_ACCESS_DENIED);
        // No REPLACE_EXISTING: a new arrival must survive the rename race.
        if (!MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_WRITE_THROUGH)) {
            const DWORD code = GetLastError();
            error = WinFailure(L"Rinomina fallita", code, dstAbs);
            return discard(code);
        }
    }
    error.clear();
    SetLastError(ERROR_SUCCESS);
    return true;
}

bool CreateDirAll(const std::wstring& root, const std::wstring& dirAbs,
                  std::wstring& error, uint32_t* winError) {
    if (winError) *winError = 0;
    const std::wstring chainWhy = CheckParentChain(root, dirAbs);
    if (!chainWhy.empty()) {
        error = L"cartella non raggiungibile in sicurezza: " + chainWhy;
        return false;
    }
    const std::wstring nRoot = pathutil::NormalizeRoot(root);
    // Walk down component by component so every created level is contained.
    std::wstring cur = nRoot;
    std::wstring rest = dirAbs.size() > nRoot.size() ? dirAbs.substr(nRoot.size()) : std::wstring();
    while (!rest.empty() && (rest[0] == L'\\' || rest[0] == L'/')) rest.erase(0, 1);
    size_t i = 0;
    while (i < rest.size()) {
        size_t j = i;
        while (j < rest.size() && rest[j] != L'\\' && rest[j] != L'/') ++j;
        cur += L"\\" + rest.substr(i, j - i);
        if (!CreateDirectoryW(Prefixed(cur).c_str(), nullptr)) {
            const DWORD code = GetLastError();
            if (code != ERROR_ALREADY_EXISTS) {
                if (winError) *winError = code;
                error = WinFailure(L"Creazione cartella fallita", code, cur);
                return false;
            }
        }
        // Whatever is in the way must be a PLAIN directory: a file is
        // unrecoverable here, and a reparse point would divert everything
        // created below it outside the root (re-checked per level, not just
        // once up front, so a concurrently created link is also caught).
        const DWORD attrs = GetFileAttributesW(Prefixed(cur).c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) {
            error = L"cartella illeggibile dopo la creazione: " + cur;
            return false;
        }
        if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            error = L"un file blocca la creazione della cartella: " + cur;
            return false;
        }
        if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
            error = L"un reparse point blocca la creazione della cartella (non seguito): " +
                    cur;
            return false;
        }
        i = j + 1;
    }
    error.clear();
    return true;
}

bool DeletePlannedLeaf(const std::wstring& root, const std::wstring& abs,
                       const SyncEntry& expected, std::wstring& error) {
    const auto why = CheckParentChain(root, abs);
    if (!why.empty()) {
        error = why;
        return false;
    }
    const auto win = Prefixed(abs);
    const DWORD attrs = GetFileAttributesW(win.c_str());
    const bool readOnly = attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY);
    const DWORD access = DELETE | FILE_READ_ATTRIBUTES | (readOnly ? FILE_WRITE_ATTRIBUTES : 0);
    HANDLE h = CreateFileW(win.c_str(), access, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        error = WinFailure(L"Apertura per eliminazione fallita", code, abs);
        return false;
    }
    ScopedHandle guard{h};
    // Deny writes and renames while checking. The disposition operates on
    // this same handle, never on a second lookup of the name.
    BY_HANDLE_FILE_INFORMATION info{};
    if (!expected.present || (expected.isDir && expected.kind == ReparseKind::None) ||
        !GetFileInformationByHandle(h, &info) || !MatchesEntry(abs, expected)) {
        error = L"elemento modificato, eliminazione rifiutata: " + abs;
        return false;
    }
    if (readOnly) {
        // Attributes are shared by all names of a hard-linked file.
        if (info.nNumberOfLinks > 1 ||
            !SetAttributes(h, info.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY)) {
            error = L"elemento di sola lettura preservato: " + abs;
            return false;
        }
    }
    FILE_DISPOSITION_INFO disposition{TRUE};
    if (!SetFileInformationByHandle(h, FileDispositionInfo, &disposition, sizeof disposition)) {
        const DWORD code = GetLastError();
        error = WinFailure(L"Eliminazione fallita", code, abs);
        if (readOnly && !SetAttributes(h, info.dwFileAttributes))
            error += L" (ripristino attributi fallito)";
        return false;
    }
    error.clear();
    return true;
}

DeleteDirOutcome DeleteDirGuarded(const std::wstring& root, const std::wstring& dirAbs,
                                  const std::atomic_bool* cancel) {
    DeleteDirOutcome out;
    const auto abortCancel = [&]() {
        out.cancelled = true;
        out.message = L"cancellazione interrotta: " + dirAbs;
    };
    const std::wstring chainWhy = CheckParentChain(root, dirAbs);
    if (!chainWhy.empty()) {
        out.message = L"cartella non raggiungibile in sicurezza: " + chainWhy;
        return out;
    }
    const std::wstring nRoot = pathutil::NormalizeRoot(root);
    const std::wstring baseRel =
        dirAbs.size() > nRoot.size() ? dirAbs.substr(nRoot.size() + 1) : std::wstring();
    if (baseRel.empty()) {
        out.message = L"rifiuto: la radice non si elimina.";
        return out; // never delete the root itself
    }
    const std::wstring win = Prefixed(dirAbs);
    {
        WIN32_FILE_ATTRIBUTE_DATA data{};
        if (!GetFileAttributesExW(win.c_str(), GetFileExInfoStandard, &data)) {
            const DWORD code = GetLastError();
            if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
                out.ok = true; // already gone
                return out;
            }
            out.message = WinFailure(L"Lettura cartella fallita", code, dirAbs);
            return out;
        }
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            out.message = L"non e piu una cartella: " + dirAbs;
            return out;
        }
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
            out.message = L"e diventata un link (non seguita): " + dirAbs;
            return out;
        }
    }
    if (WasCancelled(cancel)) {
        abortCancel();
        return out;
    }
    // RemoveDirectoryW tests emptiness in the actual operation. Even if an
    // old filename reappears it cannot be deleted by an ancestor action.
    if (!RemoveDirectoryW(win.c_str())) {
        const DWORD code = GetLastError();
        if (code != ERROR_FILE_NOT_FOUND && code != ERROR_PATH_NOT_FOUND) {
            out.skipped = (code == ERROR_DIR_NOT_EMPTY);
            out.message = WinFailure(L"Cartella preservata", code, dirAbs);
            return out;
        }
    }
    out.ok = true;
    return out;
}

} // namespace sync
} // namespace bv
