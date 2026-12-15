#include "codegen/rv32_backend.hpp"
#include "codegen/frame.hpp"
#include "codegen/isel.hpp"
#include <ostream>
#include <stdexcept>

namespace codegen {
namespace {

const char* mnemonic(BinaryOp op) {
    switch (op) {
        case BinaryOp::Add: return "add";
        case BinaryOp::Sub: return "sub";
        case BinaryOp::Mul: return "mul";
        case BinaryOp::Div: return "div";
        case BinaryOp::Divu: return "divu";
        case BinaryOp::Rem: return "rem";
        case BinaryOp::Remu: return "remu";
        case BinaryOp::Sll: return "sll";
        case BinaryOp::Srl: return "srl";
        case BinaryOp::Sra: return "sra";
        case BinaryOp::And: return "and";
        case BinaryOp::Or: return "or";
        case BinaryOp::Xor: return "xor";
        case BinaryOp::Slt: return "slt";
        case BinaryOp::Sltu: return "sltu";
    }
    throw std::logic_error("unknown RV32 arithmetic instruction");
}

class AsmEmitter {
public:
    AsmEmitter(const ir::Module& module, const MachineFunction& function, std::ostream& out):
        module_(module), function_(function), frame_(function), out_(out),
        prefix_(".Lrx_" + std::to_string(function.id) + "_") {}

    void print() {
        const auto& func = module_.functions.at(function_.id);
        if (func.linkage == ir::Linkage::External) {
            out_ << ".globl " << func.symbol_name << '\n';
        }
        out_ << func.symbol_name << ":\n";
        adjustStack(-static_cast<int64_t>(frame_.size()));
        if (auto offset = frame_.returnAddressOffset()) {
            stackAccess("sw", "ra", *offset);
        }
        for (size_t i = 0; i < function_.parameters.size(); i++) {
            auto loc = CallLayout::argument(i);
            if (auto* reg = std::get_if<ArgumentRegister>(&loc)) {
                spill(function_.parameters[i], argumentRegister(*reg));
            } else {
                auto offset = std::get<StackArgument>(loc).offset;
                stackAccess("lw", "t0", uint64_t{frame_.size()} + offset);
                spill(function_.parameters[i], "t0");
            }
        }
        for (const auto& block: function_.blocks) {
            out_ << label(block.id) << ":\n";
            for (const auto& inst: block.instructions) {
                std::visit([&](const auto& data) { printInst(data); }, inst);
            }
            std::visit([&](const auto& term) { printTerm(term, block.id); }, block.terminator);
        }
        out_ << prefix_ << "return:\n";
        if (auto offset = frame_.returnAddressOffset()) {
            stackAccess("lw", "ra", *offset);
        }
        adjustStack(frame_.size());
        out_ << "\tret\n";
    }

private:
    const ir::Module& module_;
    const MachineFunction& function_;
    FrameLayout frame_;
    std::ostream& out_;
    std::string prefix_;

    std::string label(ir::BlockId id) const {
        return prefix_ + std::to_string(id);
    }

    static std::string argumentRegister(ArgumentRegister reg) {
        return "a" + std::to_string(reg.index);
    }

    void stackAddress(const std::string& dest, int64_t offset) {
        if (offset >= -2048 && offset <= 2047) {
            out_ << "\taddi " << dest << ", sp, " << offset << '\n';
        } else {
            out_ << "\tli t3, " << offset << '\n';
            out_ << "\tadd " << dest << ", sp, t3\n";
        }
    }

    void adjustStack(int64_t amount) {
        if (amount != 0) {
            stackAddress("sp", amount);
        }
    }

    void stackAccess(const char* op, const std::string& reg, uint64_t offset) {
        if (offset <= 2047) {
            out_ << '\t' << op << ' ' << reg << ", " << offset << "(sp)\n";
        } else {
            stackAddress("t3", offset);
            out_ << '\t' << op << ' ' << reg << ", 0(t3)\n";
        }
    }

    void read(const Operand& value, const std::string& reg) {
        if (auto* local = std::get_if<VReg>(&value)) {
            stackAccess("lw", reg, frame_.spillOffset(*local));
        } else {
            out_ << "\tli " << reg << ", " << static_cast<int32_t>(std::get<uint32_t>(value)) << '\n';
        }
    }

    void spill(VReg value, const std::string& reg) {
        stackAccess("sw", reg, frame_.spillOffset(value));
    }

