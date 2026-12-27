// BackupVerifier CLI - Phase 1 (extended in Phase 5).
//
// Usage:
//   bv_cli --source <path> --dest <path> [--mode presence|size]
//          [--case-sensitive] [--enum auto|win32|mft] [--list-problems [--limit N]]
//          [--verify-percent <1-100>] [--verify-pattern edges|center|random] [--help]
//   bv_cli --source <path> --snapshot-out <file> [--mode content]    (snapshot only)
//   bv_cli --compare <snapshot> --dest <path> [--mode content]       (offline compare)

#include <algorithm>
#include <cwchar>
#include <iostream>
#include <string>

#include "ScanController.h"
#include "KeepAwake.h"
#include "Filesystem/PathUtil.h"
#include "Profiling/HashProfile.h"
#include "Session/SessionStore.h"
#include "Util/StrictNumbers.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>

namespace {

const wchar_t* kUsage =
    L"BackupVerifier CLI\n"
    L"\n"
    L"Uso:\n"
    L"  bv_cli --source <percorso> --dest <percorso> [opzioni]\n"
    L"  bv_cli --source <percorso> --snapshot-out <file> [opzioni]   (solo snapshot)\n"
    L"  bv_cli --compare <snapshot> --dest <percorso> [opzioni]      (confronto offline)\n"
    L"\n"
    L"Opzioni:\n"
    L"  --mode <presence|size|content>   modalita di confronto (default: presence)\n"
  L"  --verify-percent <1-100>      in modalita content, legge solo questa percentuale\n"
  L"                               di ogni file (default: 100 = contenuto completo)\n"
  L"  --verify-pattern <p>          campionamento parziale: edges|center|random\n"
  L"                               (default: edges; ignorato con percent 100)\n"
    L"  --threads <N>                    thread per la verifica contenuti (default: auto)\n"
    L"  --enum <auto|win32|mft>          backend di enumerazione (default: auto)\n"
    L"  --case-sensitive         confronto percorsi case-sensitive (default: insensibile)\n"
    L"  --list-problems          stampa le voci non identiche\n"
    L"  --limit <N>              numero massimo di voci stampate (default: 100)\n"
    L"  --progress               mostra l'avanzamento (fase, conteggi)\n"
    L"  Usare uscite distinte fuori dalle cartelle confrontate, anche per cache e sessioni.\n"
    L"  --export <file>          esporta i problemi in CSV o JSON (estensione .json => JSON)\n"
    L"  --export-format <csv|json>  formato di esportazione esplicito\n"
    L"  --snapshot-out <file>    salva l'indice della sorgente (con hash in modalita content)\n"
    L"  --compare <snapshot>     confronta --dest contro uno snapshot (niente --source)\n"
    L"  --session-out <base>     salva una sessione ripristinabile (<base>.bvss + <base>.bvj)\n"
    L"  --resume <base>          riprende una sessione: riusa le righe invariate, riverifica il resto\n"
    L"  --checkpoint-rows <N>    checkpoint ogni N righe (richiede --session-out)\n"
    L"  --checkpoint-secs <N>    checkpoint ogni N secondi (richiede --session-out)\n"
    L"  --hash-cache <file>      riusa le impronte SHA-256 non scaricate (percorso+dim+data)\n"
    L"  --profile-hash           raccoglie e stampa le statistiche del profilo hash\n"
    L"  --profile-hash-jobs      come sopra e in piu' una riga per ogni file hashato\n"
    L"  -h, --help               mostra questo aiuto\n";

struct Args {
    std::wstring source;
    std::wstring dest;
    bv::ScanMode mode = bv::ScanMode::Presence;
    bool caseSensitive = false;
    bool listProblems = false;
    size_t limit = 100;
    unsigned int threads = 0; // 0 = auto
    bv::EnumeratorBackend backend = bv::EnumeratorBackend::Auto;
    int verifyPercent = 100;
    bv::PartialPattern verifyPattern = bv::PartialPattern::Edges;
    bool progress = false;
    bool help = false;
    std::wstring exportPath;
    bv::exporting::ExportFormat exportFormat = bv::exporting::ExportFormat::Auto;
    std::wstring snapshotOut;
    std::wstring compareFrom;
    std::wstring sessionOut;
    std::wstring resumeFrom;
    uint64_t checkpointRows = 0;
    uint64_t checkpointSecs = 0;
    std::wstring hashCacheFile;
    bool profileHash = false;
    bool profileHashJobs = false;
};

bool ParseArgs(int argc, wchar_t** argv, Args& out) {
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--source" && i + 1 < argc) {
            out.source = argv[++i];
        } else if (a == L"--dest" && i + 1 < argc) {
            out.dest = argv[++i];
        } else if (a == L"--mode" && i + 1 < argc) {
            const std::wstring m = argv[++i];
            if (m == L"presence") out.mode = bv::ScanMode::Presence;
            else if (m == L"size") out.mode = bv::ScanMode::Size;
            else if (m == L"content") { out.mode = bv::ScanMode::Content; }
            else { std::wcerr << L"Modalita sconosciuta: " << m << L"\n"; return false; }
        } else if (a == L"--threads" && i + 1 < argc) {
            const std::wstring v = argv[++i];
            if (!bv::util::ParseThreadCount(v, out.threads)) {
                std::wcerr << L"Valore non valido per --threads (atteso 0-"
                           << bv::util::kMaxThreads << L"): " << v << L"\n";
                return false;
            }
        } else if (a == L"--enum" && i + 1 < argc) {
            const std::wstring b = argv[++i];
            if (b == L"auto") out.backend = bv::EnumeratorBackend::Auto;
            else if (b == L"win32") out.backend = bv::EnumeratorBackend::Win32;
            else if (b == L"mft") out.backend = bv::EnumeratorBackend::Mft;
            else { std::wcerr << L"Backend sconosciuto: " << b << L"\n"; return false; }
        } else if (a == L"--verify-percent" && i + 1 < argc) {
            const std::wstring v = argv[++i];
            uint64_t parsed = 0;
            if (!bv::util::ParseUInt64(v, parsed) || parsed < 1 || parsed > 100) {
                std::wcerr << L"Valore non valido per --verify-percent (atteso 1-100; "
                              L"per sola dimensione usare --mode size): " << v << L"\n";
                return false;
            }
            out.verifyPercent = static_cast<int>(parsed);
        } else if (a == L"--verify-pattern" && i + 1 < argc) {
            const std::wstring p = argv[++i];
            if (p == L"edges") out.verifyPattern = bv::PartialPattern::Edges;
            else if (p == L"center") out.verifyPattern = bv::PartialPattern::Center;
            else if (p == L"random") out.verifyPattern = bv::PartialPattern::Random;
            else {
                std::wcerr << L"Pattern sconosciuto: " << p << L" (attesi edges|center|random)\n";
                return false;
            }
        } else if (a == L"--case-sensitive") {
            out.caseSensitive = true;
        } else if (a == L"--list-problems") {
            out.listProblems = true;
        } else if (a == L"--progress") {
            out.progress = true;
        } else if (a == L"--limit" && i + 1 < argc) {
            const std::wstring v = argv[++i];
            uint64_t parsed = 0;
            if (!bv::util::ParseUInt64(v, parsed)) {
                std::wcerr << L"Valore non valido per --limit: " << v << L"\n";
                return false;
            }
            out.limit = static_cast<size_t>(parsed);
        } else if (a == L"--export" && i + 1 < argc) {
            out.exportPath = argv[++i];
        } else if (a == L"--export-format" && i + 1 < argc) {
            const std::wstring f = argv[++i];
            if (f == L"csv") out.exportFormat = bv::exporting::ExportFormat::Csv;
            else if (f == L"json") out.exportFormat = bv::exporting::ExportFormat::Json;
            else { std::wcerr << L"Formato export sconosciuto: " << f << L"\n"; return false; }
        } else if (a == L"--snapshot-out" && i + 1 < argc) {
            out.snapshotOut = argv[++i];
        } else if (a == L"--compare" && i + 1 < argc) {
            out.compareFrom = argv[++i];
        } else if (a == L"--session-out" && i + 1 < argc) {
            out.sessionOut = argv[++i];
        } else if (a == L"--resume" && i + 1 < argc) {
            out.resumeFrom = argv[++i];
        } else if (a == L"--checkpoint-rows" && i + 1 < argc) {
            const std::wstring v = argv[++i];
            if (!bv::util::ParseUInt64(v, out.checkpointRows)) {
                std::wcerr << L"Valore non valido per --checkpoint-rows: " << v << L"\n";
                return false;
            }
        } else if (a == L"--checkpoint-secs" && i + 1 < argc) {
            const std::wstring v = argv[++i];
            if (!bv::util::ParseUInt64(v, out.checkpointSecs)) {
                std::wcerr << L"Valore non valido per --checkpoint-secs: " << v << L"\n";
                return false;
            }
        } else if (a == L"--hash-cache" && i + 1 < argc) {
            out.hashCacheFile = argv[++i];
        } else if (a == L"--profile-hash") {
            out.profileHash = true;
        } else if (a == L"--profile-hash-jobs") {
            out.profileHash = true;
            out.profileHashJobs = true;
        } else if (a == L"-h" || a == L"--help") {
            out.help = true;
        } else {
            std::wcerr << L"Argomento sconosciuto: " << a << L"\n";
            return false;
        }
    }
    if (out.help) return true;

    if (!out.resumeFrom.empty()) {
        // Missing roots are filled from the session header (explicit flags win;
        // with --compare the source stays empty by design: it comes from the
        // snapshot). Header-only peek: no journal replay for argument parsing.
        const std::wstring resumeBase = bv::session::StripSessionSuffix(out.resumeFrom);
        bv::session::ScanSession sess;
        const bv::session::LoadOutcome loaded =
            bv::session::PeekSessionHeader(resumeBase, sess);
        if (!loaded.ok) {
            std::wcerr << L"Errore: sessione non valida ("
                       << bv::pathutil::FromUtf8(loaded.detail) << L").\n\n";
            return false;
        }
        if (out.source.empty() && out.compareFrom.empty() && !sess.sourceA.empty())
            out.source = sess.sourceA;
        if (out.dest.empty() && !sess.sourceB.empty()) out.dest = sess.sourceB;
        out.resumeFrom = resumeBase;
        // Offline resume (--compare): source from the snapshot, like --compare.
        if (!out.compareFrom.empty()) {
            if (!out.source.empty()) {
                std::wcerr << L"Errore: con --compare non si usa --source.\n\n";
                return false;
            }
            if (out.dest.empty()) {
                std::wcerr << L"Errore: --resume con --compare richiede --dest.\n\n";
                return false;
            }
        } else if (out.source.empty() || out.dest.empty()) {
            std::wcerr << L"Errore: --resume richiede --source e --dest.\n\n";
            return false;
        }
    }
    if ((out.checkpointRows > 0 || out.checkpointSecs > 0) && out.sessionOut.empty()) {
        std::wcerr << L"Errore: --checkpoint-rows/--checkpoint-secs richiedono --session-out.\n\n";
        return false;
    }
    if (!out.compareFrom.empty()) {
        if (!out.source.empty()) {
            std::wcerr << L"Errore: con --compare non si usa --source (la sorgente e lo snapshot).\n\n";
            return false;
        }
        if (out.dest.empty()) {
            std::wcerr << L"Errore: --compare richiede --dest.\n\n";
            return false;
        }
    } else if (!out.snapshotOut.empty()) {
        if (out.source.empty()) {
            std::wcerr << L"Errore: --snapshot-out richiede --source.\n\n";
            return false;
        }
    } else if (out.source.empty() || out.dest.empty()) {
        std::wcerr << L"Errore: --source e --dest sono obbligatori.\n\n";
        return false;
    }
    return true;
}

