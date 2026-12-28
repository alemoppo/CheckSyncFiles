#include "Session/SessionStore.h"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>

#include "Filesystem/AtomicOutput.h"
#include "Filesystem/PathUtil.h"
#include "Session/SessionJson.h"
#include "Session/SessionLogic.h"
#include "Util/Crc32.h"

namespace bv {
namespace session {

namespace fs = std::filesystem;

const char* SessionErrorName(SessionError e) {
    switch (e) {
        case SessionError::Ok: return "ok";
        case SessionError::IoError: return "io-error";
        case SessionError::CorruptHeader: return "corrupt-header";
        case SessionError::MagicMismatch: return "magic-mismatch";
        case SessionError::VersionMismatch: return "version-mismatch";
    }
    return "unknown";
}

std::wstring ContextPath(const std::wstring& base) { return base + kContextSuffix; }
std::wstring JournalPath(const std::wstring& base) { return base + kJournalSuffix; }
std::wstring PrevPath(const std::wstring& base) { return base + kContextSuffix + kPrevSuffix; }

// ---------------------------------------------------------------------------
// CRC32
// ---------------------------------------------------------------------------

uint32_t Crc32Init() { return 0xFFFFFFFFu; }

uint32_t Crc32Update(uint32_t crc, const void* data, size_t n) {
    return crc32::Update(crc, data, n);
}

uint32_t Crc32Final(uint32_t crc) { return crc ^ 0xFFFFFFFFu; }

static uint32_t Crc32Of(const void* data, size_t n) {
    return Crc32Final(Crc32Update(Crc32Init(), data, n));
}

// ---------------------------------------------------------------------------
// Little-endian binary helpers
// ---------------------------------------------------------------------------

namespace {

void PutU32(std::string& out, uint32_t v) {
    out.push_back(static_cast<char>(v & 0xFF));
    out.push_back(static_cast<char>((v >> 8) & 0xFF));
    out.push_back(static_cast<char>((v >> 16) & 0xFF));
    out.push_back(static_cast<char>((v >> 24) & 0xFF));
}

void PutU64(std::string& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}

struct Reader {
    const char* p = nullptr;
    size_t left = 0;
    bool ok = true;
    bool take(void* dst, size_t n) {
        if (left < n) {
            ok = false;
            return false;
        }
        memcpy(dst, p, n);
        p += n;
        left -= n;
        return true;
    }
    bool u32(uint32_t& v) {
        uint8_t b[4];
        if (!take(b, 4)) return false;
        v = static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8) |
            (static_cast<uint32_t>(b[2]) << 16) | (static_cast<uint32_t>(b[3]) << 24);
        return true;
    }
    bool u64(uint64_t& v) {
        uint8_t b[8];
        if (!take(b, 8)) return false;
        v = 0;
        for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(b[i]) << (8 * i);
        return true;
    }
    bool u8(uint8_t& v) {
        if (left < 1) {
            ok = false;
            return false;
        }
        v = static_cast<uint8_t>(*p);
        ++p;
        --left;
        return true;
    }
};

inline constexpr uint32_t kRecordMagic = 0x4A535642u; // "BVSJ" little-endian
inline constexpr size_t kRecordHeaderSize = 12;      // magic + payloadLen + crc

uint8_t StatusToU8(Status s) { return static_cast<uint8_t>(s); }

bool U8ToStatus(uint8_t v, Status& out) {
    switch (static_cast<Status>(v)) {
        case Status::Identical:
        case Status::Missing:
        case Status::Extra:
        case Status::SizeMismatch:
        case Status::ContentMismatch:
        case Status::IdenticalPartial:
        case Status::ContentMismatchPartial:
        case Status::ReadError:
        case Status::AccessDenied:
        case Status::ChangedDuringScan: out = static_cast<Status>(v); return true;
    }
    return false;
}

bool U8ToPattern(uint8_t v, PartialPattern& out) {
    if (v > static_cast<uint8_t>(PartialPattern::Random)) return false;
    out = static_cast<PartialPattern>(v);
    return true;
}

// Serializes one journal entry ( WITHOUT the record header) into `payload`.
void EncodePayload(const JournalEntry& e, std::string& payload) {
    const std::string path = pathutil::ToUtf8(e.relativePath);
    PutU32(payload, static_cast<uint32_t>(path.size()));
    payload += path;
    payload.push_back(static_cast<char>(StatusToU8(e.verdict)));
    uint8_t flags = 0;
    if (e.hasHashA) flags |= 0x01;
    if (e.hasHashB) flags |= 0x02;
    if (e.isDirectory) flags |= 0x04;
    if (e.versionA.usable()) flags |= 0x08;
    if (e.versionB.usable()) flags |= 0x10;
    payload.push_back(static_cast<char>(flags));
    payload.push_back(static_cast<char>(static_cast<uint8_t>(e.verifiedPattern)));
    PutU32(payload, static_cast<uint32_t>(static_cast<int32_t>(e.verifiedPercent)));
    PutU64(payload, e.sizeA);
    PutU64(payload, e.mtimeA);
    if (e.hasHashA) payload.append(reinterpret_cast<const char*>(e.hashA.data()), 32);
    PutU64(payload, e.sizeB);
    PutU64(payload, e.mtimeB);
    if (e.hasHashB) payload.append(reinterpret_cast<const char*>(e.hashB.data()), 32);
    const auto putVersion = [&](const FileVersion& v) {
        PutU32(payload, v.volume);
        PutU64(payload, v.fileId);
        PutU64(payload, v.changeTime);
    };
    if (flags & 0x08) putVersion(e.versionA);
    if (flags & 0x10) putVersion(e.versionB);
}

bool DecodePayload(const char* data, size_t n, JournalEntry& out) {
    Reader r{data, n, true};
    uint32_t pathLen = 0;
    if (!r.u32(pathLen)) return false;
    if (r.left < pathLen) return false;
    out.relativePath = pathutil::FromUtf8(std::string(r.p, pathLen));
    r.p += pathLen;
    r.left -= pathLen;
    uint8_t v = 0, flags = 0, pat = 0;
    uint32_t pct = 0;
    if (!r.u8(v) || !r.u8(flags) || !r.u8(pat) || !r.u32(pct)) return false;
    if (!U8ToStatus(v, out.verdict)) return false;
    if (!U8ToPattern(pat, out.verifiedPattern)) return false;
    out.verifiedPercent = static_cast<int>(static_cast<int32_t>(pct));
    out.hasHashA = (flags & 0x01) != 0;
    out.hasHashB = (flags & 0x02) != 0;
    out.isDirectory = (flags & 0x04) != 0;
    if (flags & ~0x1F) return false; // unknown flags: reject (forward-compat hook)
    if (!r.u64(out.sizeA) || !r.u64(out.mtimeA)) return false;
    if (out.hasHashA && !r.take(out.hashA.data(), 32)) return false;
    if (!r.u64(out.sizeB) || !r.u64(out.mtimeB)) return false;
    if (out.hasHashB && !r.take(out.hashB.data(), 32)) return false;
    const auto readVersion = [&](FileVersion& v) {
        return r.u32(v.volume) && r.u64(v.fileId) && r.u64(v.changeTime) && v.usable();
    };
    if ((flags & 0x08) && !readVersion(out.versionA)) return false;
    if ((flags & 0x10) && !readVersion(out.versionB)) return false;
    if (r.left != 0) return false; // trailing bytes: reject
    if (!out.hasHashA) out.hashA.fill(0);
    if (!out.hasHashB) out.hashB.fill(0);
    return true;
}

// Appends one framed record (header + payload) to `out`.
void EncodeRecord(const JournalEntry& e, std::string& out, uint64_t generation) {
    std::string payload;
    EncodePayload(e, payload);
    if (generation) PutU64(payload, generation);
    PutU32(out, kRecordMagic);
    PutU32(out, static_cast<uint32_t>(payload.size()));
    PutU32(out, Crc32Of(payload.data(), payload.size()));
    out += payload;
}

// ---------------------------------------------------------------------------
// File I/O helpers
// ---------------------------------------------------------------------------

bool ReadAll(const std::wstring& path, std::string& out, std::wstring& error) {
    std::ifstream f(fs::path(path), std::ios::binary);
    if (!f) {
        error = L"cannot open for reading: " + path;
        return false;
    }
    std::ostringstream ss;
    ss << f.rdbuf();
    if (f.bad()) {
        error = L"read failed: " + path;
        return false;
    }
    out = ss.str();
    return true;
}

// Ask Windows to persist the file before publishing its name.
bool FlushToDisk(const std::wstring& path, std::wstring& error) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD code;
    if (h == INVALID_HANDLE_VALUE) {
        code = GetLastError();
    } else {
        const bool ok = FlushFileBuffers(h) != FALSE;
        code = ok ? ERROR_SUCCESS : GetLastError();
        CloseHandle(h);
        if (ok) return true;
    }
    error = L"scrittura su disco non confermata (codice Windows " + std::to_wstring(code) +
            L"): " + path;
    return false;
}

bool WriteAtomic(const std::wstring& finalPath, const std::string& bytes,
                 bool keepPrev, std::wstring& error, bool exclusive = false) {
    AtomicOutput output(finalPath);
    output.stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!output.stream) {
        error = L"cannot open for writing: " + finalPath;
        return false;
    }
    std::error_code ec;
    if (keepPrev && fs::exists(finalPath, ec)) {
        const auto previous = finalPath + kPrevSuffix;
        AtomicOutput backup(previous);
        std::string prior;
        if (!ReadAll(finalPath, prior, error)) return false;
        backup.stream.write(prior.data(), static_cast<std::streamsize>(prior.size()));
        if (!backup.commit(error)) return false;
    }
    return output.commit(error, exclusive);
}

