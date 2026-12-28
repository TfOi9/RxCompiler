#include "codegen/rv32_backend.hpp"
#include "codegen/frame.hpp"
#include "codegen/isel.hpp"
#include "codegen/regalloc.hpp"
#include <algorithm>
#include <ostream>
#include <stdexcept>
#include <unordered_map>
#include <utility>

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
    AsmEmitter(const ir::Module& module, const MachineFunction& function,
               const RegAllocResult& alloc, std::ostream& out):
        module_(module), function_(function), alloc_(alloc),
        frame_(function, alloc), out_(out),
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
        for (size_t i = 0; i < alloc_.used_callee_saved.size(); i++) {
            stackAccess("sw", physRegName(alloc_.used_callee_saved[i]), frame_.calleeSavedOffset(i));
        }

        // Receive incoming parameters:
        // 1) Spill any register-passed parameters whose home is on the stack first.
        std::vector<std::pair<std::string, std::string>> reg_param_moves;
        for (size_t i = 0; i < function_.parameters.size(); i++) {
            const auto& vloc = locationOf(function_.parameters[i]);
            if (vloc.kind == VRegLocation::Kind::Unused) {
                continue;
            }
            auto abi_loc = CallLayout::argument(i);
            if (const auto* arg_reg = std::get_if<ArgumentRegister>(&abi_loc)) {
                if (vloc.kind == VRegLocation::Kind::Spill) {
                    stackAccess("sw", argumentRegister(*arg_reg), frame_.spillSlotOffset(vloc.spill_slot));
                } else {
                    reg_param_moves.emplace_back(physRegName(vloc.reg), argumentRegister(*arg_reg));
                }
            }
        }
        // 2) Move register-passed parameters into their target physical registers safely.
        emitParallelRegMoves(std::move(reg_param_moves));
        // 3) Load stack-passed parameters (i >= 8).
        for (size_t i = 0; i < function_.parameters.size(); i++) {
            const auto& vloc = locationOf(function_.parameters[i]);
            if (vloc.kind == VRegLocation::Kind::Unused) {
                continue;
            }
            auto abi_loc = CallLayout::argument(i);
            if (const auto* stack_arg = std::get_if<StackArgument>(&abi_loc)) {
                uint64_t src_off = uint64_t{frame_.size()} + stack_arg->offset;
                if (vloc.kind == VRegLocation::Kind::Reg) {
                    stackAccess("lw", physRegName(vloc.reg), src_off);
                } else {
                    stackAccess("lw", "t0", src_off);
                    stackAccess("sw", "t0", frame_.spillSlotOffset(vloc.spill_slot));
                }
            }
        }

        const size_t nblocks = alloc_.block_order.size();
        for (size_t r = 0; r < nblocks; r++) {
            const auto& block = function_.blocks.at(alloc_.block_order[r]);
            std::optional<ir::BlockId> next_block;
            if (r + 1 < nblocks) {
                next_block = function_.blocks.at(alloc_.block_order[r + 1]).id;
            }
            out_ << label(block.id) << ":\n";
            for (const auto& inst: block.instructions) {
                std::visit([&](const auto& data) { printInst(data); }, inst);
            }
            std::visit([&](const auto& term) { printTerm(term, block.id, next_block); }, block.terminator);
        }

        out_ << prefix_ << "return:\n";
        for (size_t i = 0; i < alloc_.used_callee_saved.size(); i++) {
            stackAccess("lw", physRegName(alloc_.used_callee_saved[i]), frame_.calleeSavedOffset(i));
        }
        if (auto offset = frame_.returnAddressOffset()) {
            stackAccess("lw", "ra", *offset);
        }
        adjustStack(frame_.size());
        out_ << "\tret\n";
    }

