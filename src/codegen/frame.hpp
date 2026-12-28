#pragma once
#include "codegen/machine_ir.hpp"
#include "codegen/regalloc.hpp"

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
    FrameLayout(const MachineFunction& function, const RegAllocResult& alloc);
    uint32_t objectOffset(FrameIndex index) const;
    uint32_t spillSlotOffset(uint32_t slot) const;
    uint32_t calleeSavedOffset(size_t index) const;
    uint32_t size() const;
    std::optional<uint32_t> returnAddressOffset() const;
private:
    uint32_t size_ = 0;
    std::vector<uint32_t> objects_;
    std::vector<uint32_t> callee_saved_;
    uint32_t spill_base_ = 0;
    std::optional<uint32_t> return_address_;

    uint32_t allocate(uint64_t bytes, unsigned alignment);
};

}