    void printInst(const Binary& inst) {
        read(inst.lhs, "t0");
        read(inst.rhs, "t1");
        out_ << '\t' << mnemonic(inst.op) << " t0, t0, t1\n";
        spill(inst.result, "t0");
    }

    void printInst(const Copy& inst) {
        read(inst.value, "t0");
        spill(inst.result, "t0");
    }

    void printInst(const FrameAddress& inst) {
        stackAddress("t0", frame_.objectOffset(inst.object));
        spill(inst.result, "t0");
    }

    void printInst(const Load& inst) {
        read(inst.address, "t1");
        if (inst.bytes == 1) {
            out_ << "\tlbu t0, 0(t1)\n";
        } else if (inst.alignment >= 4) {
            out_ << "\tlw t0, 0(t1)\n";
        } else {
            out_ << "\tlbu t0, 0(t1)\n";
            for (unsigned i = 1; i < 4; i++) {
                out_ << "\tlbu t2, " << i << "(t1)\n";
                out_ << "\tslli t2, t2, " << i * 8 << '\n';
                out_ << "\tor t0, t0, t2\n";
            }
        }
        spill(inst.result, "t0");
    }

    void printInst(const Store& inst) {
        read(inst.value, "t0");
        read(inst.address, "t1");
        if (inst.bytes == 1) {
            out_ << "\tsb t0, 0(t1)\n";
        } else if (inst.alignment >= 4) {
            out_ << "\tsw t0, 0(t1)\n";
        } else {
            out_ << "\tsb t0, 0(t1)\n";
            for (unsigned i = 1; i < 4; i++) {
                out_ << "\tsrli t0, t0, 8\n";
                out_ << "\tsb t0, " << i << "(t1)\n";
            }
        }
    }

    void printInst(const MemCopy& inst) {
        if (inst.bytes == 0) {
            return;
        }
        if (inst.usesLibraryCall()) {
            read(inst.dst, "a0");
            read(inst.src, "a1");
            out_ << "\tli a2, " << static_cast<int32_t>(inst.bytes) << '\n';
            out_ << "\tcall memcpy\n";
            return;
        }
        read(inst.dst, "t0");
        read(inst.src, "t1");
        uint32_t offset = 0;
        if (inst.alignment >= 4) {
            for (; offset + 4 <= inst.bytes; offset += 4) {
                out_ << "\tlw t2, " << offset << "(t1)\n";
                out_ << "\tsw t2, " << offset << "(t0)\n";
            }
        }
        for (; offset < inst.bytes; offset++) {
            out_ << "\tlbu t2, " << offset << "(t1)\n";
            out_ << "\tsb t2, " << offset << "(t0)\n";
        }
    }

    void printInst(const Call& inst) {
        for (size_t i = 0; i < inst.arguments.size(); i++) {
            auto loc = CallLayout::argument(i);
            if (auto* reg = std::get_if<ArgumentRegister>(&loc)) {
                read(inst.arguments[i], argumentRegister(*reg));
            } else {
                read(inst.arguments[i], "t0");
                stackAccess("sw", "t0", std::get<StackArgument>(loc).offset);
            }
        }
        out_ << "\tcall " << module_.functions.at(inst.target).symbol_name << '\n';
        if (inst.result) {
            spill(*inst.result, "a0");
        }
    }

    void printTerm(const Jump& term, ir::BlockId) {
        out_ << "\tj " << label(term.target) << '\n';
    }

    void printTerm(const Branch& term, ir::BlockId block) {
        read(term.condition, "t0");
        std::string taken = label(block) + "_taken";
        out_ << "\tbnez t0, " << taken << '\n';
        out_ << "\tj " << label(term.no) << '\n';
        out_ << taken << ":\n\tj " << label(term.yes) << '\n';
    }

    void printTerm(const Return& term, ir::BlockId) {
        if (term.value) {
            read(*term.value, "a0");
        }
        out_ << "\tj " << prefix_ << "return\n";
    }

    void printTerm(const Unreachable&, ir::BlockId block) {
        out_ << label(block) << "_unreachable:\n\tj " << label(block) << "_unreachable\n";
    }
};

}

void emitRv32Assembly(const ir::Module& module, std::ostream& out) {
    ir::TargetLayout layout(module);
    std::vector<MachineFunction> functions;
    for (const auto& function: module.functions) {
        if (function.form == ir::FunctionForm::Definition) {
            functions.push_back(selectInstructions(module, function, layout));
        }
    }
    out << ".text\n";
    for (const auto& function: functions) {
        AsmEmitter(module, function, out).print();
    }
}

}
