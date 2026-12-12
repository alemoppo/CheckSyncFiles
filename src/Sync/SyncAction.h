#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "Filesystem/ReparsePoint.h"

namespace bv {
namespace sync {

// One executable filesystem step. `sourceRoot`/`destRoot` live on the plan
// (global A->B or swapped for manual B->A). Paths are root-relative.
// NOTE: File/Delete/Copy/Replace prefixes (not bare CopyFile/DeleteFile):
// windows.h function-like macros rewrite those tokens even after "::".
enum class SyncOp {
    FileCopy,    // new file src -> dst (dest must not exist)
    FileReplace, // file src -> dst, staged in the destination directory
    FileDelete,  // delete the verified file at dst
    DirCreate,   // create a directory at dst
    DirDelete,   // only remove an empty directory
    LinkCreate,  // create a link at dst from the live src target (rebased)
    LinkReplace, // LinkDelete + LinkCreate at dst
    LinkDelete,  // delete a link at dst itself, never its target
};

// Preconditions captured at comparison time, never sampled at confirmation.
struct SyncEntry {
    bool present = false;
    bool isDir = false;
    ReparseKind kind = ReparseKind::None;
    uint64_t bytes = 0;
    uint64_t mtime = 0;
    using Digest = std::array<uint8_t, 32>;
    std::shared_ptr<const Digest> digest; // only for full content mismatches

    SyncEntry() = default; // expected absent
    SyncEntry(bool dir, ReparseKind tag, uint64_t size, uint64_t time)
        : present(true), isDir(dir), kind(tag), bytes(size), mtime(time) {}
};

struct SyncAction {
    SyncOp op = SyncOp::FileCopy;
    std::wstring relativePath;
    SyncEntry source;
    SyncEntry destination;
};

// Short Italian label for summary/confirm/progress UI ("Copia file: a\b").
std::string DescribeAction(const SyncAction& a);

} // namespace sync
} // namespace bv