// ---------------------------------------------------------------------------
// Context JSON (de)serialization
// ---------------------------------------------------------------------------

const char* ModeToStr(ScanMode m) {
    switch (m) {
        case ScanMode::Presence: return "presence";
        case ScanMode::Size: return "size";
        case ScanMode::Content: return "content";
    }
    return "unknown";
}

bool StrToMode(const std::string& s, ScanMode& out) {
    if (s == "presence") {
        out = ScanMode::Presence;
        return true;
    }
    if (s == "size") {
        out = ScanMode::Size;
        return true;
    }
    if (s == "content") {
        out = ScanMode::Content;
        return true;
    }
    return false;
}

const char* PatternToStr(PartialPattern p) {
    switch (p) {
        case PartialPattern::Edges: return "edges";
        case PartialPattern::Center: return "center";
        case PartialPattern::Random: return "random";
    }
    return "unknown";
}

bool StrToPattern(const std::string& s, PartialPattern& out) {
    if (s == "edges") {
        out = PartialPattern::Edges;
        return true;
    }
    if (s == "center") {
        out = PartialPattern::Center;
        return true;
    }
    if (s == "random") {
        out = PartialPattern::Random;
        return true;
    }
    return false;
}

using json::Value;

void PutStats(Value& o, const Stats& st) {
    Value s = Value::MakeObject();
    auto set = [&](const char* k, uint64_t v) { (*s.obj)[k] = Value::Int((int64_t)v); };
    set("sourceFiles", st.sourceFiles);
    set("sourceDirs", st.sourceDirs);
    set("destFiles", st.destFiles);
    set("destDirs", st.destDirs);
    set("identicalFiles", st.identicalFiles);
    set("identicalDirs", st.identicalDirs);
    set("missingFiles", st.missingFiles);
    set("missingDirs", st.missingDirs);
    set("extraFiles", st.extraFiles);
    set("extraDirs", st.extraDirs);
    set("sizeMismatch", st.sizeMismatch);
    set("contentMismatch", st.contentMismatch);
    set("identicalPartialFiles", st.identicalPartialFiles);
    set("contentMismatchPartial", st.contentMismatchPartial);
    set("readErrors", st.readErrors);
    set("accessDenied", st.accessDenied);
    set("changedDuringScan", st.changedDuringScan);
    set("bytesSource", st.bytesSource);
    set("bytesDest", st.bytesDest);
    (*o.obj)["stats"] = s;
}

