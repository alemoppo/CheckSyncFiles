#include "Hashing/HashCache.h"

#include <cstdint>
#include <fstream>
#include <filesystem>
#include <mutex>

#include "Filesystem/AtomicOutput.h"
#include "Filesystem/PathUtil.h"
#include "Util/Crc32.h"

namespace bv {
namespace hashing {

namespace {

constexpr uint32_t kMagic = 0x43485642; // "BVHC"
// v3 adds the file version to each key and a CRC32 trailer.
constexpr uint32_t kCacheVersion = 3;

// Sanity bound for a corrupt cache so a garbage length cannot cause a huge
// allocation (64 MiB worth of keys is already an enormous cache).
constexpr uint64_t kMaxKeyLen = 1ull << 26;
constexpr uint64_t kMaxEntries = 1ull << 30;

} // namespace

std::string HashCache::MakeKey(const std::wstring& absPath, uint64_t size, uint64_t mtime,
                               int effPercent, PartialPattern effPattern,
                               const FileVersion& version) {
    // A full read always keys as 100/Edges, whatever pattern came with it:
    // this normalization lives HERE (not only at callers) so no call path
    // can accidentally fork the full-read key space.
    if (effPercent == 100) effPattern = PartialPattern::Edges;
    std::string k = pathutil::ToUtf8(absPath);
    k += '\x01';
    k += std::to_string(size);
    k += '\x01';
    k += std::to_string(mtime);
    k += '\x01';
    k += std::to_string(effPercent);
    k += '\x01';
    k += std::to_string(static_cast<int>(effPattern));
    // Fixed-width fields, little-endian on Windows. Do not serialize padding.
    k.append(reinterpret_cast<const char*>(&version.volume), sizeof version.volume);
    k.append(reinterpret_cast<const char*>(&version.fileId), sizeof version.fileId);
    k.append(reinterpret_cast<const char*>(&version.changeTime), sizeof version.changeTime);
    return k;
}

HashCache::HashCache(const std::wstring& filePath, std::wstring& error) {
    filePath_ = pathutil::ToUtf8(filePath);

    std::ifstream in(pathutil::AddLongPathPrefix(filePath).c_str(), std::ios::binary);
    if (!in) {
        std::error_code ec;
        if (std::filesystem::exists(std::filesystem::path(filePath), ec) || ec)
            error = L"Cache non accessibile, file preservato: " + filePath;
        else error.clear();
        return;
    }

    uint32_t magic = 0;
    uint32_t version = 0;
    in.read(reinterpret_cast<char*>(&magic), 4);
    in.read(reinterpret_cast<char*>(&version), 4);
    uint64_t count = 0;
    in.read(reinterpret_cast<char*>(&count), 8);
    if (in && magic == kMagic && (version == 1 || version == 2)) {
        error.clear(); // legacy entries have no version evidence, rebuild on first use
        return;
    }
    if (!in || magic != kMagic || version != kCacheVersion || count > kMaxEntries) {
        error = L"Cache non riconosciuta, file preservato: " + filePath;
        return;
    }

    uint32_t crc = 0xFFFFFFFFu;
    bool corrupt = false;
    for (uint64_t i = 0; i < count; ++i) {
        uint64_t keyLen = 0;
        in.read(reinterpret_cast<char*>(&keyLen), 8);
        if (!in || keyLen > kMaxKeyLen) {
            corrupt = true;
            break;
        }
        std::string key(static_cast<size_t>(keyLen), '\0');
        in.read(key.data(), static_cast<std::streamsize>(keyLen));
        std::array<uint8_t, 32> digest{};
        in.read(reinterpret_cast<char*>(digest.data()), static_cast<std::streamsize>(digest.size()));
        if (!in) {
            corrupt = true;
            break;
        }
        crc = crc32::Update(crc, &keyLen, sizeof keyLen);
        crc = crc32::Update(crc, key.data(), key.size());
        crc = crc32::Update(crc, digest.data(), digest.size());
        map_[std::move(key)] = digest;
    }
    uint32_t stored = 0;
    in.read(reinterpret_cast<char*>(&stored), sizeof stored);
    if (corrupt || !in || stored != (crc ^ 0xFFFFFFFFu) || in.peek() != EOF) {
        map_.clear();
        error = L"Cache danneggiata, file preservato: " + filePath;
    } else {
        error.clear();
    }
}

bool HashCache::Lookup(const std::wstring& absPath, uint64_t size, uint64_t mtime,
                       std::array<uint8_t, 32>& digest, int effPercent,
                       PartialPattern effPattern, const FileVersion& version) const {
    const auto key = MakeKey(absPath, size, mtime, effPercent, effPattern, version);
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = map_.find(key);
    if (it == map_.end()) return false;
    digest = it->second;
    return true;
}

void HashCache::Store(const std::wstring& absPath, uint64_t size, uint64_t mtime,
                      const std::array<uint8_t, 32>& digest, int effPercent,
                      PartialPattern effPattern, const FileVersion& version) {
    auto key = MakeKey(absPath, size, mtime, effPercent, effPattern, version);
    std::lock_guard<std::mutex> lock(mutex_);
    map_[std::move(key)] = digest;
    dirty_ = true;
}

size_t HashCache::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return map_.size();
}

bool HashCache::Save(std::wstring& error) const {
    std::lock_guard<std::mutex> lock(mutex_);
    AtomicOutput output(pathutil::FromUtf8(filePath_));
    auto& out = output.stream;
    if (!out) {
        error = L"impossibile scrivere la cache hash: " + pathutil::FromUtf8(filePath_);
        return false;
    }

    out.write(reinterpret_cast<const char*>(&kMagic), 4);
    out.write(reinterpret_cast<const char*>(&kCacheVersion), 4);
    const uint64_t count = map_.size();
    out.write(reinterpret_cast<const char*>(&count), 8);
    uint32_t crc = 0xFFFFFFFFu;
    for (const auto& kv : map_) {
        const uint64_t keyLen = kv.first.size();
        crc = crc32::Update(crc, &keyLen, sizeof keyLen);
        crc = crc32::Update(crc, kv.first.data(), kv.first.size());
        crc = crc32::Update(crc, kv.second.data(), kv.second.size());
        out.write(reinterpret_cast<const char*>(&keyLen), 8);
        out.write(kv.first.data(), static_cast<std::streamsize>(keyLen));
        out.write(reinterpret_cast<const char*>(kv.second.data()),
                  static_cast<std::streamsize>(kv.second.size()));
        if (!out.good()) {
            error = L"errore di scrittura della cache hash";
            return false;
        }
    }
    crc ^= 0xFFFFFFFFu;
    out.write(reinterpret_cast<const char*>(&crc), sizeof crc);
    if (!output.commit(error)) return false;
    dirty_ = false;
    return true;
}

} // namespace hashing
} // namespace bv