std::wstring Group(uint64_t v) {
    std::wstring s = std::to_wstring(v);
    std::wstring out;
    int count = 0;
    for (auto it = s.rbegin(); it != s.rend(); ++it) {
        if (count == 3) {
            out.push_back(L'.');
            count = 0;
        }
        out.push_back(*it);
        ++count;
    }
    std::reverse(out.begin(), out.end());
    return out;
}

std::wstring HumanBytes(uint64_t bytes) {
    const wchar_t* units[] = {L"B", L"KB", L"MB", L"GB", L"TB", L"PB"};
    double v = static_cast<double>(bytes);
    int u = 0;
    while (v >= 1024.0 && u < 5) {
        v /= 1024.0;
        ++u;
    }
    std::wstring s = (u == 0) ? std::to_wstring(bytes) : std::to_wstring(static_cast<long long>(v * 10) / 10.0);
    // keep two meaningful decimals for the non-B units
    if (u > 0) {
        wchar_t buf[64];
        swprintf(buf, 64, L"%.2f", v);
        s = buf;
    }
    return s + L" " + units[u];
}

std::wstring FormatTime(double seconds) {
    const long long total = static_cast<long long>(seconds + 0.5);
    const long long h = total / 3600, m = (total % 3600) / 60, s = total % 60;
    wchar_t buf[32];
    swprintf(buf, 32, L"%02lld:%02lld:%02lld", h, m, s);
    return buf;
}

