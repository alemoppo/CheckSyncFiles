#pragma once

#include <cstdint>

namespace bv {

// Extra evidence for reusing a digest. The Windows change time also moves
// when an application restores LastWriteTime after rewriting a file.
struct FileVersion {
    uint64_t fileId = 0;
    uint64_t changeTime = 0;
    uint32_t volume = 0;

    bool usable() const { return fileId && changeTime && volume; }
    bool operator==(const FileVersion& other) const {
        return fileId == other.fileId && changeTime == other.changeTime &&
               volume == other.volume;
    }
};

} // namespace bv