bool GetStats(const Value* v, Stats& out, std::string& detail) {
    if (!v || v->type != Value::Type::Object) {
        detail = "missing stats object";
        return false;
    }
    auto get = [&](const char* k, uint64_t& dst) {
        const Value* f = v->find(k);
        if (!f || f->type != Value::Type::Int || f->integer < 0) return false;
        dst = (uint64_t)f->integer;
        return true;
    };
    // All-or-nothing: a half-present stats block is corruption, not defaults.
    Stats tmp;
    if (!get("sourceFiles", tmp.sourceFiles) || !get("sourceDirs", tmp.sourceDirs) ||
        !get("destFiles", tmp.destFiles) || !get("destDirs", tmp.destDirs) ||
        !get("identicalFiles", tmp.identicalFiles) || !get("identicalDirs", tmp.identicalDirs) ||
        !get("missingFiles", tmp.missingFiles) || !get("missingDirs", tmp.missingDirs) ||
        !get("extraFiles", tmp.extraFiles) || !get("extraDirs", tmp.extraDirs) ||
        !get("sizeMismatch", tmp.sizeMismatch) || !get("contentMismatch", tmp.contentMismatch) ||
        !get("identicalPartialFiles", tmp.identicalPartialFiles) ||
        !get("contentMismatchPartial", tmp.contentMismatchPartial) ||
        !get("readErrors", tmp.readErrors) || !get("accessDenied", tmp.accessDenied) ||
        !get("changedDuringScan", tmp.changedDuringScan) || !get("bytesSource", tmp.bytesSource) ||
        !get("bytesDest", tmp.bytesDest)) {
        detail = "incomplete stats block";
        return false;
    }
    out = tmp;
    return true;
}

// Required header fields: missing or wrong-typed is corruption (never a
// default). Every unchecked Value::find() dereference used to be a null crash
// on hand-written or truncated-but-valid JSON; all reads go through here.
bool GetNonNegInt(const Value* obj, const char* key, int64_t& out) {
    if (!obj || obj->type != Value::Type::Object) return false;
    const Value* v = obj->find(key);
    if (!v || v->type != Value::Type::Int || v->integer < 0) return false;
    out = v->integer;
    return true;
}

bool GetBool(const Value* obj, const char* key, bool& out) {
    if (!obj || obj->type != Value::Type::Object) return false;
    const Value* v = obj->find(key);
    if (!v || v->type != Value::Type::Bool) return false;
    out = v->boolean;
    return true;
}