// Bytes / seconds as a human rate string.
std::wstring FormatRate(uint64_t bytes, double seconds) {
    if (seconds <= 0.0) return L"n/d";
    double v = static_cast<double>(bytes) / seconds;
    const wchar_t* units[] = {L"B/s", L"KB/s", L"MB/s", L"GB/s", L"TB/s"};
    int u = 0;
    while (v >= 1024.0 && u < 4) {
        v /= 1024.0;
        ++u;
    }
    wchar_t buf[64];
    swprintf(buf, 64, L"%.2f %ls", v, units[u]);
    return buf;
}

// Seconds as a fixed-width wall-clock string with millisecond resolution.
std::wstring FmtSec(double seconds) {
    const int sec = static_cast<int>(seconds);
    const int h = sec / 3600, m = (sec % 3600) / 60, s = sec % 60;
    const int ms = static_cast<int>((seconds - sec) * 1000.0 + 0.5);
    if (h > 0) {
        wchar_t buf[64];
        swprintf(buf, 64, L"%02d:%02d:%02d.%03d", h, m, s, ms);
        return buf;
    }
    wchar_t buf[32];
    swprintf(buf, 32, L"%02d.%03d s", s, ms);
    return buf;
}

// One slowest-directories column (skipped when empty). List and hash times
// are never summed: they are costs of different phases.
void PrintDirColumn(const wchar_t* title,
                    const std::vector<bv::profiling::DirEntry>& entries) {
    if (entries.empty()) return;
    std::wcout << title << L"\n";
    for (const bv::profiling::DirEntry& e : entries) {
        // The walk root itself is keyed "" (same convention as ScanError::path).
        std::wcout << L"    " << FmtSec(e.seconds) << L"  "
                   << (e.dir.empty() ? L"(radice)" : e.dir) << L"\n";
    }
}

// Slowest-directories section: top-N per column, per side. `list` measures
// Win32 FindFirst/FindNext syscall time per directory; `walk` measures the
// MFT $I30 resolve + walk-step (NOT a pure listing, hence the separate name);
// `hash` sums FileTimings.totalTicks of the files hashed under each parent
// directory (cache hits cost ~zero and are counted globally below).
void PrintSlowestDirs(const bv::ScanReport& report) {
    const bv::profiling::DirTimingReport& t = report.dirTiming;
    const bool anyList =
        !t.listA.empty() || !t.walkA.empty() || !t.listB.empty() || !t.walkB.empty();
    const bool anyHash = !t.hashA.empty() || !t.hashB.empty();
    if (!anyList && !anyHash) return;
    std::wcout << L"\nDirectory più lente (top " << bv::profiling::kDirTopN << L"):\n";
    PrintDirColumn(L"  listato A (Win32, syscall per dir):", t.listA);
    PrintDirColumn(L"  walk A (MFT $I30 resolve, non listato puro):", t.walkA);
    PrintDirColumn(L"  listato B (Win32, syscall per dir):", t.listB);
    PrintDirColumn(L"  walk B (MFT $I30 resolve, non listato puro):", t.walkB);
    PrintDirColumn(L"  hash A (somma FileTimings per dir padre):", t.hashA);
    PrintDirColumn(L"  hash B (somma FileTimings per dir padre):", t.hashB);
    if (anyHash) {
        std::wcout << L"  Nota: la top-N hash è stimata (aggregazione bounded); "
                      L"l'ordine può differire per valori vicini.\n";
    }
    // Global run counter, not per-directory: a fully-cached run records no
    // hash column at all (hits cost ~zero), but the count stays visible.
    if (anyHash || report.hashCacheHits > 0) {
        std::wcout << L"  hash cache hits (totale run): " << Group(report.hashCacheHits)
                   << L"\n";
    }
}

