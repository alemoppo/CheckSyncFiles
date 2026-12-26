# CheckSyncFiles — guida per la manutenzione

Per compilazione, comandi, formati e limiti consultare [README.md](README.md).
Il tag `1.0.0` identifica la base della manutenzione `1.0.1`.

## Controlli prima di una release

1. Compilare `bv_cli`, `bv_gui` e `bv_tests` con CMake su Windows.
   La GUI richiede SDL3 e SDL3_ttf. Usare lo stesso ambiente per compilatore e DLL.
2. Eseguire `ctest --test-dir build -V` nella directory di build appropriata.
   Riportare separatamente test eseguiti e saltati. Per verificare la lettura
   MFT reale ripetere i test su NTFS da un processo elevato.
3. Per modifiche alla sincronizzazione provare prima su alberi temporanei
   separati. Verificare cancellazione, spazio insufficiente e nuova scansione.
4. Aggiornare `bin/bv_gui.exe` con la build verificata e confrontarne SHA-256.

## Punti di attenzione

- `ScanOrchestrator`: i comandi partono dal thread UI. Rilasciare il mutex
  prima di un join e ricontrollare scansione, verifica e sync subito dopo.
- `LiveRootError`: controllare le radici prima del confronto live e di nuovo
  in `ExecutePlan` prima di ogni modifica. Il controllo degli alias dipende
  dagli identificativi restituiti dal filesystem.
- `SyncPlan::forceFlush` è attivo per impostazione predefinita. Il pulsante
  della GUI configura le copie del prossimo piano, anche per la singola riga.
- `AtomicOutput`: snapshot BVSI v2, cache ed export usano un temporaneo
  nella stessa directory. `SessionStore` gestisce separatamente journal,
  rotazione `.prev` e pubblicazione esclusiva delle sessioni.
- `tests/CMakeLists.txt` elenca i file attivi. Aggiungere i casi al modulo
  pertinente usando `TestHelpers` e segnalare i prerequisiti mancanti con
  `test::Skip` seguito da `return`. Gli errori di verifica restano fallimenti.
- Le note storiche seguenti descrivono diagnosi passate. Per il comportamento
  corrente fare riferimento al codice e ai relativi test.

## Note storiche di diagnostica

