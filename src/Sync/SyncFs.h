#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

#include "Sync/SyncAction.h"

namespace bv {
namespace sync {

// Shared filesystem primitives used by the executor (single actions and full
// plans go through the same code; only plan construction differs).
// Every function validates containment of its outputs via ResolveWithinRoot
// and never follows a link/junction/reparse point. Italian error texts.

// Validate the observed leaf without following reparse points. Caller checks
// the parent chain first. Directories can change mtime as children are synced.
bool MatchesEntry(const std::wstring& abs, const SyncEntry& expected);

// Stage in the same directory, then recheck the plan before publishing.
bool CopyFileStaged(const std::wstring& srcRoot, const std::wstring& srcAbs,
                    const std::wstring& dstRoot, const std::wstring& dstAbs,
                    const SyncAction& action, const std::atomic_bool* cancel,
                    std::wstring& error, uint32_t* winError = nullptr,
                    const std::function<void()>& onStagedChunkHashed = {},
                    bool forceFlush = true,
                    const std::function<uint32_t(void*)>& flushOverride = {});

// Creates every missing component of dirAbs (absent segments ok, file or
// reparse point in the way = error). Every created level is verified
// link-free, so a junction can never divert the creation outside `root`.
bool CreateDirAll(const std::wstring& root, const std::wstring& dirAbs,
                  std::wstring& error, uint32_t* winError = nullptr);

// Open the file/link itself and delete only the verified object.
bool DeletePlannedLeaf(const std::wstring& root, const std::wstring& abs,
                       const SyncEntry& expected, std::wstring& error);

// Every child has its own action. Never retry a failed child via its parent.
struct DeleteDirOutcome {
    bool ok = false;
    bool skipped = false;   // unexpected content: dir left (partially) in place
    bool cancelled = false; // user cancel: stopped early, partial state kept
    std::wstring message;
};
DeleteDirOutcome DeleteDirGuarded(const std::wstring& root, const std::wstring& dirAbs,
                                  const std::atomic_bool* cancel = nullptr);

// Live kind of a path: checked against the plan before mutation.
// Supported links resolve to LinkFile/LinkDir; anything else reparse-shaped
// (unknown tag, unreadable, unsupported) is UnsupportedReparse and must never
// be mistaken for a normal link: the executor preserves instead of acting.
enum class LiveKind { Absent, File, Dir, LinkFile, LinkDir, UnsupportedReparse, Other };
LiveKind StatLiveKind(const std::wstring& abs);

} // namespace sync
} // namespace bv