// Peak rate as MB/s (1 MB = 1024^2 bytes).
std::wstring FmtMBS(uint64_t bytes, double seconds) {
    if (seconds <= 0.0) return L"n/d";
    const double mbs = (static_cast<double>(bytes) / (1024.0 * 1024.0)) / seconds;
    wchar_t buf[64];
    swprintf(buf, 64, L"%.1f MB/s", mbs);
    return buf;
}

std::wstring FmtPct(double pct) {
    wchar_t buf[32];
    swprintf(buf, 32, L"%.1f %%", pct);
    return buf;
}

// Fixed number of decimal places, decimal comma.
std::wstring FormatFixed(double value, int decimals) {
    wchar_t buf[64];
    swprintf(buf, 64, L"%.*f", decimals, value);
    std::wstring s = buf;
    return s;
}

void PrintHashProfile(const bv::profiling::HashProfileReport& p) {
    using bv::profiling::QpcToSeconds;
    const auto& a = p.side[static_cast<int>(bv::profiling::Side::Source)];
    const auto& b = p.side[static_cast<int>(bv::profiling::Side::Dest)];

    std::wcout << L"\n=== CONTENT HASH PROFILING ===\n";
    std::wcout << L"\nHash jobs:\n";
    std::wcout << L"  total:                 " << Group(p.tasks) << L"\n";
    std::wcout << L"  failed (threw):        " << Group(p.taskFailed) << L"\n";
    std::wcout << L"  active at end:         " << p.activeJobsAtEnd << L" (deve essere 0)\n";

    std::wcout << L"\nWorkers:\n";
    std::wcout << L"  max active jobs:       " << p.maxActiveJobs << L"\n";

    auto printSide = [&](const wchar_t* name, const bv::profiling::SideAggregate& s) {
        const double readSec = QpcToSeconds(s.readTicks);
        const double hashSec = QpcToSeconds(s.hashTicks);
        const double totalSec = QpcToSeconds(s.totalTicks);
        std::wcout << L"\nSide " << name << L":\n";
        std::wcout << L"  files:                 " << Group(s.files) << L"\n";
        std::wcout << L"  bytes (letti):         " << HumanBytes(s.bytes) << L"\n";
        std::wcout << L"  falliti:               " << Group(s.failed) << L"\n";
        std::wcout << L"  read time:             " << FmtSec(readSec) << L"\n";
        std::wcout << L"  hash time:             " << FmtSec(hashSec) << L"\n";
        std::wcout << L"  total time:            " << FmtSec(totalSec) << L"\n";
        std::wcout << L"  MB/s read:             " << FmtMBS(s.bytes, readSec) << L"\n";
        std::wcout << L"  MB/s sha:              " << FmtMBS(s.bytes, hashSec) << L"\n";
        std::wcout << L"  MB/s total:            " << FmtMBS(s.bytes, totalSec) << L"\n";
        if (s.cacheLookups > 0) {
            std::wcout << L"  cache lookups:         " << Group(s.cacheLookups) << L"  "
                       << FmtSec(QpcToSeconds(s.cacheTicks)) << L"\n";
        }
    };
    printSide(L"A (sorgente)", a);
    printSide(L"B (destinazione)", b);

    auto printStat = [&](const wchar_t* name, const bv::profiling::SideAggregate& s) {
        const double t1 = QpcToSeconds(s.statT1Ticks);
        const double t2 = QpcToSeconds(s.statT2Ticks);
        const double t12 = t1 + t2;
        const double avgMs = s.files > 0 ? t12 / s.files * 1000.0 : 0.0;
        std::wcout << L"\n" << name << L":\n";
        std::wcout << L"  T1 (StatFile pre-hash): " << Group(s.statT1Count) << L" chiamate  "
                   << FmtSec(t1) << L"\n";
        std::wcout << L"  T2 (StatFile post-hash):" << Group(s.statT2Count) << L" chiamate  "
                   << FmtSec(t2) << L"\n";
        std::wcout << L"  T1+T2:                  " << Group(s.statT1Count + s.statT2Count)
                   << L" chiamate  " << FmtSec(t12) << L"  media/file: "
                   << FormatFixed(avgMs, 3) << L" ms\n";
    };
    const double totStatTicks = a.statT1Ticks + a.statT2Ticks + b.statT1Ticks + b.statT2Ticks;
    const uint64_t totStatCalls = a.statT1Count + a.statT2Count + b.statT1Count + b.statT2Count;
    std::wcout << L"\n=== COSTO CONTROLLO T1/T2 (StatFile -> GetFileInformationByHandle) ===";
    printStat(L"Side A", a);
    printStat(L"Side B", b);
    std::wcout << L"\nTotale A+B: " << Group(totStatCalls) << L" chiamate  "
               << FmtSec(QpcToSeconds(totStatTicks))
               << L"  (confrontare con il Tempo totale della scansione qui sopra)\n";

    const double minActive = std::min(p.activeSecondsA, p.activeSecondsB);
    std::wcout << L"\nConcurrency:\n";
    std::wcout << L"  max A attivi:          " << p.maxActiveA << L"\n";
    std::wcout << L"  max B attivi:          " << p.maxActiveB << L"\n";
    std::wcout << L"  max A+B attivi:        " << p.maxAB << L"\n";
    std::wcout << L"  A attivo:              " << FmtSec(p.activeSecondsA) << L"\n";
    std::wcout << L"  B attivo:              " << FmtSec(p.activeSecondsB) << L"\n";
    std::wcout << L"  A+B sovrapposti:       " << FmtSec(p.overlapSeconds)
               << L"  (" << FmtPct(minActive > 0.0
                                      ? p.overlapSeconds / minActive * 100.0
                                      : 0.0)
               << L" del tempo del lato meno attivo)\n";

    std::wcout << L"\nBackpressure (ThreadPool):\n";
    std::wcout << L"  wait count:            " << Group(p.backpressureWaits) << L"\n";
    std::wcout << L"  total wait:            " << FmtSec(p.backpressureWaitSeconds) << L"\n";
    std::wcout << L"  waitAll count:         " << Group(p.waitAllCount) << L"\n";
    std::wcout << L"  total waitAll:         " << FmtSec(p.waitAllSeconds) << L"\n";
    std::wcout << L"  max outstanding:       " << p.maxOutstandingTasks << L"\n";
    std::wcout << L"  max queue depth:       " << p.maxQueueDepth << L"\n";

    std::wcout << L"\nEmit callback (per side; confrontare con emit_consumer dell'MFT):\n";
    auto printEmit = [&](const wchar_t* name, int i) {
        const double total = QpcToSeconds(p.emitTicks[i]);
        const double bp = QpcToSeconds(p.emitBackpressureTicks[i]);
        const double nonWait = total > bp ? total - bp : 0.0;
        std::wcout << L"  " << name << L":\n";
        std::wcout << L"    emit_consumer:           " << FmtSec(total) << L"\n";
        std::wcout << L"    emit_backpressure_wait:  " << FmtSec(bp) << L"\n";
        std::wcout << L"    emit_non_wait:           " << FmtSec(nonWait) << L"\n";
    };
    printEmit(L"A (sorgente)", 0);
    printEmit(L"B (destinazione)", 1);

    // -----------------------------------------------------------------
    // Per-submitter-side job aggregates. "A/B" here is the side whose
    // enumerator worker submitted the batch (SubmitHashCandidates is called
    // separately from each walk); a job hashes BOTH file sides, so read/hash/
    // stat/cache are the sum of the source and destination file work.
    // -----------------------------------------------------------------
    const wchar_t* kJobSideName[2] = {L"A (sorgente)", L"B (destinazione)"};
    const auto printJobs = [&](const wchar_t* name, const bv::profiling::JobAggregate& j) {
        const double qwSec = QpcToSeconds(j.queueWaitTicks);
        const double exSec = QpcToSeconds(j.execTicks);
        const double qwAvg = j.jobs > 0 ? QpcToSeconds(j.queueWaitTicks) / j.jobs : 0.0;
        const double exAvg = j.jobs > 0 ? QpcToSeconds(j.execTicks) / j.jobs : 0.0;
        std::wcout << L"\n" << name << L":\n";
        std::wcout << L"  job:                    " << Group(j.jobs) << L"\n";
        std::wcout << L"  bytes attesi (A+B):     " << HumanBytes(j.bytes) << L"\n";
        std::wcout << L"  queue wait   tot:       " << FmtSec(qwSec) << L"  max: " << FmtSec(QpcToSeconds(j.queueWaitMax))
                   << L"  media: " << FormatFixed(qwAvg, 3) << L" s\n";
        std::wcout << L"  job exec     tot:       " << FmtSec(exSec) << L"  max: " << FmtSec(QpcToSeconds(j.execMax))
                   << L"  media: " << FormatFixed(exAvg, 3) << L" s\n";
        std::wcout << L"  read:                   " << FmtSec(QpcToSeconds(j.readTicks)) << L"  (media/job "
                   << FormatFixed(j.jobs > 0 ? QpcToSeconds(j.readTicks) / j.jobs : 0.0, 3) << L" s)\n";
        std::wcout << L"  sha:                    " << FmtSec(QpcToSeconds(j.hashTicks)) << L"  (media/job "
                   << FormatFixed(j.jobs > 0 ? QpcToSeconds(j.hashTicks) / j.jobs : 0.0, 3) << L" s)\n";
        std::wcout << L"  stat (T1+T2):           " << FmtSec(QpcToSeconds(j.statTicks)) << L"\n";
        std::wcout << L"  cache lookup:           " << FmtSec(QpcToSeconds(j.cacheTicks)) << L"\n";
        std::wcout << L"  verdict: identici=" << Group(j.verdictIdentical)
                   << L" mismatch=" << Group(j.verdictMismatch)
                   << L" changed=" << Group(j.verdictChanged)
                   << L" readErr=" << Group(j.verdictReadError)
                   << L" denied=" << Group(j.verdictAccessDenied)
                   << L" canc=" << Group(j.verdictCancelled) << L"\n";
    };
    std::wcout << L"\n=== JOB PER LATO (chi ha sottomesso il job) ===";
    printJobs(kJobSideName[0], p.jobs[0]);
    printJobs(kJobSideName[1], p.jobs[1]);
    {
        bv::profiling::JobAggregate tot = p.jobs[0];
        tot.jobs += p.jobs[1].jobs;
        tot.bytes += p.jobs[1].bytes;
        tot.queueWaitTicks += p.jobs[1].queueWaitTicks;
        tot.execTicks += p.jobs[1].execTicks;
        tot.readTicks += p.jobs[1].readTicks;
        tot.hashTicks += p.jobs[1].hashTicks;
        tot.statTicks += p.jobs[1].statTicks;
        tot.cacheTicks += p.jobs[1].cacheTicks;
        tot.queueWaitMax = std::max(tot.queueWaitMax, p.jobs[1].queueWaitMax);
        tot.execMax = std::max(tot.execMax, p.jobs[1].execMax);
        printJobs(L"Totale (A+B)", tot);
    }

    // -----------------------------------------------------------------
    // ThreadPool utilization. average active workers is DERIVED:
    // total worker busy wall / pool lifetime wall. busyTicks only grows while
    // workers run tasks; walTicks spans the pool's whole lifetime (enumeration
    // overlap included), so the ratio is <= the worker count and answers "is
    // the pool genuinely saturated, or long queue + idle workers?".
    // -----------------------------------------------------------------
    std::wcout << L"\nWorker utilization (ThreadPool):\n";
    std::wcout << L"  pool wall:             " << FmtSec(QpcToSeconds(p.poolWallTicks)) << L"\n";
    std::wcout << L"  worker busy (tot):     " << FmtSec(QpcToSeconds(p.poolBusyTicks)) << L"\n";
    std::wcout << L"  max active workers:    " << p.poolMaxActive << L"\n";
    std::wcout << L"  avg active workers:    "
               << FormatFixed(p.poolWallTicks > 0 ? static_cast<double>(p.poolBusyTicks) /
                                                       static_cast<double>(p.poolWallTicks)
                                                  : 0.0,
                              3)
               << L"   (= worker busy / pool wall, derivata)\n";
    std::wcout << L"  tasks submitted:       " << Group(p.poolSubmitted) << L"\n";
    std::wcout << L"  tasks completed:       " << Group(p.poolCompleted) << L"\n";

    // -----------------------------------------------------------------
    // Top 10 most expensive jobs per side (kept in O(10) memory per side).
    // -----------------------------------------------------------------
    const wchar_t* kVerdictName[] = {L"identici", L"mismatch", L"changed",
                                     L"readErr",  L"denied",   L"canc" };
    for (int side = 0; side < 2; ++side) {
        const auto& top = p.topJobs[side].top;
        std::wcout << L"\nTop 10 job piu' costosi (lato " << kJobSideName[side] << L"):\n";
        if (top.empty()) {
            std::wcout << L"  (nessun job registrato)\n";
            continue;
        }
        for (size_t k = 0; k < top.size(); ++k) {
            const auto& t = top[k];
            std::wcout << L"  #" << (k + 1) << L" exec=" << FmtSec(QpcToSeconds(t.execTicks))
                       << L" qw=" << FmtSec(QpcToSeconds(t.queueWaitTicks))
                       << L" read=" << FmtSec(QpcToSeconds(t.readTicks))
                       << L" sha=" << FmtSec(QpcToSeconds(t.hashTicks))
                       << L" stat=" << FmtSec(QpcToSeconds(t.statTicks))
                       << L" cache=" << FmtSec(QpcToSeconds(t.cacheTicks))
                       << L" size=" << HumanBytes(t.sizeSource) << L"/"
                       << HumanBytes(t.sizeDest)
                       << L" " << kVerdictName[static_cast<int>(t.verdict)]
                       << L" " << t.path << L"\n";
        }
    }
}