1. `FileIndex::build` faceva `map_.emplace(key(e.relativePath), std::move(e))` — ordine di valutazione argomenti non specificato; `std::move(e)` poteva svuotare `e.relativePath` prima di `key(...)`. **FIX**: calcolare `const std::wstring k = key(e.relativePath);` PRIMA del move.
2. `Win32Enumerator` usava `e.relativePath` DOPO `onEntry(std::move(e))` per costruire il path figlio → `e` era moved-from (vuoto) → tutti i figli finivano alla root. **FIX**: calcolare `childRel` prima della callback e usare quello per lo stack.
3. `destinationOk` era inferito da `problems.front()` — sbagliato (il primo problema poteva essere un errore di root SORGENTE). **FIX**: `FileComparator::run` ritorna direttamente `bool` (root dest accessibile).
4. `std::filesystem::remove_all` (MinGW libstdc++) può bloccarsi sui percorsi lunghi. `RemoveAllWin()` in `tests/TestHelpers.cpp` usa le API Win32 con prefisso `\\?\` per la pulizia ricorsiva.

### Bug/diagnosi Fase 5 (NON ripetere)
9. **`std::ifstream/ofstream` e `std::wstring`**: il costruttore con `std::wstring` **non compila** su MinGW libstdc++ (serve path `char`). **FIX**: passare sempre `pathutil::AddLongPathPrefix(path).c_str()`. Idem nei test (`ReadFileBytes`).
10. **`CHECK_EQ` su `std::wstring`**: il macro streamma i valori in un `ostringstream` → **errore di compilazione** per wstring. **FIX**: usare `CHECK(a == b)` per i confronti di stringhe wide, `CHECK_EQ` solo per i numerici.
11. **Cache file dentro la tree scansionata**: nel test di cache con `source==destination==tree`, creare `hash.bin` dentro la tree la fa comparire come file nuovo alla seconda run (identici 201 != 200). **FIX**: cache in una directory temp separata.
12. **`modeUsed` dopo il degrade**: `report.modeUsed` era fissato a `options.mode` all'inizio; il degrade Content→Size mutava solo la variabile locale `mode`. **FIX**: aggiornare `report.modeUsed = mode` dentro il branch di degrade.
13. **CSV in Excel**: i path con virgola/quote/a-capo vanno esportati con escaping RFC 4180 (quote doppie dentro campi quotati), altrimenti le righe si spezzano.
14. **Verifica parziale** (`Hashing/PartialRead`, `ContentVerifyLevel` in `ScanMode.h`): piano puro intero (mai float) calcolato UNA volta per file da `sizeSource` in `HashOneCandidateInto`, applicato identico ad A/B; Random risolto una volta per run in `ScanController::run`; capture/offline sempre full (le digest archiviate sono complete); chiave cache con livello effettivo + normalizzazione 100/Edges in `MakeKey`; `IdenticalPartial` solo contato (`identicalPartialFiles`), mai in `problems`; `names[]` della CLI indicizzato per valore enum — reinserire un valore in mezzo all'enum lo rompe silenziosamente (preso dai test: aggiornare array + guardia bounds).
14. **`do/while` → `while` con `continue`**: convertire `do { ...; if (x) continue; } while (ADVANCE())` in `while (cond) { ...; if (x) continue; ...; ADVANCE(); }` crea un loop infinito, perché `continue` salta l'avanzamento (nel `do/while` saltava alla condizione che avanzava). **FIX**: mettere l'avanzamento in TESTA al loop (`for(;;)` con `if (!first) { if (!ADVANCE()) break; }`), così `continue` avanza sempre. (Preso in `Win32Enumerator`: hang al 100% CPU su ogni directory per `.`/`..`.)

### Bug/diagnosi MFT (Fase 4, NON ripetere)
5. **MFT frammentata**: leggere `MftStartLcn + rec*segSize` in sequenza restituisce record fisici sbagliati per ogni extent oltre il primo → "record stantii" falsi, albero ricostruito incompleto (66/100 subdir). **FIX**: decodificare i **data-run** dell'attributo `$DATA` del record 0 e leggere ogni record percorrendo i run in ordine di record. `MftStartLcn` identifica SOLO il punto di partenza per leggere il record 0.
6. **Record non "in use"**: i record `FILE` deleted/stantii hanno ancora un `$FILE_NAME` parsabile → l'MFT enumerator contava 1 voce in più della realtà (es. 401 vs 400). **FIX**: scartare i record con flag header bit 0x0001 (`rec+22`) non impostato.
7. **Directory via `$FILE_NAME` fileAttributes**: il campo fileAttributes del `$FILE_NAME` (offset 56) risultava 0 per le directory → `dir=0`. **FIX**: leggere directory/reparse dai **flag di header del record** (`rec+22`, bit 1 = dir, bit 2 = reparse) — fonte affidabile.
8. **Dimensione di `$FILE_NAME`**: `realSize` nel `$FILE_NAME` (offset 48) è 0 per file creati con `SetEndOfFile` (i dati stanno in `$DATA`). **FIX**: dimensione dall'attributo **`$DATA`** (residente `contentLen` @16, non-residente `realSize` @48).

### MFT v2 (rivisto, NON ripetere)
9. **La catena bottom-up dai soli parent-pointer era sbagliata su volume reale**: su
   `%TEMP%` il parser v1 falliva su molti path. **FIX v2**:
   ricostruzione **top-down** percorrendo gli indici `$I30` di ogni directory (root inline
   in `$INDEX_ROOT`, INDX block da `$INDEX_ALLOCATION` tramite data-run; la stessa
   struttura che usa `FindFirstFileW`), con la union dei parent-pointer come fonte
   ridondante. Vedi `README.md` §1.
10. **Nomi 8.3 nell'$I30**: la stessa directory stante `$I30` misura lo stesso record con
    chiave WIN32 (es. `256.15MB.7z`) e chiave DOS (es. `255C81~1.TMP`). Usare la key
    dell'indice come nome visuale produce path spuri. **FIX**: il nome viene preso dal
    **`$FILE_NAME` del record figlio** (namespace WIN32 preferito, vedi sotto), la key
    serve solo a matchare il record.
11. **Namespace `$FILE_NAME`**: scegliere il nome per il path con priorità
    **WIN32 (ns==1)**, fallback **WIN32+DOS (ns==3)**, mai DOS (2) né POSIX (0).
    Documentato; i nomi DOS finiscono solo come chiave di esistenza, mai nel path.
12. **Sequence number**: la `FILE_REFERENCE` = record_number (48 bit) + **sequence (16
    bit)** non è mai un indice. Si valuta `parent.seq == parent_reference.seq` per ogni
    `$FILE_NAME` e per i figli dell'$I30; una ref **stale** (seq non combacia) viene
    scartata/classificata → la scansione segnala incomplete, non produce path falsi.
13. **Scala a 5 record fixation root** (avvenuti, NON ripetere): l'invariant
    self-parent (`parent==self`) vale **solo** per la root del volume (record 5), non per
    una root arbitraria; una root passata dall'utente si risolve via `FILE_ID_INFO`/Win32
    (record più seq, `GetFileInformationByHandleEx`) e si verifica il solo seq match del
    self-parent quando la root è il record 5. `$INDEX_ROOT` viene copiato (non
    puntato) prima del parse dei data-run.
14. **Metafile non utente**: la banda record ≤ 23 ($MFT, $LogFile, ...) è esclusa; i
    record non "in use" restano i soli eliminati (v. §2 punto 6).
15. **Per-directory Win32 fallback (NON ripetere)**: quando il parser non riesce a
    ricostruire il `$I30` di UNA sola directory (estensione irraggiungibile, blocco
    INDX corrotto, nessun indice, reference figlio non risolvibile), `enumerate()`
    chiama `EnumerateWin32Subtree` (FindFirstFileW/FindNextFileW su quella sola
    directory, path relativi prefixati con `dirRel`) e continua: la scansione resta
    MFT-backed e non segna incomplete. `enumerate()` ritorna `false` solo se la
    directory è illeggibile con ENTRAMBI i backend → fallback Win32 completo in
    `ScanController`. **Nessuna scansione parziale silenziosa**; il backend MFT non
    deve mai sembrare valida quando non lo è. Contatore diagnostico `fbDirs=` in
    `BV_MFT_DEBUG_FILE`.
16. **Debug**: `BV_MFT_DEBUG=1` in ambiente fa stampare (stderr) il motivo di ogni
    bail-out (`mft[1..10]`); disattivata di default, è una modalità diagnostica
    permanente e non produce rumore.

### Offsets NTFS verificati (usare questi)
- Record MFT header: seq @16, flags @22 (bit0x01 in-use, 0x02 dir, 0x04 reparse), first-attr @20, record size @28, signature "FILE" 0x454C4946, fixup USN; sectors = recordSize/512.
- `$FILE_NAME` (residente, attr header `a[8]==0`, value a+aWas20): parent@0, ctime@8, **mtime@16**, change@24, access@32, allocSize@40, realSize@48, fileAttributes@56, nameLen@64, namespace@65, name@66. Tenere l'ULTIMO `$FILE_NAME` (Win32 name).
- `$DATA` residente: contentLen @16; `$DATA` non-residente: lowVcn@16, highVcn@24, **realSize@48**; map pairs offset @32.
- Data-run: LCN delta **firmato big-endian** (se MSB del byte più significativo → sottrai `1<<(8*offb)`); run terminatore MSB; ogni run `{startVcn, lcn, len}` in cluster.
- File Reference: bit 0–47 record number, bit 48–63 sequence.
- `NTFS_VOLUME_DATA_BUFFER`: `MftStartLcn`/`MftValidDataLength` sono `LARGE_INTEGER` → `.QuadPart`; `BytesPerCluster`, `BytesPerFileRecordSegment`.
- Lettura raw MFT: serve handle di volume `\\.\C:` + `SeBackup/SeRestore` + processo **elevato**.

### Gotchas SDL3 (Fase 2, NON ripetere)
- `SDL_RenderSetClipRect` NON esiste in SDL3 → si chiama **`SDL_SetRenderClipRect`** (il vecchio nome non è nemmeno un alias, da errore di compilazione).
- `SDL_GetMouseState(float*, float*)` in SDL3 → usare `float`, NON `int*`.
- `SDL_RenderFillRect`/`SDL_RenderRect`/`SDL_RenderTexture` usano **`SDL_FRect`** (float), non `SDL_Rect`.
- Gli header SDL vanno inclusi nell'header `AppUI.h` (serve `SDL.h` per `Uint8`/`SDL_FRect`); `#include <windows.h>` nel .cpp PRIMA di SDL per `DWORD`/`GetFileAttributesA`.
- SDL3_ttf: `TTF_RenderText_Blended(font, text, length, SDL_Color)` restituisce `SDL_Surface*` (da distruggere dopo `SDL_CreateTextureFromSurface`); `TTF_Init()`/`TTF_Quit()`, `TTF_OpenFont(path, ptsize)`. Config CMake: `find_package(SDL3_ttf REQUIRED)` → target `SDL3_ttf::SDL3_ttf`.
- GUI: chiudere la finestra con scan in corso richiede `cancel`+`join()` del worker (mai `detach`, rischio use-after-free su membri distrutti).
- I test di concorrenza basati sul tempo (`sleep`) sono flaky → usare un **latch deterministico** (contatore + `condition_variable`) per assicurare l'overlap.

