#pragma once
#include "codegen/machine_ir.hpp"

namespace codegen {

struct ArgumentRegister {
    unsigned index;
};

struct StackArgument {
    uint32_t offset;
};

class CallLayout {
public:
    static std::variant<ArgumentRegister, StackArgument> argument(size_t index);
    static uint32_t stackBytes(size_t count);
private:
    static constexpr unsigned register_count = 8;
};

class FrameLayout {
public:
    explicit FrameLayout(const MachineFunction& function);
    uint32_t objectOffset(FrameIndex index) const;
    uint32_t spillOffset(VReg reg) const;
    uint32_t size() const;
    std::optional<uint32_t> returnAddressOffset() const;
private:
    uint32_t size_ = 0;
    std::vector<uint32_t> objects_;
    uint32_t spill_base_;
    std::optional<uint32_t> return_address_;

    uint32_t allocate(uint64_t bytes, unsigned alignment);
};

}