std::string BuildContext(const ScanSession& s, const std::string& journalName,
                         uint64_t journalRecords, uint64_t journalBytes, uint32_t journalCrc,
                         uint64_t generation) {
    Value root = Value::MakeObject();
    auto& o = *root.obj;
    o["magic"] = Value::String("BVSS");
    o["schema"] = Value::Int(generation ? kSchemaVersion : s.schemaVersion);
    o["sessionId"] = Value::String(s.sessionId);
    if (generation) o["journalGeneration"] = Value::Int(static_cast<int64_t>(generation));
    o["createdAt"] = Value::Int((int64_t)s.createdAtUnix);
    o["sourceA"] = Value::String(pathutil::ToUtf8(s.sourceA));
    o["sourceB"] = Value::String(pathutil::ToUtf8(s.sourceB));
    if (!s.sourceSnapshot.empty())
        o["sourceSnapshot"] = Value::String(pathutil::ToUtf8(s.sourceSnapshot));
    Value set = Value::MakeObject();
    (*set.obj)["mode"] = Value::String(ModeToStr(s.settings.mode));
    (*set.obj)["caseSensitive"] = Value::Bool(s.settings.caseSensitive);
    (*set.obj)["backend"] = Value::String(s.settings.backend);
    Value ver = Value::MakeObject();
    (*ver.obj)["requested"] = Value::Int(s.settings.verify.percentRequested);
    (*ver.obj)["effective"] = Value::Int(s.settings.verify.percentEffective);
    (*ver.obj)["pattern"] = Value::String(PatternToStr(s.settings.verify.pattern));
    (*ver.obj)["random"] = Value::Bool(s.settings.verify.patternRandom);
    (*set.obj)["verify"] = ver;
    (*set.obj)["hashThreads"] = Value::Int((int64_t)s.settings.hashThreads);
    o["settings"] = set;
    o["state"] = Value::String(SessionStateName(s.state));
    auto side = [](const SideProgress& p) {
        Value v = Value::MakeObject();
        (*v.obj)["files"] = Value::Int((int64_t)p.files);
        (*v.obj)["dirs"] = Value::Int((int64_t)p.dirs);
        (*v.obj)["bytes"] = Value::Int((int64_t)p.bytes);
        return v;
    };
    o["progressA"] = side(s.progressA);
    o["progressB"] = side(s.progressB);
    PutStats(root, s.stats);
    Value cp = Value::MakeObject();
    (*cp.obj)["seq"] = Value::Int((int64_t)s.checkpoint.seq);
    (*cp.obj)["at"] = Value::Int((int64_t)s.checkpoint.atUnix);
    o["checkpoint"] = cp;
    o["runMillis"] = Value::Int((int64_t)s.runMillis);
    Value j = Value::MakeObject();
    (*j.obj)["file"] = Value::String(journalName);
    (*j.obj)["records"] = Value::Int((int64_t)journalRecords);
    (*j.obj)["bytes"] = Value::Int((int64_t)journalBytes);
    (*j.obj)["crc32"] = Value::Int((int64_t)journalCrc);
    o["journal"] = j;
    return json::Write(root);
}

bool ParseSide(const Value* v, SideProgress& out, const char* what, std::string& detail) {
    if (!v || v->type != Value::Type::Object) {
        detail = std::string("missing ") + what;
        return false;
    }
    const Value* f = v->find("files");
    const Value* d = v->find("dirs");
    const Value* b = v->find("bytes");
    if (!f || !d || !b || f->type != Value::Type::Int || d->type != Value::Type::Int ||
        b->type != Value::Type::Int || f->integer < 0 || d->integer < 0 || b->integer < 0) {
        detail = std::string("incomplete ") + what;
        return false;
    }
    out.files = (uint64_t)f->integer;
    out.dirs = (uint64_t)d->integer;
    out.bytes = (uint64_t)b->integer;
    return true;
}

