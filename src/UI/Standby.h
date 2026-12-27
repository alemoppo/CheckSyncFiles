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
        const auto& stats = results.stats;
        return !st.syncRunning && !st.verifyRunning && !st.cancelled &&
               st.sourceOk && st.destinationOk && results.enumerationComplete &&
               !st.checkpointAborted && st.checkpointWarning.empty() &&
               !st.hashingErrors && !stats.readErrors && !stats.accessDenied &&
               !stats.changedDuringScan;
    }

    bool finishSync(const sync::SyncReport& report) {
        if (pending_ != Pending::Sync) return false;
        clearPending();
        return report.doneCount > 0 && !report.failedCount &&
               !report.cancelled && !report.diskFullAbort;
    }
};

} // namespace bv::ui