const wchar_t* PatternLabel(bv::PartialPattern p) {
    switch (p) {
        case bv::PartialPattern::Edges: return L"Edges";
        case bv::PartialPattern::Center: return L"Center";
        case bv::PartialPattern::Random: return L"Random";
    }
    return L"?";
}

void PrintResults(const bv::ResultSet& r) {
    const bv::Stats& s = r.stats;
    std::wcout << L"\n=== RISULTATO ===\n";
    std::wcout << L"File sorgente:         " << Group(s.sourceFiles) << L"\n";
    std::wcout << L"File destinazione:     " << Group(s.destFiles) << L"\n";
    std::wcout << L"\n";
    std::wcout << L"Identici (file):       " << Group(s.identicalFiles) << L"\n";
    std::wcout << L"Identici (parziale):   " << Group(s.identicalPartialFiles) << L"\n";
    std::wcout << L"Mancanti (file):       " << Group(s.missingFiles) << L"\n";
    std::wcout << L"Extra (file):          " << Group(s.extraFiles) << L"\n";
    std::wcout << L"Dimensione diversa:    " << Group(s.sizeMismatch) << L"\n";
    std::wcout << L"Contenuto diverso:     " << Group(s.contentMismatch) << L"\n";
    std::wcout << L"Contenuto div. (parz): " << Group(s.contentMismatchPartial) << L"\n";
    std::wcout << L"Modificati durante scan:" << Group(s.changedDuringScan) << L"\n";
    std::wcout << L"Errori di lettura:     " << Group(s.readErrors) << L"\n";
    std::wcout << L"Accesso negato:        " << Group(s.accessDenied) << L"\n";
    std::wcout << L"\n";
    std::wcout << L"Directory identiche:   " << Group(s.identicalDirs) << L"\n";
    std::wcout << L"Directory mancanti:    " << Group(s.missingDirs) << L"\n";
    std::wcout << L"Directory extra:       " << Group(s.extraDirs) << L"\n";
    std::wcout << L"\n";
    std::wcout << L"Dati sorgente:         " << HumanBytes(s.bytesSource) << L"\n";
    std::wcout << L"Dati destinazione:     " << HumanBytes(s.bytesDest) << L"\n";
}

} // namespace