// Parses the context JSON into `out` (journal rows are NOT filled here).
// Returns false with `error` set to CorruptHeader/MagicMismatch/VersionMismatch.
bool ParseContext(const std::string& text, ScanSession& out, SessionError& error,
                  std::string& detail, uint64_t& journalRecords, uint64_t& journalBytes,
                  uint32_t& journalCrc) {
    Value root;
    std::string perr;
    if (!json::Parse(text, root, perr) || root.type != Value::Type::Object) {
        error = SessionError::CorruptHeader;
        detail = "invalid JSON: " + perr;
        return false;
    }
    const Value* magic = root.find("magic");
    if (!magic || magic->type != Value::Type::String) {
        error = SessionError::CorruptHeader;
        detail = "missing magic";
        return false;
    }
    if (magic->str != "BVSS") {
        error = SessionError::MagicMismatch;
        detail = "magic is '" + magic->str + "', not 'BVSS'";
        return false;
    }
    const Value* schema = root.find("schema");
    if (!schema || schema->type != Value::Type::Int) {
        error = SessionError::CorruptHeader;
        detail = "missing schema";
        return false;
    }
    if (schema->integer < 1) {
        error = SessionError::CorruptHeader;
        detail = "invalid schema version 0";
        return false;
    }
    if (schema->integer > (int64_t)kSchemaVersion) {
        error = SessionError::VersionMismatch;
        detail = "schema " + std::to_string(schema->integer) + " newer than supported " +
                 std::to_string(kSchemaVersion);
        return false;
    }
    ScanSession s;
    s.schemaVersion = (uint32_t)schema->integer;
    if (s.schemaVersion >= 3) {
        int64_t gen = 0;
        if (!GetNonNegInt(&root, "journalGeneration", gen) || gen == 0) {
            error = SessionError::CorruptHeader;
            detail = "invalid journal generation";
            return false;
        }
        s.journalGeneration = static_cast<uint64_t>(gen);
    }
    s.sessionId = root.find("sessionId") ? root.find("sessionId")->asString() : "";
    int64_t createdAt = 0;
    if (!GetNonNegInt(&root, "createdAt", createdAt)) {
        error = SessionError::CorruptHeader;
        detail = "missing/invalid createdAt";
        return false;
    }
    s.createdAtUnix = (uint64_t)createdAt;
    if (s.sessionId.empty()) {
        error = SessionError::CorruptHeader;
        detail = "missing sessionId";
        return false;
    }
    // Required fields: the key must exist and hold a string (an empty value
    // stays valid -- offline sessions legitimately record an empty sourceA).
    // Anything else is corruption, never a silent default.
    const Value* sA = root.find("sourceA");
    const Value* sB = root.find("sourceB");
    if (!sA || sA->type != Value::Type::String || !sB || sB->type != Value::Type::String) {
        error = SessionError::CorruptHeader;
        detail = "missing/invalid sourceA/sourceB";
        return false;
    }
    s.sourceA = pathutil::FromUtf8(sA->str);
    s.sourceB = pathutil::FromUtf8(sB->str);
    if (const Value* snapshot = root.find("sourceSnapshot")) {
        if (snapshot->type != Value::Type::String) {
            error = SessionError::CorruptHeader;
            detail = "invalid sourceSnapshot";
            return false;
        }
        s.sourceSnapshot = pathutil::FromUtf8(snapshot->str);
    }
    const Value* set = root.find("settings");
    if (!set || set->type != Value::Type::Object) {
        error = SessionError::CorruptHeader;
        detail = "missing settings";
        return false;
    }
    if (!StrToMode(set->find("mode") ? set->find("mode")->asString() : "", s.settings.mode)) {
        error = SessionError::CorruptHeader;
        detail = "bad settings.mode";
        return false;
    }
    if (!GetBool(set, "caseSensitive", s.settings.caseSensitive)) {
        error = SessionError::CorruptHeader;
        detail = "missing/invalid settings.caseSensitive";
        return false;
    }
    s.settings.backend = set->find("backend") ? set->find("backend")->asString() : "";
    if (s.settings.backend.empty()) {
        error = SessionError::CorruptHeader;
        detail = "missing settings.backend";
        return false;
    }
    const Value* ver = set->find("verify");
    if (!ver || ver->type != Value::Type::Object ||
        !StrToPattern(ver->find("pattern") ? ver->find("pattern")->asString() : "",
                      s.settings.verify.pattern)) {
        error = SessionError::CorruptHeader;
        detail = "bad settings.verify";
        return false;
    }
    int64_t requested = 0, effective = 0, threads = 0;
    if (!GetNonNegInt(ver, "requested", requested) ||
        !GetNonNegInt(ver, "effective", effective) ||
        !GetBool(ver, "random", s.settings.verify.patternRandom) ||
        !GetNonNegInt(set, "hashThreads", threads)) {
        error = SessionError::CorruptHeader;
        detail = "missing/invalid settings.verify";
        return false;
    }
    if (requested > 100 || effective > 100) {
        error = SessionError::CorruptHeader;
        detail = "out of range settings.verify";
        return false;
    }
    if (threads > 4096) {
        error = SessionError::CorruptHeader;
        detail = "out of range settings.hashThreads";
        return false;
    }
    s.settings.verify.percentRequested = (int)requested;
    s.settings.verify.percentEffective = (int)effective;
    s.settings.hashThreads = (unsigned)threads;
    const std::string stName = root.find("state") ? root.find("state")->asString() : "";
    if (stName == "in_progress") s.state = SessionState::InProgress;
    else if (stName == "checkpointed") s.state = SessionState::Checkpointed;
    else if (stName == "interrupted") s.state = SessionState::Interrupted;
    else if (stName == "completed") s.state = SessionState::Completed;
    else {
        error = SessionError::CorruptHeader;
        detail = "bad state '" + stName + "'";
        return false;
    }
    if (!ParseSide(root.find("progressA"), s.progressA, "progressA", detail) ||
        !ParseSide(root.find("progressB"), s.progressB, "progressB", detail)) {
        error = SessionError::CorruptHeader;
        return false;
    }
    if (!GetStats(root.find("stats"), s.stats, detail)) {
        error = SessionError::CorruptHeader;
        return false;
    }
    const Value* cp = root.find("checkpoint");
    if (!cp || cp->type != Value::Type::Object) {
        error = SessionError::CorruptHeader;
        detail = "missing checkpoint";
        return false;
    }
    int64_t seq = 0, at = 0;
    if (!GetNonNegInt(cp, "seq", seq) || !GetNonNegInt(cp, "at", at)) {
        error = SessionError::CorruptHeader;
        detail = "missing/invalid checkpoint";
        return false;
    }
    s.checkpoint.seq = (uint64_t)seq;
    s.checkpoint.atUnix = (uint64_t)at;
    // Optional (defaults to 0): sessions written before runMillis existed.
    s.runMillis = 0;
    if (const Value* rm = root.find("runMillis")) {
        // 10 years in milliseconds: wall time beyond this is not a real run.
        constexpr int64_t kMaxRunMillis = 10LL * 365 * 24 * 3600 * 1000;
        if (rm->type != Value::Type::Int || rm->integer < 0 ||
            rm->integer > kMaxRunMillis) {
            error = SessionError::CorruptHeader;
            detail = (rm->type == Value::Type::Int) ? "out of range runMillis"
                                                    : "bad runMillis";
            return false;
        }
        s.runMillis = (uint64_t)rm->integer;
    }
    const Value* j = root.find("journal");
    if (!j || j->type != Value::Type::Object) {
        error = SessionError::CorruptHeader;
        detail = "missing journal trailer";
        return false;
    }
    const Value* rec = j->find("records");
    const Value* byt = j->find("bytes");
    const Value* crc = j->find("crc32");
    if (!rec || !byt || !crc || rec->type != Value::Type::Int || byt->type != Value::Type::Int ||
        crc->type != Value::Type::Int || rec->integer < 0 || byt->integer < 0 ||
        crc->integer < 0 || crc->integer > 0xFFFFFFFFLL) {
        error = SessionError::CorruptHeader;
        detail = "bad journal trailer";
        return false;
    }
    journalRecords = (uint64_t)rec->integer;
    journalBytes = (uint64_t)byt->integer;
    journalCrc = (uint32_t)crc->integer;
    out = s;
    error = SessionError::Ok;
    return true;
}

