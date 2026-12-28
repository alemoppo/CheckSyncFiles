#pragma once

#include "ScanOrchestrator.h"

namespace bv::ui {

// The checkbox persists. A sleep request belongs to one operation only.
class Standby {
    enum class Pending { None, Scan, Sync };
    Pending pending_ = Pending::None;
    bool enabled_ = false;

public:
    bool enabled() const { return enabled_; }
    void startScan() { pending_ = enabled_ ? Pending::Scan : Pending::None; }
    void startSync() { pending_ = enabled_ ? Pending::Sync : Pending::None; }
    void clearPending() { pending_ = Pending::None; }

    void toggle(const ScanOrchestrator::UiSnapshot& st) {
        enabled_ = !enabled_;
        if (st.syncRunning) startSync();
        else if (st.running) startScan();
        else clearPending(); // even if an old completion is waiting for the UI
    }

    bool finishScan(const ScanOrchestrator::UiSnapshot& st, const ResultSet& results) {
        if (pending_ != Pending::Scan || st.running || !st.resultsReady) return false;
        clearPending();
        if (st.syncRunning || st.verifyRunning || st.cancelled || st.checkpointAborted)
            return false;
        // A finished capture may request sleep even if enumeration, hashing
        // or publishing failed. This never changes the reported scan outcome.
        return st.snapshotCapture || (st.sourceOk && st.destinationOk &&
               (results.enumerationComplete || results.listingGaps > 0));
    }

    bool finishSync(const sync::SyncReport& report) {
        if (pending_ != Pending::Sync) return false;
        clearPending();
        return !report.cancelled && !report.rootsRejected &&
               (report.doneCount || report.failedCount || report.diskFullAbort);
    }
};

} // namespace bv::ui