int MainImpl(int argc, wchar_t** argv) {
    Args args;
    if (!ParseArgs(argc, argv, args)) {
        std::wcerr << kUsage;
        return 1;
    }
    if (args.help) {
        std::wcout << kUsage;
        return 0;
    }

    // Store absolute live roots and snapshot names in sessions, so resuming
    // from another working directory addresses the same inputs.
    for (auto* input : {&args.source, &args.dest, &args.compareFrom}) {
        if (input->empty()) continue;
        const auto absolute = bv::pathutil::AbsolutePath(*input);
        if (absolute.empty()) {
            std::wcerr << L"Percorso non accessibile: " << *input << L"\n";
            return 2;
        }
        *input = absolute;
    }
    if (args.compareFrom.empty() && !args.dest.empty()) {
        bool unavailable = false;
        const auto error = bv::pathutil::LiveRootError(args.source, args.dest, &unavailable);
        if (!error.empty()) {
            std::wcerr << error << L"\n";
            return unavailable ? 2 : 1;
        }
    }

    bv::ScanOptions options;
    options.source = args.source;
    options.destination = args.dest;
    options.mode = args.mode;
    options.caseSensitive = args.caseSensitive;
    options.hashThreads = args.threads;
    options.backend = args.backend;
    options.snapshotOut = args.snapshotOut;
    options.compareFrom = args.compareFrom;
    options.sessionOut = args.sessionOut;
    options.resumeFrom = args.resumeFrom;
    options.checkpointRows = args.checkpointRows;
    options.checkpointSecs = args.checkpointSecs;
    options.exportPath = args.exportPath;
    options.exportFormat = args.exportFormat;
    options.hashCacheFile = args.hashCacheFile;
    options.verifyLevel.percent = args.verifyPercent;
    options.verifyLevel.pattern = args.verifyPattern;

    // Caller-owned profiler: the controller feeds it and copies the aggregates
    // into ScanReport::hashProfile; we keep ownership to read the verbose
    // per-job records afterwards.
    bv::profiling::HashProfiler hashProfiler(args.profileHashJobs);
    if (args.profileHash || args.profileHashJobs) {
        hashProfiler.setEnabled(true);
        options.hashProfiler = &hashProfiler;
    }

    if (args.progress) {
        options.onProgress = [](const bv::ScanProgress& p) {
            const wchar_t* phase = p.phase == bv::ScanPhase::EnumerateSource
                                       ? L"enum sorgente"
                                       : p.phase == bv::ScanPhase::CompareDestination
                                             ? L"destinazione+confronto"
                                             : p.phase == bv::ScanPhase::Hashing
                                                   ? L"verifica contenuti"
                                                   : L"fine";
            std::wcout << L"\r[" << phase << L"] file=" << Group(p.files)
                       << L" dir=" << Group(p.dirs);
        };
    }

    if (!args.compareFrom.empty()) {
        std::wcout << L"Sorgente (A):      snapshot -> " << args.compareFrom << L"\n";
    } else {
        std::wcout << L"Sorgente (A):      " << options.source << L"\n";
    }
    if (!options.destination.empty()) {
        std::wcout << L"Destinaz (B):      " << options.destination << L"\n";
    }
    if (!args.snapshotOut.empty()) {
        std::wcout << L"Snapshot out:  " << args.snapshotOut << L"\n";
    }
    if (!args.sessionOut.empty()) {
        std::wcout << L"Sessione out:  " << args.sessionOut << L"\n";
    }
    if (!args.resumeFrom.empty()) {
        std::wcout << L"Ripresa da:    " << args.resumeFrom << L"\n";
    }
    if (!args.hashCacheFile.empty()) {
        std::wcout << L"Cache hash:    " << args.hashCacheFile << L"\n";
    }
    std::wcout << L"Modalita:      "
               << (options.mode == bv::ScanMode::Presence ? L"Presenza"
                    : options.mode == bv::ScanMode::Size ? L"Dimensione"
                                                         : L"Contenuto")
               << L"\n";
    if (options.mode == bv::ScanMode::Content && args.verifyPercent < 100) {
        std::wcout << L"Verifica:        parziale " << args.verifyPercent << L"% ("
                   << PatternLabel(args.verifyPattern) << L")\n";
    }
    std::wcout << L"Case:          " << (options.caseSensitive ? L"sensibile" : L"insensibile") << L"\n";
    std::wcout << L"Backend:       "
               << (args.backend == bv::EnumeratorBackend::Mft
                       ? L"MFT (forza)"
                       : args.backend == bv::EnumeratorBackend::Win32
                             ? L"Win32 (forza)"
                             : L"auto (MFT se NTFS)") << L"\n\n";

    bv::ScanController controller(options.caseSensitive);
    bv::ScanReport report;

    if (!args.compareFrom.empty()) {
        std::wcout << L"Caricamento snapshot...\n";
    } else {
        std::wcout << L"Enumerazione sorgente...\n";
    }
    if (!options.destination.empty()) {
        std::wcout << L"Enumerazione destinazione + confronto...\n";
    }
    {
        bv::KeepAwake awake;
        try {
            report = controller.run(options);
        } catch (const std::exception& e) {
            std::wcerr << L"Scansione interrotta: " << bv::pathutil::FromUtf8(e.what()) << L"\n";
            return 2;
        }
    }

    PrintResults(report.results);

    if (!report.backendA.empty()) std::wcout << L"Backend usato (A):    " << report.backendA << L"\n";
    if (!report.backendB.empty()) std::wcout << L"Backend usato (B):    " << report.backendB << L"\n";

    for (const std::wstring& note : report.notes) {
        std::wcout << L"NOTA: " << note << L"\n";
    }

    if (report.usedSnapshot) {
        std::wcout << L"Sorgente offline:     snapshot caricato (" << report.results.stats.sourceFiles
                   << L" voci)\n";
    }
    if (report.verify.percentEffective < 100) {
        std::wcout << L"Verifica parziale:   " << report.verify.percentEffective << L"% ("
                   << PatternLabel(report.verify.pattern) << L")"
                   << (report.verify.patternRandom ? L" [pattern scelto casualmente]" : L"")
                   << L"\n";
        std::wcout << L"  (euristica: IDENTICO_PARZIALE puo differire nelle parti non lette)\n";
    } else if (args.verifyPercent < 100) {
        // Requested partial, but capture/offline/degrade forced a full read.
        std::wcout << L"Verifica parziale richiesta ma non applicabile a questo run: "
                      L"lettura completa.\n";
    }
    if (report.snapshotWritten) {
        std::wcout << L"Snapshot salvato:     " << options.snapshotOut << L"\n";
    }
    if (report.usedSession) {
        std::wcout << L"Sessione ripresa:     " << Group(report.sessionReused) << L" righe riusate, "
                   << Group(report.sessionStale) << L" riverificate\n";
        if (report.sessionJournalTruncated)
            std::wcout << L"ATTENZIONE: journal di sessione danneggiato in coda: "
                       << Group(report.sessionRecovered)
                       << L" righe recuperate, il resto riverificato.\n";
        if (report.sessionFellBackToPrev)
            std::wcout << L"ATTENZIONE: contesto sessione principale inutilizzabile: "
                       << L"usato il backup precedente.\n";
    }
    if (report.sessionSaved) {
        std::wcout << L"Sessione salvata:     " << report.sessionPath << L"\n";
    }
    if (report.contentDegradedToSize) {
        std::wcout << L"ATTENZIONE: lo snapshot non contiene impronte SHA-256: la verifica\n"
                      L"           dei contenuti e stata abbassata al confronto per dimensione.\n";
    }
    if (report.exportWritten && !options.exportPath.empty()) {
        std::wcout << L"Esportazione:        " << options.exportPath << L" ("
                   << Group(report.results.problems.size()) << L" righe)\n";
    } else if (!options.exportPath.empty()) {
        std::wcout << L"Esportazione FALLITA: " << report.exportError << L"\n";
    }
    if (report.hashingErrors > 0) {
        std::wcout << L"Errori hash (worker):" << Group(report.hashingErrors) << L"\n";
    }

    std::wcout << L"\nTempo totale:            " << FormatTime(report.secondsTotal) << L"\n";
    if (report.usedSession && report.sessionTotalMillis > 0)
        std::wcout << L"Tempo cumulato (tutte le run): " << FormatTime(report.sessionTotalMillis / 1000.0)
                   << L"\n";
    std::wcout << L"  - enum sorgente:       " << FormatTime(report.secondsEnumerateSource) << L"\n";
    std::wcout << L"  - destinazione+confr:  " << FormatTime(report.secondsDestinationPass) << L"\n";
    std::wcout << L"  - verifica contenuti:  " << FormatTime(report.secondsHashing) << L"\n";
    std::wcout << L"Thread (hash):           "
               << (report.hashThreadsUsed == 0 && options.mode != bv::ScanMode::Content
                       ? L"non usati"
                       : std::to_wstring(report.hashThreadsUsed))
               << L"\n";
    std::wcout << L"Velocita effettiva:      "
               << FormatRate(report.results.stats.bytesSource, report.secondsTotal) << L"\n";

    PrintSlowestDirs(report);

    if (options.hashProfiler) {
        PrintHashProfile(report.hashProfile);
        if (args.profileHashJobs) {
            std::wcout << L"\n=== HASH JOB LOG (una riga per file hashato) ===\n";
            for (const auto& r : hashProfiler.jobRecords()) {
                std::wcout << L"job=" << r.jobId << L" side=" << bv::profiling::SideName(r.side)
                           << L" size=" << Group(r.expectedSize)
                           << L" bytes=" << Group(r.bytesRead)
                           << L" read=" << FmtSec(bv::profiling::QpcToSeconds(r.readTicks))
                           << L" hash=" << FmtSec(bv::profiling::QpcToSeconds(r.hashTicks))
                           << L" total=" << FmtSec(bv::profiling::QpcToSeconds(r.totalTicks))
                           << L" ok=" << (r.ok ? 1 : 0) << L" path=" << r.path << L"\n";
            }
        }
    }

    if (!report.sourceOk) {
        std::wcout << L"\nATTENZIONE: la radice sorgente non e accessibile.\n";
    }
    if (!report.destinationOk) {
        std::wcout << L"\nATTENZIONE: la radice destinazione non e accessibile.\n";
    }
    if (report.listingGaps) {
        std::wcout << L"\nATTENZIONE: " << report.listingGaps
                   << L" cartelle non leggibili: " << report.results.stats.suppressedUnderGaps
                   << L" voci Missing/Extra escluse, sincronizzazione bloccata.\n";
    }
    if (report.pathCollisions > 0) {
        std::wcout << L"ATTENZIONE: " << Group(report.pathCollisions)
                   << L" percorsi distinti coincidono dopo il case-fold (policy last-wins: "
                      L"resta l'ultima voce incontrata).\n";
    }

    if (args.listProblems) {
        const auto& problems = report.results.problems;
        const size_t n = std::min(problems.size(), args.limit);
        std::wcout << L"\n=== PROBLEMI (prime " << n << L" di " << problems.size() << L") ===\n";
        for (size_t i = 0; i < n; ++i) {
            const bv::FileResult& p = problems[i];
            // Single source of truth for status tokens (ExportUtil::StatusToken);
            // widened here because the CLI prints wide strings (tokens are ASCII).
            const std::string narrow = bv::exporting::StatusToken(p.status);
            std::wcout << std::wstring(narrow.begin(), narrow.end()) << L"\t"
                       << (p.isDirectory ? L"[dir] " : L"") << p.relativePath;
            if (p.status == bv::Status::ContentMismatchPartial) {
                std::wcout << L"  (verifica " << p.verifiedPercent << L"%, "
                           << PatternLabel(p.verifiedPattern) << L")";
            }
            if (!p.errorMessage.empty()) std::wcout << L"  (" << p.errorMessage << L")";
            std::wcout << L"\n";
        }
    }

    if (report.invalidOutput) return 1;
    if (!report.sourceOk || !report.destinationOk || !report.results.enumerationComplete)
        return 2;
    if (report.cacheWriteFailed || (!options.exportPath.empty() && !report.exportWritten) ||
        (!options.snapshotOut.empty() && !report.snapshotWritten) ||
        (!options.sessionOut.empty() && !report.sessionSaved))
        return 3;
    return 0;
}

int main() {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return 1;
    const int rc = MainImpl(argc, argv);
    LocalFree(argv);
    return rc;
}