std::string JournalFileName(const std::wstring& basePath) {
    const std::wstring full = JournalPath(basePath);
    const size_t pos = full.find_last_of(L"\\/");
    const std::wstring name = (pos == std::wstring::npos) ? full : full.substr(pos + 1);
    return pathutil::ToUtf8(name);
}

// Loads and parses the context header only (main file, else .prev with
// fellBackToPrev), without touching the journal file. Shared by LoadSession,
// PeekSessionHeader and ReadTrailer. On failure r carries the error and the
// trailer outs are untouched; r.ok is left for the caller.
bool LoadContextOnly(const std::wstring& basePath, ScanSession& sess, uint64_t& declRecords,
                     uint64_t& declBytes, uint32_t& declCrc, LoadOutcome& r) {
    std::string ctxText;
    std::wstring ioErr;
    const bool haveMain = ReadAll(ContextPath(basePath), ctxText, ioErr);
    if (!haveMain) {
        if (!ReadAll(PrevPath(basePath), ctxText, ioErr)) {
            r.error = SessionError::IoError;
            r.detail = "no context file";
            return false;
        }
        r.fellBackToPrev = true;
    }
    SessionError cerr = SessionError::Ok;
    std::string cdetail;
    if (!ParseContext(ctxText, sess, cerr, cdetail, declRecords, declBytes, declCrc)) {
        if (!haveMain || !ReadAll(PrevPath(basePath), ctxText, ioErr)) {
            r.error = cerr;
            r.detail = cdetail;
            return false;
        }
        if (!ParseContext(ctxText, sess, cerr, cdetail, declRecords, declBytes, declCrc)) {
            r.error = cerr;
            r.detail = cdetail;
            return false;
        }
        r.fellBackToPrev = true;
    }
    r.error = SessionError::Ok;
    return true;
}

// Reads only the context trailer (declared record count, byte size, CRC)
// without touching the journal file. Append only to this run's current context.
bool ReadTrailer(const std::wstring& basePath, const ScanSession& expected,
                 uint64_t& records, uint64_t& bytes,
                 uint32_t& crc, uint64_t& generation, std::wstring& error) {
    ScanSession dummy;
    LoadOutcome o;
    uint64_t rec = 0, byt = 0;
    uint32_t c = 0;
    if (!LoadContextOnly(basePath, dummy, rec, byt, c, o)) {
        error = (o.error == SessionError::IoError) ? L"append: cannot load existing session"
                                                   : L"append: existing context unreadable";
        return false;
    }
    if (o.fellBackToPrev || dummy.sessionId != expected.sessionId ||
        dummy.schemaVersion != expected.schemaVersion ||
        dummy.sourceA != expected.sourceA || dummy.sourceB != expected.sourceB ||
        dummy.sourceSnapshot != expected.sourceSnapshot ||
        !CheckResumeCompatible(dummy.settings, expected.settings).compatible) {
        error = L"Il checkpoint è cambiato: aggiornamento del journal annullato.";
        return false;
    }
    records = rec;
    generation = dummy.journalGeneration;
    bytes = byt;
    crc = c;
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

std::wstring StripSessionSuffix(std::wstring path) {
    constexpr wchar_t kSuffix[] = L".bvss";
    constexpr size_t kLen = sizeof(kSuffix) / sizeof(wchar_t) - 1;
    if (path.size() > kLen &&
        CompareStringOrdinal(path.data() + path.size() - kLen, static_cast<int>(kLen),
                             kSuffix, static_cast<int>(kLen), TRUE) == CSTR_EQUAL)
        path.resize(path.size() - kLen);
    return path;
}

bool SaveSession(const std::wstring& basePath, const ScanSession& session, std::wstring& error) {
    uint64_t nonce = 0;
    if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&nonce), sizeof nonce,
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0 || !(nonce & INT64_MAX)) {
        error = L"Impossibile generare l'identificativo del journal.";
        return false;
    }
    // Explicit legacy round trips keep their original wire format. New scans
    // always start from a fresh ScanSession with the current schema.
    const uint64_t generation = session.schemaVersion >= 3 ? nonce & INT64_MAX : 0;
    const auto path = JournalPath(basePath);
    AtomicOutput journal(path);
    uint32_t crc = Crc32Init();
    uint64_t bytes = 0;
    std::string record;
    for (const auto& e : session.journal) {
        record.clear();
        EncodeRecord(e, record, generation);
        journal.stream.write(record.data(), static_cast<std::streamsize>(record.size()));
        if (!journal.stream) {
            error = L"Scrittura journal fallita: " + path;
            return false;
        }
        crc = Crc32Update(crc, record.data(), record.size());
        bytes += record.size();
    }
    const std::string ctx = BuildContext(session, JournalFileName(basePath),
                                         session.journal.size(), bytes, Crc32Final(crc), generation);
    const auto backup = path + L"." + std::to_wstring(nonce) + L".bak";
    if (!journal.commit(error, false, backup)) return false;
    if (!WriteAtomic(ContextPath(basePath), ctx, true, error)) {
        if (!MoveFileExW(backup.c_str(), path.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) &&
            GetLastError() != ERROR_FILE_NOT_FOUND)
            error += L"; journal precedente: " + backup;
        return false;
    }
    DeleteFileW(backup.c_str());
    return true;
}