### Concurrent comparer: hashing in overlap con backpressure (ISSUE 1–8, NON ripetere)
1. **Overlap senza waitAll per batch**: il comparer concorrente un tempo faceva `waitAll()` dopo ogni batch di 256 candidati (l'enumerazione si fermava a ogni batch). **FIX**: `ThreadPool::waitOutstandingBelow(max)` (nuova primitiva, mutex + `doneCv_`, mai da dentro una task) limita le task in volo; `FlushHashCandidates` blocca solo quando il pool è davvero in coda (`kHashMaxOutstanding=1024`), poi invia batch da `kHashBatchSize=256`. Il bound è pool-wide (condiviso dai due worker). Nessun deadlock: le task hash non dipendono mai dall'enumerazione.
2. **Progress per-task**: `SubmitHashCandidates` ora accetta `std::atomic<uint64_t>* hashDone` e ogni task lo incrementa (anche in caso di throw). `hashDone_` non è più incrementato a batch; la progress finale (`done==total`) è emessa DOPO `waitAll()` in `runImpl`, così il progresso non può mai dichiarare il 100% con job ancora in corsa, né `done > total`.
3. **Race sulla progress callback**: `onHashProgress_` poteva essere invocata da entrambi i worker. **FIX**: `hashProgressMutex_` serializza le emissioni in `FlushHashCandidates` e nella finale.
4. **Drain garantito**: `hashPool.waitAll()` resta in `runImpl` PRIMA di `sink.take()`, coprendo anche il path non-clean; la progress finale è emessa solo per run pulite in modalità Content (le leftover non hashate renderebbero il conteggio parziale).
5. **Test deterministici aggiunti (71 → 78)**: `waitOutstandingBelow` (sotto-cap non blocca; blocca finché in volo > cap con gate a promise; "throttles, not drains" con doppio gate), `>batch content overlap` (600 file live A+B, identico al riferimento seriale, progress done<=total monotona, finale done==total==600), `FromIndex content overlap` (600 candidati, digest dall'indice, sola destinazione letta), `cancel mid-hash` (via `CountingCancelAwareEnumerator`: dest conta le entry, si ferma al flag, e aspetta il cancel se finisce prima → entrambi i lati Cancelled, mai Failed, niente missing/extra fabbricati), `destination failure with submitted hashes` (drain senza hang). Niente `sleep`/timing nelle asserzioni.

## Convenzioni

- Include sempre relativi a `src/` (es. `#include "Filesystem/PathUtil.h"`, `"Comparison/FileComparator.h"`).
- `#include <shellapi.h>` DOPO `<windows.h>` (altrimenti i tipi non sono definiti).
- C++17, `-D_WIN32_WINNT=0x0A00 -DUNICODE -D_UNICODE`. MSVC: `/W4 /permissive-`; MinGW: `-Wall -Wextra`.
- Entry point `main()` + `CommandLineToArgvW` (mai `wmain`).
- Case policy: default case-INSENSITIVE (fold). Documentato: su filesystem davvero case-sensitive attivare `--case-sensitive`, altrimenti due file che differiscono solo per caso collidono nella chiave dell'indice.
- Read-only assoluto: mai creare/scrivere/cancellare nei path analizzati; scritture solo su log/report/export.
- Priorità: correttezza > sicurezza > affidabilità > performance > estetica.
