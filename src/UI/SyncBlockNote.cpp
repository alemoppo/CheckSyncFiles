#include "UI/SyncBlockNote.h"

namespace bv::ui {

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