bool CopySession(const std::wstring& from, const std::wstring& to, std::wstring& error) {
    ScanSession context;
    uint64_t records = 0, bytes = 0;
    uint32_t crc = 0;
    LoadOutcome outcome;
    if (!LoadContextOnly(from, context, records, bytes, crc, outcome) ||
        outcome.fellBackToPrev) {
        error = L"contesto del checkpoint non disponibile";
        return false;
    }
    const std::wstring journal = JournalPath(to);
    const std::wstring tmp = journal + L"." + pathutil::FromUtf8(GenerateSessionId()) + L".tmp";
    if (!CopyFileW(JournalPath(from).c_str(), tmp.c_str(), TRUE)) {
        error = L"impossibile copiare il journal in: " + journal;
        return false;
    }
    std::error_code ec;
    if (fs::file_size(fs::path(tmp), ec) != bytes || ec) {
        DeleteFileW(tmp.c_str());
        error = L"dimensione del journal copiato non valida: " + journal;
        return false;
    }
    if (!FlushToDisk(tmp, error)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    if (!MoveFileExW(tmp.c_str(), journal.c_str(), MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        error = L"impossibile pubblicare il journal (verificare spazio e nome): " + journal;
        return false;
    }
    const auto text = BuildContext(context, JournalFileName(to), records, bytes, crc,
                                   context.journalGeneration);
    if (!WriteAtomic(ContextPath(to), text, false, error, true)) {
        DeleteFileW(journal.c_str());
        return false;
    }
    error.clear();
    return true;
}

bool AppendJournal(const std::wstring& basePath, const ScanSession& contextSession,
                   const std::vector<JournalEntry>& entries, std::wstring& error) {
    uint64_t declRecords = 0, declBytes = 0;
    uint32_t declCrc = 0;
    uint64_t generation = 0;
    if (!ReadTrailer(basePath, contextSession, declRecords, declBytes, declCrc, generation, error))
        return false;

    std::string addition;
    for (const auto& e : entries) EncodeRecord(e, addition, generation);

    // Reconcile the file size with the trailer WITHOUT reading the journal:
    // any byte past declBytes is an orphaned tail of this run's own earlier
    // append (see the contract on the declaration), still present in `entries`.
    const std::wstring jpath = JournalPath(basePath);
    std::error_code ec;
    const uint64_t actualSize = fs::file_size(fs::path(jpath), ec);
    const bool missing = ec == std::errc::no_such_file_or_directory;
    if (ec) {
        // A missing journal is coherent only when nothing was ever declared.
        if (!missing || declRecords != 0 || declBytes != 0 || !addition.empty()) {
            error = L"impossibile verificare il journal: " + jpath;
            return false;
        }
    } else if (actualSize < declBytes) {
        error = L"append: journal shorter than declared, data lost";
        return false;
    } else if (actualSize > declBytes) {
        const uint64_t tail = actualSize - declBytes;
        if (addition.empty()) {
            error = L"append: orphaned journal tail with no pending rows";
            return false;
        }
        if (tail > addition.size()) {
            error = L"append: orphaned journal tail longer than pending rows";
            return false;
        }
        // Compare the orphan against the prefix of `addition` (tail bytes
        // only, never the whole journal).
        std::ifstream f(fs::path(jpath), std::ios::binary);
        std::string orphan(static_cast<size_t>(tail), '\0');
        bool tailOk = static_cast<bool>(f);
        if (tailOk) {
            f.seekg(static_cast<std::streamoff>(declBytes));
            f.read(orphan.data(), static_cast<std::streamsize>(tail));
            tailOk = static_cast<bool>(f) && static_cast<uint64_t>(f.gcount()) == tail &&
                     memcmp(orphan.data(), addition.data(), static_cast<size_t>(tail)) == 0;
        }
        if (!tailOk) {
            error = L"append: orphan tail does not match pending rows";
            return false;
        }
        // Truncate away the orphan, then append the full addition below. A
        // crash between the two leaves a torn tail, which the loader drops.
        std::error_code tec;
        fs::resize_file(fs::path(jpath), static_cast<uintmax_t>(declBytes), tec);
        if (tec) {
            error = L"append: cannot truncate orphaned journal tail";
            return false;
        }
    }

    if (!addition.empty()) {
        std::ofstream f(fs::path(jpath), std::ios::binary | std::ios::app);
        if (!f) {
            error = L"cannot open journal for append: " + jpath;
            return false;
        }
        f.write(addition.data(), static_cast<std::streamsize>(addition.size()));
        f.close();
        if (!f) {
            error = L"journal append failed: " + jpath;
            return false;
        }
    }
    if (!missing && !FlushToDisk(jpath, error)) return false;
    // Continue the stored CRC without re-reading the old bytes: Final ^
    // 0xFFFFFFFF restores the internal CRC state (see the CRC32 test).
    const uint64_t newRecords = declRecords + entries.size();
    const uint64_t newBytes = declBytes + addition.size();
    const uint32_t newCrc =
        Crc32Final(Crc32Update(declCrc ^ 0xFFFFFFFFu, addition.data(), addition.size()));
    const std::string newCtx = BuildContext(contextSession, JournalFileName(basePath), newRecords,
                                            newBytes, newCrc, generation);
    return WriteAtomic(ContextPath(basePath), newCtx, true, error);
}

LoadOutcome PeekSessionHeader(const std::wstring& basePath, ScanSession& out) {
    LoadOutcome r;
    ScanSession sess;
    uint64_t declRecords = 0, declBytes = 0;
    uint32_t declCrc = 0;
    if (!LoadContextOnly(basePath, sess, declRecords, declBytes, declCrc, r)) return r;
    out = std::move(sess); // ParseContext never fills the journal: always empty
    r.ok = true;
    return r;
}

LoadOutcome LoadSession(const std::wstring& basePath, ScanSession& out) {
    LoadOutcome r;
    uint64_t declRecords = 0, declBytes = 0;
    uint32_t declCrc = 0;
    ScanSession sess;
    if (!LoadContextOnly(basePath, sess, declRecords, declBytes, declCrc, r)) return r;
    // Stream records and verify the declared prefix in the same pass.
    std::ifstream journal(fs::path(JournalPath(basePath)), std::ios::binary);
    if (!journal) {
        if (declRecords == 0 && declBytes == 0) {
            out = sess; // fresh session, journal not yet created
            r.ok = true;
            return r;
        }
        r.ok = true; // context valid: report the missing tail, keep going
        r.journalTruncated = true;
        r.detail = "journal file missing";
        out = sess;
        return r;
    }
    uint64_t off = 0;
    uint32_t running = Crc32Init();
    bool tailBad = false;
    bool mismatch = declRecords == 0 && (declBytes != 0 || declCrc != 0);
    std::string payload;
    while (!mismatch && journal.peek() != EOF) {
        char header[kRecordHeaderSize];
        if (!journal.read(header, sizeof header)) {
            tailBad = true; // partial header: crash mid-append
            break;
        }
        Reader h{header, sizeof header, true};
        uint32_t magic = 0, len = 0, crc = 0;
        h.u32(magic);
        h.u32(len);
        h.u32(crc);
        if (!h.ok || magic != kRecordMagic || len > 1024 * 1024) {
            tailBad = true;
            break;
        }
        payload.resize(len);
        if (!journal.read(payload.data(), len) || Crc32Of(payload.data(), len) != crc) {
            tailBad = true;
            break;
        }
        size_t body = len;
        if (sess.journalGeneration) {
            if (body < 8) { mismatch = true; break; }
            body -= 8;
            Reader tag{payload.data() + body, 8, true};
            uint64_t generation = 0;
            if (!tag.u64(generation) || generation != sess.journalGeneration) {
                mismatch = true;
                break;
            }
        }
        JournalEntry e;
        if (!DecodePayload(payload.data(), body, e)) {
            tailBad = true;
            break;
        }
        running = Crc32Update(running, header, sizeof header);
        running = Crc32Update(running, payload.data(), len);
        sess.journal.push_back(std::move(e));
        off += kRecordHeaderSize + len;
        if (sess.journal.size() == declRecords)
            mismatch = off != declBytes || Crc32Final(running) != declCrc;
    }
    // Legacy records have no generation. Trust only a complete, verified prefix.
    if (!sess.journalGeneration) {
        if (sess.journal.size() < declRecords) mismatch = true;
        if (sess.journal.size() > declRecords) {
            sess.journal.resize(static_cast<size_t>(declRecords));
            tailBad = true;
        }
    }
    if (mismatch) sess.journal.clear();
    r.journalRecovered = sess.journal.size();
    // Cross-check against the trailer: fewer valid rows than declared, a bad
    // tail, or a CRC mismatch over the declared prefix all mean truncation.
    // (Valid extras beyond the declared count are kept: they are finalized
    // rows written before a context-save crash.)
    if (mismatch) {
        r.journalTruncated = true;
        r.detail = "journal/context mismatch: full recheck required";
    } else if (tailBad || journal.bad() || r.journalRecovered < declRecords) {
        r.journalTruncated = true;
        r.detail = "journal tail damaged or incomplete";
    } else if (r.journalRecovered > declRecords) {
        r.detail = "journal holds records newer than the context";
    }
    out = std::move(sess);
    r.ok = true;
    return r;
}

} // namespace session
} // namespace bv
