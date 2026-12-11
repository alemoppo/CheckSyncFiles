#include "UI/SyncBlockNote.h"

namespace bv::ui {

SyncBlock ClassifyGroupSync(bool offline, bool running, bool verifyRunning,
                            bool syncRunning, bool resultsReady, bool sourceOk,
                            bool destOk, bool rootsPresent) {
    if (running || verifyRunning || syncRunning) return SyncBlock::Busy;
    if (offline) return SyncBlock::Offline;
    if (!resultsReady || !sourceOk || !destOk || !rootsPresent) {
        return SyncBlock::NoResults;
    }
    return SyncBlock::None;
}

std::wstring SyncBlockNote(SyncBlock block) {
    switch (block) {
        case SyncBlock::Offline:
            return L"Sincronizzazione non disponibile: i risultati vengono da uno "
                   L"snapshot (lato A non live).";
        case SyncBlock::Busy:
            return L"Attendi il termine dell'operazione in corso.";
        case SyncBlock::NoResults:
            return L"Serve un confronto completato tra cartelle live.";
        case SyncBlock::None:
            break;
    }
    return std::wstring();
}

} // namespace bv::ui
