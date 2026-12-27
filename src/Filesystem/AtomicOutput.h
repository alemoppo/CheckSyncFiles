#pragma once

#include <ostream>
#include <string>

namespace bv {

// Stream into an exclusively created sibling. Only commit publishes it.
class AtomicOutput : private std::streambuf {
public:
    explicit AtomicOutput(const std::wstring& path);
    ~AtomicOutput() override;
    AtomicOutput(const AtomicOutput&) = delete;
    AtomicOutput& operator=(const AtomicOutput&) = delete;
    std::ostream stream;
    bool commit(std::wstring& error, bool exclusive = false,
                const std::wstring& backup = {});

private:
    int sync() override;
    int_type overflow(int_type ch) override;
    std::wstring target_, temp_;
    void* handle_ = nullptr;
    char buffer_[16384];
};

} // namespace bv
