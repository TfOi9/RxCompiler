#include "codegen/frame.hpp"
#include <algorithm>
#include <limits>
#include <stdexcept>

namespace codegen {

uint32_t CallLayout::stackBytes(size_t count) {
    if (count <= register_count) {
        return 0;
    }
    size_t words = count - register_count;
    if (words > std::numeric_limits<int32_t>::max() / 4) {
        throw std::overflow_error("RV32 argument area is too large");
    }
    return static_cast<uint32_t>(words * 4);
}

std::variant<ArgumentRegister, StackArgument> CallLayout::argument(size_t index) {
    if (index < register_count) {
        return ArgumentRegister{static_cast<unsigned>(index)};
    }
    return StackArgument{stackBytes(index)};
}

FrameLayout::FrameLayout(const MachineFunction& function) {
    bool has_calls = false;
    for (const auto& block: function.blocks) {
        for (const auto& inst: block.instructions) {
            if (const auto* call = std::get_if<Call>(&inst)) {
                has_calls = true;
                size_ = std::max(size_, CallLayout::stackBytes(call->arguments.size()));
            } else if (const auto* copy = std::get_if<MemCopy>(&inst); copy && copy->usesLibraryCall()) {
                has_calls = true;
            }
        }
    }
    for (const auto& object: function.objects) {
        objects_.push_back(allocate(object.size, object.alignment));
    }
    spill_base_ = allocate(function.register_count * uint64_t{4}, 4);
    if (has_calls) {
        return_address_ = allocate(4, 4);
    }
    allocate(0, 16);
}

uint32_t FrameLayout::allocate(uint64_t bytes, unsigned alignment) {
    if (alignment > 16 || alignment == 0 || (alignment & (alignment - 1)) != 0) {
        throw std::logic_error("unsupported RV32 frame alignment");
    }
    uint64_t start = (uint64_t{size_} + alignment - 1) & ~uint64_t{alignment - 1};
    constexpr uint64_t limit = std::numeric_limits<int32_t>::max();
    if (start > limit || bytes > limit - start) {
        throw std::overflow_error("RV32 stack frame is too large");
    }
    size_ = static_cast<uint32_t>(start + bytes);
    return static_cast<uint32_t>(start);
}

uint32_t FrameLayout::objectOffset(FrameIndex index) const {
    return objects_.at(index.id);
}

uint32_t FrameLayout::spillOffset(VReg reg) const {
    return static_cast<uint32_t>(spill_base_ + reg.id * 4);
}

uint32_t FrameLayout::size() const {
    return size_;
}

std::optional<uint32_t> FrameLayout::returnAddressOffset() const {
    return return_address_;
}

}
