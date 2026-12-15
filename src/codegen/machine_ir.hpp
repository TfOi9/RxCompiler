#pragma once
#include "ir/ir_ids.hpp"
#include <cstddef>
#include <optional>
#include <variant>
#include <vector>

namespace codegen {

struct VReg {
    size_t id;
};

struct FrameIndex {
    size_t id;
};

using Operand = std::variant<VReg, uint32_t>;

enum class BinaryOp {
    Add, Sub, Mul, Div, Divu, Rem, Remu, Sll, Srl, Sra, And, Or, Xor, Slt, Sltu
};

struct Binary {
    BinaryOp op;
    VReg result;
    Operand lhs;
    Operand rhs;
};

struct Copy {
    VReg result;
    Operand value;
};

struct FrameAddress {
    VReg result;
    FrameIndex object;
};

struct Load {
    VReg result;
    Operand address;
    unsigned bytes;
    unsigned alignment;
};

struct Store {
    Operand value;
    Operand address;
    unsigned bytes;
    unsigned alignment;
};

struct MemCopy {
    Operand dst;
    Operand src;
    uint32_t bytes;
    unsigned alignment;

    bool usesLibraryCall() const {
        return bytes > (alignment >= 4 ? 32u : 16u);
    }
};

struct Call {
    std::optional<VReg> result;
    ir::FunctionId target;
    std::vector<Operand> arguments;
};

using Instruction = std::variant<Binary, Copy, FrameAddress, Load, Store, MemCopy, Call>;

struct Jump {
    ir::BlockId target;
};

struct Branch {
    Operand condition;
    ir::BlockId yes;
    ir::BlockId no;
};

struct Return {
    std::optional<Operand> value;
};

struct Unreachable {};

using Terminator = std::variant<Jump, Branch, Return, Unreachable>;

struct MachineBlock {
    ir::BlockId id;
    std::vector<Instruction> instructions;
    Terminator terminator;
};

struct FrameObject {
    uint64_t size;
    unsigned alignment;
};

struct MachineFunction {
    ir::FunctionId id;
    size_t register_count;
    std::vector<VReg> parameters;
    std::vector<FrameObject> objects;
    std::vector<MachineBlock> blocks;
};

}
