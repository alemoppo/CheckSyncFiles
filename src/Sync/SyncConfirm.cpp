#include "Sync/SyncConfirm.h"

#include "Filesystem/PathUtil.h"

namespace bv {
namespace sync {

std::wstring SingleActionWarning(const SyncPlan& plan) {
    if (plan.actions.empty()) return {};
    const auto& a = plan.actions.front();
    const bool remove = plan.actions.size() == 1 && (a.op == SyncOp::FileDelete ||
                        a.op == SyncOp::LinkDelete || a.op == SyncOp::DirDelete);
    if (!remove && !a.destination.present && a.op != SyncOp::FileReplace &&
        a.op != SyncOp::LinkReplace) return {};
    std::wstring text = remove ? L"Eliminare definitivamente da " : L"Sostituire in ";
    text += plan.sourceIsA ? L"B" : L"A";
    text += L"?\n" + pathutil::MakeAbsolute(plan.destRoot, a.relativePath);
    if (!remove)
        text += L"\n\nCon:\n" + pathutil::MakeAbsolute(plan.sourceRoot, a.relativePath);
    if (a.op == SyncOp::DirDelete) text += L"\n\nLa cartella sarà eliminata solo se vuota.";
    if (a.op == SyncOp::LinkDelete) text += L"\n\nVerrà eliminato solo il link.";
    return text + L"\n\nL'operazione non si può annullare. Il Cestino non verrà usato.";
}

std::wstring SyncConfirmText(const SyncPlan& plan, const std::wstring& heading) {
    const auto& s = plan.summary;
    std::wstring t = heading + L"\n\n";
    t += L"Sorgente: " + plan.sourceRoot + L"\nDestinazione: " + plan.destRoot + L"\n\n";
    t += L"File da copiare: " + std::to_wstring(s.copyFiles) + L"\n";
    t += L"File da sostituire: " + std::to_wstring(s.replaceFiles) + L"\n";
    t += L"File da eliminare: " + std::to_wstring(s.deleteFiles) + L"\n";
    t += L"Cartelle da creare: " + std::to_wstring(s.createDirs) + L"\n";
    t += L"Cartelle da eliminare: " + std::to_wstring(s.deleteDirs) + L"\n";
    t += L"Link da creare: " + std::to_wstring(s.createLinks) +
         L"   da sostituire: " + std::to_wstring(s.replaceLinks) +
         L"   da eliminare: " + std::to_wstring(s.deleteLinks) + L"\n";
    // M3: B->A plans delete on the A side (the live source of a normal A->B
    // run is never touched); warn explicitly how many elements go away there.
    // A->B plans and "Sincronizza tutto" keep the identical text as before.
    const size_t totalDeletes = s.deleteFiles + s.deleteDirs + s.deleteLinks;
    if (!plan.removedLeaves.empty()) {
        t += L"Cambi di tipo con eliminazione in ";
        t += plan.sourceIsA ? L"B:" : L"A:";
        for (size_t i = 0; i < plan.removedLeaves.size() && i < 8; ++i)
            t += L"\n- " + pathutil::MakeAbsolute(plan.destRoot, plan.removedLeaves[i]);
        if (plan.removedLeaves.size() > 8) t += L"\n- ...";
        t += L"\n";
    }
    if (!plan.sourceIsA && totalDeletes > 0) {
        if (totalDeletes == 1) {
            t += L"ATTENZIONE: 1 elemento verrà eliminato in A.\n";
        } else {
            t += L"ATTENZIONE: " + std::to_wstring(totalDeletes) +
                 L" elementi verranno eliminati in A.\n";
        }
    }
    t += L"Bytes stimati in ingresso: " + std::to_wstring(s.bytesToCopy) + L"\n";
    if (!plan.skipped.empty()) {
        t += L"\nNon sincronizzabili (" + std::to_wstring(plan.skipped.size()) + L"):";
        for (size_t i = 0; i < plan.skipped.size() && i < 8; ++i) {
            t += L"\n- " + pathutil::FromUtf8(plan.skipped[i]);
        }
        if (plan.skipped.size() > 8) t += L"\n- ...";
    }
    t += L"\n\nProcedere? Eliminazioni e sostituzioni non si possono annullare.";
    return t;
}

} // namespace sync
} // namespace bv
