#pragma once
#include "codegen/machine_ir.hpp"
#include <cstdint>
#include <optional>
#include <vector>

namespace codegen {

enum class PhysReg : uint8_t {
    // Caller-saved allocatable registers (11)
    T4, T5, T6,
    A0, A1, A2, A3, A4, A5, A6, A7,
    // Callee-saved allocatable registers (12)
    S0, S1, S2, S3, S4, S5, S6, S7, S8, S9, S10, S11,
    Count
};

const char* physRegName(PhysReg reg);
bool isCalleeSaved(PhysReg reg);
std::optional<PhysReg> argumentPhysReg(unsigned arg_index);

struct VRegLocation {
    enum class Kind : uint8_t {
        Unused,
        Reg,
        Spill,
    };

    Kind kind = Kind::Unused;
    PhysReg reg = PhysReg::T4;
    uint32_t spill_slot = 0;
};

struct RegAllocResult {
    std::vector<VRegLocation> locations;
    std::vector<PhysReg> used_callee_saved;
    uint32_t spill_slot_count = 0;
    std::vector<size_t> block_order;
};

RegAllocResult allocateRegisters(const MachineFunction& function);

} // namespace codegen
