#pragma once

#include <string>

#include "Sync/SyncPlan.h"

namespace bv {
namespace sync {

// Empty for non-destructive single-row operations.
std::wstring SingleActionWarning(const SyncPlan& plan);

// Confirm-dialog text for a sync plan: heading, per-kind counts, skipped
// lines and the final proceed prompt. M3: for B->A plans (sourceIsA == false)
// with pending deletes, an extra "ATTENZIONE" line warns how many elements
// will be removed on the A side; A->B plans and "Sincronizza tutto" are
// unchanged. Pure text builder: no filesystem access.
std::wstring SyncConfirmText(const SyncPlan& plan, const std::wstring& heading);

} // namespace sync
} // namespace bv
