#pragma once

#include <string>

namespace bv::ui {

// M6/M9: group-sync availability. None = usable; otherwise the reason (Busy:
// a scan/verify/sync is running; Offline: results come from a snapshot;
// NoResults: no completed live comparison). The buttons render disabled
// unless None; clicking one still shows the matching note (the blocker is
// reported, not hidden). Pure UI logic, unit-tested without SDL.
enum class SyncBlock { None, Busy, Offline, NoResults };

// Note shown when a group-sync action is blocked; empty for SyncBlock::None.
// The strings and their order (Offline > Busy > NoResults via GroupSyncBlock)
// are the pre-M6 ones.
std::wstring SyncBlockNote(SyncBlock block);

} // namespace bv::ui
