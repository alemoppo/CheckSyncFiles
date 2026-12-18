#include "AtomicOutput.h"
#include "PathUtil.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>

namespace bv {

AtomicOutput::AtomicOutput(const std::wstring& path) : stream(this) {
    const DWORD cap = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (cap) {
        std::wstring full(cap, L'\0');
        const DWORD n = GetFullPathNameW(path.c_str(), cap, full.data(), nullptr);
        if (n && n < cap) {
            full.resize(n);
            target_ = pathutil::AddLongPathPrefix(full);
        }
    }
    const auto slash = target_.find_last_of(L'\\');
    ULONGLONG id;
    if (slash != std::wstring::npos && slash + 1 < target_.size() &&
        BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&id), sizeof id,
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0) {
        temp_ = target_.substr(0, slash + 1) + L".bv-" + std::to_wstring(id) + L".tmp";
        HANDLE h = CreateFileW(temp_.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            handle_ = h;
            setp(buffer_, buffer_ + sizeof buffer_);
            return;
        }
        temp_.clear(); // never remove a file we didn't create
    }
    stream.setstate(std::ios::badbit);
}

AtomicOutput::~AtomicOutput() {
    if (handle_) CloseHandle(handle_);
    if (!temp_.empty()) DeleteFileW(temp_.c_str());
}

int AtomicOutput::sync() {
    if (!handle_) return -1;
    const auto size = static_cast<DWORD>(pptr() - pbase());
    DWORD written = 0;
    if (size && (!WriteFile(handle_, buffer_, size, &written, nullptr) || written != size))
        return -1;
    setp(buffer_, buffer_ + sizeof buffer_);
    return 0;
}

AtomicOutput::int_type AtomicOutput::overflow(int_type ch) {
    if (sync() != 0) return traits_type::eof();
    if (!traits_type::eq_int_type(ch, traits_type::eof())) {
        *pptr() = traits_type::to_char_type(ch);
        pbump(1);
    }
    return traits_type::not_eof(ch);
}

bool AtomicOutput::commit(std::wstring& error) {
    if (!handle_ || !stream.flush() || !FlushFileBuffers(handle_)) {
        error = L"Scrittura su disco non confermata: " + target_;
        return false;
    }
    const BOOL closed = CloseHandle(handle_);
    handle_ = nullptr;
    if (!closed || !MoveFileExW(temp_.c_str(), target_.c_str(),
                                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const auto code = GetLastError();
        error = L"Salvataggio fallito (Windows " + std::to_wstring(code) + L"): " + target_;
        return false;
    }
    temp_.clear();
    error.clear();
    return true;
}

} // namespace bv
