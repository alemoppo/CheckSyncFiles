#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>

#include <atomic>
#include <array>
#include <chrono>
#include <cstdio>
#include <future>
#include <stdexcept>
#include <thread>

#include "Comparison/ScanMode.h"
#include "Comparison/SingleVerify.h"
#include "Comparison/ConcurrentComparer.h"
#include "Comparison/FileComparator.h"
#include "Comparison/HashPhase.h"
#include "Comparison/MatchTable.h"
#include "Errors.h"
#include "Export/CsvExporter.h"
#include "Export/JsonExporter.h"
#include "Filesystem/FileIndex.h"
#include "Filesystem/FileIndexSerializer.h"
#include "Filesystem/MftEnumerator.h"
#include "Filesystem/PathUtil.h"
#include "Filesystem/Win32Enumerator.h"
#include "Hashing/HashCache.h"
#include "Hashing/PartialRead.h"
#include "Hashing/Sha256.h"
#include "Hashing/HashUtil.h"
#include "Profiling/DirTiming.h"
#include "Profiling/HashProfile.h"
#include "ScanController.h"
#include "ScanOrchestrator.h"
#include "Session/SessionStore.h"
#include "TestHarness.h"
#include "TestTree.h"
#include "Threading/ThreadPool.h"
#include "Util/StrictNumbers.h"

#include "TestHelpers.h"

namespace fs = std::filesystem;
using namespace bv;
using namespace bv::testutil;

// ---------------------------------------------------------------------------
// PathUtil unit tests
// ---------------------------------------------------------------------------

TEST("pathutil: root normalization", [] {
    using bv::pathutil::NormalizeRoot;
    CHECK(NormalizeRoot(L"D:\\Backup\\") == L"D:\\Backup");
    CHECK(NormalizeRoot(L"D:\\Backup") == L"D:\\Backup");
    CHECK(NormalizeRoot(L"D:\\") == L"D:\\");
    CHECK(NormalizeRoot(L"\\\\NAS\\Backup\\") == L"\\\\NAS\\Backup");
    CHECK(NormalizeRoot(L"\\\\?\\C:\\x\\y\\") == L"C:\\x\\y");
    CHECK(NormalizeRoot(L"\\\\?\\UNC\\nas\\share\\") == L"\\\\nas\\share");
    CHECK(NormalizeRoot(L"") == L"");
});

TEST("pathutil: a bare drive names its root regardless of working directory", [] {
    CHECK(pathutil::AbsolutePath(L"D:") == L"D:\\");
    CHECK(pathutil::AbsolutePath(L"e:") == L"e:\\");
    const auto cwd = fs::current_path();
    if (cwd.root_name().wstring().size() == 2) {
        const auto drive = cwd.root_name().wstring();
        CHECK(pathutil::AbsolutePath(drive) == drive + L"\\");
        CHECK(pathutil::AbsolutePath(drive + L"child") == (cwd / L"child").wstring());
    }
});

TEST("pathutil: long path prefix (UNC aware)", [] {
    using bv::pathutil::AddLongPathPrefix;
    CHECK(AddLongPathPrefix(L"C:\\x") == L"\\\\?\\C:\\x");
    CHECK(AddLongPathPrefix(L"\\\\NAS\\share") == L"\\\\?\\UNC\\NAS\\share");
    CHECK(AddLongPathPrefix(L"\\\\?\\C:\\x") == L"\\\\?\\C:\\x");
    CHECK(AddLongPathPrefix(L"\\\\?\\UNC\\NAS\\share") == L"\\\\?\\UNC\\NAS\\share");
});

TEST("pathutil: join and make absolute", [] {
    using bv::pathutil::JoinRel;
    using bv::pathutil::MakeAbsolute;
    CHECK(JoinRel(L"", L"a") == L"a");
    CHECK(JoinRel(L"a", L"b") == L"a\\b");
    CHECK(MakeAbsolute(L"D:\\root", L"") == L"D:\\root");
    CHECK(MakeAbsolute(L"D:\\root", L"x\\y") == L"D:\\root\\x\\y");
});

TEST("pathutil: canonical containment and same-root identity", [] {
    using bv::pathutil::CanonicalForCompare;
    using bv::pathutil::FoldForCompare;
    using bv::pathutil::IsAtOrBelow;
    using bv::pathutil::SameRoot;
    const std::wstring dir = MakeTempDir();
    const std::wstring child = dir + L"\\missing\\leaf";
    CHECK(!CanonicalForCompare(dir).empty());
    CHECK(!CanonicalForCompare(child).empty());
    CHECK(FoldForCompare(CanonicalForCompare(dir)) ==
          FoldForCompare(CanonicalForCompare(dir + L"\\.")));
    CHECK(IsAtOrBelow(child, dir));
    CHECK(IsAtOrBelow(dir, dir + L"\\"));
    CHECK(!IsAtOrBelow(dir, child));
    CHECK(!IsAtOrBelow(dir + L"2", dir));
    CHECK(!IsAtOrBelow(L"", dir));
    CHECK(!IsAtOrBelow(dir, L""));
    CHECK(SameRoot(dir, dir + L"\\"));
    CHECK(!SameRoot(dir, child));
});

TEST("pathutil: case folding is ASCII + invariant", [] {
    using bv::pathutil::FoldForCompare;
    CHECK(FoldForCompare(L"Foto") == L"FOTO");
    CHECK(FoldForCompare(L"foto") == L"FOTO");
    CHECK(FoldForCompare(L"FoTo\\a.JpG") == L"FOTO\\A.JPG");
    CHECK(FoldForCompare(L"") == L"");
});

TEST("pathutil: session base name is prefix + timestamp without extension", [] {
    using bv::pathutil::MakeSessionBaseName;
    using bv::pathutil::MakeSessionBaseNameNow;
    using bv::pathutil::SanitizeFilePrefix;
    CHECK(SanitizeFilePrefix(L"D:\\Backup", 7) == L"D_Back");
    CHECK(SanitizeFilePrefix(L"", 7) == L"backup");
    CHECK(MakeSessionBaseName(L"D:\\Backup", 27, 9, 2026, 14, 5) ==
          L"D_Back_27_09_2026_14_05");
    CHECK(MakeSessionBaseName(L"", 1, 2, 2026, 3, 4) == L"backup_01_02_2026_03_04");
    // No extension and no forbidden filename characters survive.
    const std::wstring now = MakeSessionBaseNameNow(L"D:\\My|Docs*");
    CHECK(!now.empty());
    for (wchar_t c : now) {
        CHECK(c != L'<');
        CHECK(c != L'>');
        CHECK(c != L':');
        CHECK(c != L'"');
        CHECK(c != L'/');
        CHECK(c != L'\\');
        CHECK(c != L'|');
        CHECK(c != L'?');
        CHECK(c != L'*');
        CHECK(c != L' ');
        CHECK(c != L'.'); // no extension separator in a session base
    }
});
