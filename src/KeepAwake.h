#pragma once

#include <windows.h>

namespace bv {

// Execution state is local to the calling thread. Leave display sleep alone.
class KeepAwake {
    EXECUTION_STATE previous_ = SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);
public:
    KeepAwake() = default;
    KeepAwake(const KeepAwake&) = delete;
    KeepAwake& operator=(const KeepAwake&) = delete;
    ~KeepAwake() {
        if (previous_) SetThreadExecutionState(ES_CONTINUOUS | previous_);
    }
};

} // namespace bv
