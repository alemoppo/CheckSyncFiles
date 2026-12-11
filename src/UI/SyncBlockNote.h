#pragma once

#include <string>

namespace bv::ui {

// M6/M9: group-sync availability. None = usable; otherwise the reason (Busy:
// a scan/verify/sync is running; Offline: results come from a snapshot;
// NoResults: no completed live comparison). The buttons render disabled
// unless None; clicking one still shows the matching note (the blocker is
// reported, not hidden). Pure UI logic, unit-tested without SDL.
enum class SyncBlock { None, Busy, Offline, NoResults };

// Pure classification of the group-sync blocker, in this precedence order:
// Busy > Offline > NoResults > None. Busy comes first so that while a scan,
// verify or sync is running a click is inert (the OnMouseDown gate skips
// Busy) and never surfaces a stale Offline/NoResults note.
SyncBlock ClassifyGroupSync(bool offline, bool running, bool verifyRunning,
                            bool syncRunning, bool resultsReady, bool sourceOk,
                            bool destOk, bool rootsPresent);

// Note shown when a group-sync action is blocked; empty for SyncBlock::None.
// The strings are the pre-M6 ones; only the precedence above changed in M13.
std::wstring SyncBlockNote(SyncBlock block);

} // namespace bv::ui