private:
    const ir::Module& module_;
    const MachineFunction& function_;
    const RegAllocResult& alloc_;
    FrameLayout frame_;
    std::ostream& out_;
    std::string prefix_;

    const VRegLocation& locationOf(VReg reg) const {
        return alloc_.locations.at(reg.id);
    }

    bool isUnused(VReg reg) const {
        return locationOf(reg).kind == VRegLocation::Kind::Unused;
    }

    std::string label(ir::BlockId id) const {
        return prefix_ + std::to_string(id);
    }

    static std::string argumentRegister(ArgumentRegister reg) {
        return "a" + std::to_string(reg.index);
    }

    void emitMove(const std::string& dst, const std::string& src) {
        if (dst != src) {
            out_ << "\taddi " << dst << ", " << src << ", 0\n";
        }
    }

    // Sequentialize simultaneous register-to-register moves {dst, src}.
    // Uses scratch register t0 (disjoint from all allocatable & argument regs) to break cycles.
    void emitParallelRegMoves(std::vector<std::pair<std::string, std::string>> pending) {
        pending.erase(
            std::remove_if(pending.begin(), pending.end(),
                           [](const auto& mv) { return mv.first == mv.second; }),
            pending.end());
        if (pending.empty()) {
            return;
        }
        std::unordered_map<std::string, size_t> src_uses;
        for (const auto& [dst, src]: pending) {
            src_uses[src]++;
        }
        while (!pending.empty()) {
            auto ready = std::find_if(pending.begin(), pending.end(), [&](const auto& mv) {
                auto it = src_uses.find(mv.first);
                return it == src_uses.end() || it->second == 0;
            });
            if (ready != pending.end()) {
                auto [dst, src] = *ready;
                pending.erase(ready);
                emitMove(dst, src);
                src_uses[src]--;
                continue;
            }
            // Pure cycle: save one destination into scratch t0 to break it.
            std::string broken = pending.front().first;
            emitMove("t0", broken);
            size_t rewritten = 0;
            for (auto& mv: pending) {
                if (mv.second == broken) {
                    mv.second = "t0";
                    rewritten++;
                }
            }
            src_uses[broken] = 0;
            src_uses["t0"] += rewritten;
        }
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

    // Returns the register holding `value` (either its allocated PhysReg, "zero", or `scratch`).
    std::string loadOperand(const Operand& value, const char* scratch) {
        if (const auto* local = std::get_if<VReg>(&value)) {
            const auto& loc = locationOf(*local);
            if (loc.kind == VRegLocation::Kind::Reg) {
                return physRegName(loc.reg);
            }
            if (loc.kind == VRegLocation::Kind::Spill) {
                stackAccess("lw", scratch, frame_.spillSlotOffset(loc.spill_slot));
                return scratch;
            }
            throw std::logic_error("attempted to read an unused virtual register");
        }
        uint32_t imm = std::get<uint32_t>(value);
        if (imm == 0) {
            return "zero";
        }
        out_ << "\tli " << scratch << ", " << static_cast<int32_t>(imm) << '\n';
        return scratch;
    }

    // Loads `value` into the specific target register `reg`.
    void loadInto(const Operand& value, const std::string& reg) {
        if (const auto* local = std::get_if<VReg>(&value)) {
            const auto& loc = locationOf(*local);
            if (loc.kind == VRegLocation::Kind::Reg) {
                emitMove(reg, physRegName(loc.reg));
                return;
            }
            if (loc.kind == VRegLocation::Kind::Spill) {
                stackAccess("lw", reg, frame_.spillSlotOffset(loc.spill_slot));
                return;
            }
            throw std::logic_error("attempted to read an unused virtual register");
        }
        uint32_t imm = std::get<uint32_t>(value);
        if (imm == 0) {
            out_ << "\taddi " << reg << ", zero, 0\n";
        } else {
            out_ << "\tli " << reg << ", " << static_cast<int32_t>(imm) << '\n';
        }
    }

    std::string destReg(VReg value, const char* scratch) const {
        const auto& loc = locationOf(value);
        if (loc.kind == VRegLocation::Kind::Reg) {
            return physRegName(loc.reg);
        }
        if (loc.kind == VRegLocation::Kind::Spill) {
            return scratch;
        }
        return "zero";
    }

    void storeResult(VReg value, const std::string& reg) {
        const auto& loc = locationOf(value);
        if (loc.kind == VRegLocation::Kind::Spill) {
            stackAccess("sw", reg, frame_.spillSlotOffset(loc.spill_slot));
        }
    }

    void printInst(const Binary& inst) {
        if (isUnused(inst.result)) {
            return;
        }
        std::string lhs = loadOperand(inst.lhs, "t0");
        std::string rhs = loadOperand(inst.rhs, "t1");
        std::string dst = destReg(inst.result, "t0");
        out_ << '\t' << mnemonic(inst.op) << ' ' << dst << ", " << lhs << ", " << rhs << '\n';
        storeResult(inst.result, dst);
    }

    void printInst(const Copy& inst) {
        const auto& dst_loc = locationOf(inst.result);
        if (dst_loc.kind == VRegLocation::Kind::Unused) {
            return;
        }
        if (dst_loc.kind == VRegLocation::Kind::Reg) {
            loadInto(inst.value, physRegName(dst_loc.reg));
            return;
        }
        std::string val = loadOperand(inst.value, "t0");
        stackAccess("sw", val, frame_.spillSlotOffset(dst_loc.spill_slot));
    }

    void printInst(const FrameAddress& inst) {
        if (isUnused(inst.result)) {
            return;
        }
        std::string dst = destReg(inst.result, "t0");
        stackAddress(dst, frame_.objectOffset(inst.object));
        storeResult(inst.result, dst);
    }

    void printInst(const Load& inst) {
        std::string addr = loadOperand(inst.address, "t1");
        const auto& dst_loc = locationOf(inst.result);
        if (inst.bytes == 1) {
            std::string dst = destReg(inst.result, "t0");
            out_ << "\tlbu " << dst << ", 0(" << addr << ")\n";
            storeResult(inst.result, dst);
            return;
        }
        if (inst.alignment >= 4) {
            std::string dst = destReg(inst.result, "t0");
            out_ << "\tlw " << dst << ", 0(" << addr << ")\n";
            storeResult(inst.result, dst);
            return;
        }
        // Unaligned 4-byte load: always accumulate into t0 so we never overwrite `addr`.
        out_ << "\tlbu t0, 0(" << addr << ")\n";
        for (unsigned i = 1; i < 4; i++) {
            out_ << "\tlbu t2, " << i << '(' << addr << ")\n";
            out_ << "\tslli t2, t2, " << i * 8 << '\n';
            out_ << "\tor t0, t0, t2\n";
        }
        if (dst_loc.kind == VRegLocation::Kind::Reg) {
            emitMove(physRegName(dst_loc.reg), "t0");
        } else if (dst_loc.kind == VRegLocation::Kind::Spill) {
            stackAccess("sw", "t0", frame_.spillSlotOffset(dst_loc.spill_slot));
        }
    }

    void printInst(const Store& inst) {
        std::string val = loadOperand(inst.value, "t0");
        std::string addr = loadOperand(inst.address, "t1");
        if (inst.bytes == 1) {
            out_ << "\tsb " << val << ", 0(" << addr << ")\n";
        } else if (inst.alignment >= 4) {
            out_ << "\tsw " << val << ", 0(" << addr << ")\n";
        } else {
            // Unaligned 4-byte store mutates its working value via srli; copy to t0 first.
            if (val != "t0") {
                emitMove("t0", val);
            }
            out_ << "\tsb t0, 0(" << addr << ")\n";
            for (unsigned i = 1; i < 4; i++) {
                out_ << "\tsrli t0, t0, 8\n";
                out_ << "\tsb t0, " << i << '(' << addr << ")\n";
            }
        }
    }

    void printInst(const MemCopy& inst) {
        if (inst.bytes == 0) {
            return;
        }
        if (inst.usesLibraryCall()) {
            // Safely place dst -> a0 and src -> a1 before setting a2 = bytes.
            std::vector<std::pair<std::string, std::string>> reg_moves;
            auto maybeReg = [&](const Operand& op, const char* target) -> bool {
                if (const auto* local = std::get_if<VReg>(&op)) {
                    const auto& loc = locationOf(*local);
                    if (loc.kind == VRegLocation::Kind::Reg) {
                        reg_moves.emplace_back(target, physRegName(loc.reg));
                        return true;
                    }
                }
                return false;
            };
            bool dst_is_reg = maybeReg(inst.dst, "a0");
            bool src_is_reg = maybeReg(inst.src, "a1");
            emitParallelRegMoves(std::move(reg_moves));
            if (!dst_is_reg) {
                loadInto(inst.dst, "a0");
            }
            if (!src_is_reg) {
                loadInto(inst.src, "a1");
            }
            out_ << "\tli a2, " << static_cast<int32_t>(inst.bytes) << '\n';
            out_ << "\tcall memcpy\n";
            return;
        }
        std::string dst = loadOperand(inst.dst, "t0");
        std::string src = loadOperand(inst.src, "t1");
        uint32_t offset = 0;
        if (inst.alignment >= 4) {
            for (; offset + 4 <= inst.bytes; offset += 4) {
                out_ << "\tlw t2, " << offset << '(' << src << ")\n";
                out_ << "\tsw t2, " << offset << '(' << dst << ")\n";
            }
        }
        for (; offset < inst.bytes; offset++) {
            out_ << "\tlbu t2, " << offset << '(' << src << ")\n";
            out_ << "\tsb t2, " << offset << '(' << dst << ")\n";
        }
    }

    void printInst(const Call& inst) {
        // 1) Store outgoing stack arguments (i >= 8) BEFORE modifying a0..a7.
        for (size_t i = 0; i < inst.arguments.size(); i++) {
            auto loc = CallLayout::argument(i);
            if (const auto* stack_arg = std::get_if<StackArgument>(&loc)) {
                std::string val = loadOperand(inst.arguments[i], "t0");
                stackAccess("sw", val, stack_arg->offset);
            }
        }
        // 2) Move register-resident arguments into a0..a7 via parallel move.
        std::vector<std::pair<std::string, std::string>> reg_arg_moves;
        std::vector<std::pair<std::string, Operand>> non_reg_args;
        for (size_t i = 0; i < inst.arguments.size(); i++) {
            auto loc = CallLayout::argument(i);
            const auto* arg_reg = std::get_if<ArgumentRegister>(&loc);
            if (!arg_reg) {
                continue;
            }
            std::string target = argumentRegister(*arg_reg);
            if (const auto* local = std::get_if<VReg>(&inst.arguments[i])) {
                const auto& vloc = locationOf(*local);
                if (vloc.kind == VRegLocation::Kind::Reg) {
                    reg_arg_moves.emplace_back(std::move(target), physRegName(vloc.reg));
                    continue;
                }
            }
            non_reg_args.emplace_back(std::move(target), inst.arguments[i]);
        }
        emitParallelRegMoves(std::move(reg_arg_moves));
        // 3) Load spilled and immediate arguments into their a0..a7 slots.
        for (const auto& [target, arg]: non_reg_args) {
            loadInto(arg, target);
        }

        out_ << "\tcall " << module_.functions.at(inst.target).symbol_name << '\n';
        if (inst.result) {
            const auto& rloc = locationOf(*inst.result);
            if (rloc.kind == VRegLocation::Kind::Reg) {
                emitMove(physRegName(rloc.reg), "a0");
            } else if (rloc.kind == VRegLocation::Kind::Spill) {
                stackAccess("sw", "a0", frame_.spillSlotOffset(rloc.spill_slot));
            }
        }
    }

    void printTerm(const Jump& term, ir::BlockId, std::optional<ir::BlockId> next_block) {
        if (next_block && *next_block == term.target) {
            return;
        }
        out_ << "\tj " << label(term.target) << '\n';
    }

    void printTerm(const Branch& term, ir::BlockId block, std::optional<ir::BlockId> next_block) {
        std::string cond = loadOperand(term.condition, "t0");
        if (next_block && *next_block == term.yes) {
            std::string taken = label(block) + "_taken";
            out_ << "\tbne " << cond << ", zero, " << taken << '\n';
            out_ << "\tj " << label(term.no) << '\n';
            out_ << taken << ":\n";
            return;
        }
        if (next_block && *next_block == term.no) {
            std::string not_taken = label(block) + "_not_taken";
            out_ << "\tbeq " << cond << ", zero, " << not_taken << '\n';
            out_ << "\tj " << label(term.yes) << '\n';
            out_ << not_taken << ":\n";
            return;
        }
        std::string taken = label(block) + "_taken";
        out_ << "\tbne " << cond << ", zero, " << taken << '\n';
        out_ << "\tj " << label(term.no) << '\n';
        out_ << taken << ":\n\tj " << label(term.yes) << '\n';
    }

    void printTerm(const Return& term, ir::BlockId, std::optional<ir::BlockId> next_block) {
        if (term.value) {
            loadInto(*term.value, "a0");
        }
        if (next_block.has_value()) {
            out_ << "\tj " << prefix_ << "return\n";
        }
    }

    void printTerm(const Unreachable&, ir::BlockId block, std::optional<ir::BlockId>) {
        out_ << label(block) << "_unreachable:\n\tj " << label(block) << "_unreachable\n";
    }
};

} // namespace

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
        RegAllocResult alloc = allocateRegisters(function);
        AsmEmitter(module, function, alloc, out).print();
    }
}

} // namespace codegen
