#include "codegen/isel.hpp"
#include <algorithm>
#include <limits>
#include <map>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace codegen {
namespace {

Operand operand(const ir::Operand& value) {
    if (auto* local = std::get_if<ir::LocalValue>(&value.data)) {
        return VReg{local->id};
    }
    if (auto* imm = std::get_if<ir::Immediate>(&value.data)) {
        return imm->bits;
    }
    if (std::holds_alternative<ir::NullPointer>(value.data) ||
        std::holds_alternative<ir::Undef>(value.data)) {
        return uint32_t{0};
    }
    throw std::logic_error("unknown IR operand");
}

BinaryOp binaryOp(ir::OpCode opcode) {
    switch (opcode) {
        case ir::OpCode::Add: return BinaryOp::Add;
        case ir::OpCode::Sub: return BinaryOp::Sub;
        case ir::OpCode::Mul: return BinaryOp::Mul;
        case ir::OpCode::Udiv: return BinaryOp::Divu;
        case ir::OpCode::Sdiv: return BinaryOp::Div;
        case ir::OpCode::Urem: return BinaryOp::Remu;
        case ir::OpCode::Srem: return BinaryOp::Rem;
        case ir::OpCode::Shl: return BinaryOp::Sll;
        case ir::OpCode::Lshr: return BinaryOp::Srl;
        case ir::OpCode::Ashr: return BinaryOp::Sra;
        case ir::OpCode::And: return BinaryOp::And;
        case ir::OpCode::Or: return BinaryOp::Or;
        case ir::OpCode::Xor: return BinaryOp::Xor;
    }
    throw std::logic_error("unknown binary opcode");
}

Terminator terminator(const ir::Br& br) {
    return Jump{br.target};
}

Terminator terminator(const ir::CondBr& br) {
    return Branch{operand(br.condition), br.yes, br.no};
}

Terminator terminator(const ir::Unreachable&) {
    return Unreachable{};
}

class Selector {
public:
    Selector(const ir::Module& module, const ir::Function& function, ir::TargetLayout& layout):
        module_(module), layout_(layout), source_(function),
        target_{function.id, function.value_types.size(), {}, {}, {}} {}

    MachineFunction run() {
        bool external = isExternal(source_);
        if (isAggregate(source_.signature.return_type)) {
            if (external) {
                throw std::logic_error("external functions cannot return aggregate values");
            }
            sret_ = VReg{target_.register_count++};
            target_.parameters.push_back(*sret_);
        } else if (source_.signature.return_type != module_.types.none()) {
            width(source_.signature.return_type);
        }
        for (const auto& parameter: source_.parameters) {
            if (isAggregate(parameter.type)) {
                if (external) {
                    throw std::logic_error("external functions cannot accept aggregate parameters");
                }
            } else {
                width(parameter.type);
            }
            target_.parameters.push_back(VReg{parameter.value});
        }
        for (const auto& block: source_.blocks) {
            target_.blocks.push_back({block.id, {}, Unreachable{}});
            for (const auto& inst: block.instructions) {
                std::visit([&](const auto& data) { select(inst, data); }, inst.data);
            }
            target_.blocks.back().terminator = std::visit([&](const auto& term) {
                return selectTerminator(term);
            }, block.terminator.value());
        }
        eliminatePhis();
        return std::move(target_);
    }

private:
    const ir::Module& module_;
    ir::TargetLayout& layout_;
    const ir::Function& source_;
    MachineFunction target_;
    std::optional<VReg> sret_;

    static bool isExternal(const ir::Function& function) {
        return function.linkage == ir::Linkage::External || function.form == ir::FunctionForm::Declaration;
    }

    bool isAggregate(ir::TypeId type) const {
        auto info = module_.types.get(type);
        return std::holds_alternative<ir::ArrayType>(info) ||
               std::holds_alternative<ir::NamedStructType>(info);
    }

    unsigned width(ir::TypeId type) const {
        if (module_.types.isPointer(type)) {
            return 32;
        }
        if (module_.types.isInteger(type)) {
            return module_.types.integerSize(type);
        }
        throw std::logic_error("aggregate values require aggregate code generation");
    }

    void emit(Instruction inst) {
        target_.blocks.back().instructions.push_back(std::move(inst));
    }

    VReg temporary(BinaryOp op, Operand lhs, Operand rhs) {
        VReg reg{target_.register_count++};
        emit(Binary{op, reg, lhs, rhs});
        return reg;
    }

    Operand signExtend(Operand value, unsigned bits) {
        if (bits == 32) {
            return value;
        }
        uint32_t shift = 32 - bits;
        return temporary(BinaryOp::Sra, temporary(BinaryOp::Sll, value, shift), shift);
    }

    void narrow(VReg result, Operand value, unsigned bits) {
        if (bits == 32) {
            emit(Copy{result, value});
        } else {
            emit(Binary{BinaryOp::And, result, value, (uint32_t{1} << bits) - 1});
        }
    }

    void select(const ir::Instruction& inst, const ir::Alloca& data) {
        if (target_.blocks.back().id != source_.blocks.front().id) {
            throw std::logic_error("non-entry alloca requires dynamic stack allocation");
        }
        auto layout = layout_.layoutOf(data.type);
        FrameIndex object{target_.objects.size()};
        target_.objects.push_back({layout.size, data.align});
        emit(FrameAddress{VReg{inst.result.value()}, object});
    }

    void select(const ir::Instruction& inst, const ir::Load& data) {
        VReg dest{inst.result.value()};
        if (isAggregate(data.type)) {
            auto object_layout = layout_.layoutOf(data.type);
            uint32_t bytes = checkedOffset(object_layout.size);
            FrameIndex object{target_.objects.size()};
            target_.objects.push_back({object_layout.size, object_layout.alignment});
            emit(FrameAddress{dest, object});
            if (bytes > 0) {
                unsigned align = std::min<unsigned>(data.align, object_layout.alignment);
                emit(MemCopy{dest, operand(data.address), bytes, align});
            }
            return;
        }
        unsigned bits = width(data.type);
        VReg loaded = bits == 1 ? VReg{target_.register_count++} : dest;
        emit(Load{loaded, operand(data.address), bits == 32 ? 4u : 1u, data.align});
        if (bits == 1) {
            narrow(dest, loaded, bits);
        }
    }

    void select(const ir::Instruction&, const ir::Store& data) {
        if (isAggregate(data.value.type)) {
            if (!std::holds_alternative<ir::LocalValue>(data.value.data)) {
                throw std::logic_error("aggregate store value must be a local value");
            }
            auto object_layout = layout_.layoutOf(data.value.type);
            uint32_t bytes = checkedOffset(object_layout.size);
            if (bytes > 0) {
                unsigned align = std::min<unsigned>(data.align, object_layout.alignment);
                emit(MemCopy{operand(data.address), operand(data.value), bytes, align});
            }
            return;
        }
        unsigned bits = width(data.value.type);
        emit(Store{operand(data.value), operand(data.address), bits == 32 ? 4u : 1u, data.align});
    }

    void select(const ir::Instruction& inst, const ir::Binary& data) {
        auto op = binaryOp(data.opcode);
        unsigned bits = width(data.lhs.type);
        Operand lhs = operand(data.lhs);
        Operand rhs = operand(data.rhs);
        if (op == BinaryOp::Div || op == BinaryOp::Rem || op == BinaryOp::Sra) {
            lhs = signExtend(lhs, bits);
        }
        if (op == BinaryOp::Div || op == BinaryOp::Rem) {
            rhs = signExtend(rhs, bits);
        }
        VReg dest{inst.result.value()};
        if (bits == 32) {
            emit(Binary{op, dest, lhs, rhs});
        } else {
            narrow(dest, temporary(op, lhs, rhs), bits);
        }
    }

    void select(const ir::Instruction& inst, const ir::ICmp& data) {
        using P = ir::Predicate;
        P pred = data.predicate;
        Operand lhs = operand(data.lhs);
        Operand rhs = operand(data.rhs);
        VReg dest{inst.result.value()};
        if (pred == P::Eq || pred == P::Ne) {
            VReg diff = temporary(BinaryOp::Xor, lhs, rhs);
            if (pred == P::Eq) {
                emit(Binary{BinaryOp::Sltu, dest, diff, uint32_t{1}});
            } else {
                emit(Binary{BinaryOp::Sltu, dest, uint32_t{0}, diff});
            }
            return;
        }
        bool is_signed = pred == P::Slt || pred == P::Sgt || pred == P::Sle || pred == P::Sge;
        if (is_signed) {
            unsigned bits = width(data.lhs.type);
            lhs = signExtend(lhs, bits);
            rhs = signExtend(rhs, bits);
        }
        if (pred == P::Sgt || pred == P::Ugt || pred == P::Sle || pred == P::Ule) {
            std::swap(lhs, rhs);
        }
        auto op = is_signed ? BinaryOp::Slt : BinaryOp::Sltu;
        if (pred == P::Sle || pred == P::Ule || pred == P::Sge || pred == P::Uge) {
            emit(Binary{BinaryOp::Xor, dest, temporary(op, lhs, rhs), uint32_t{1}});
        } else {
            emit(Binary{op, dest, lhs, rhs});
        }
    }

    void select(const ir::Instruction& inst, const ir::ZExt& data) {
        emit(Copy{VReg{inst.result.value()}, operand(data.value)});
    }

    void select(const ir::Instruction& inst, const ir::Trunc& data) {
        narrow(VReg{inst.result.value()}, operand(data.value), width(data.type));
    }

    static uint32_t checkedOffset(uint64_t value) {
        if (value > std::numeric_limits<uint32_t>::max()) {
            throw std::overflow_error("RV32 address offset overflow");
        }
        return static_cast<uint32_t>(value);
    }

    static uint32_t signExtendConstant(uint32_t value, unsigned bits) {
        if (bits == 32) {
            return value;
        }
        uint32_t sign = uint32_t{1} << (bits - 1);
        uint32_t mask = (sign << 1) - 1;
        value &= mask;
        return (value & sign) ? (value | ~mask) : value;
    }

    void addScaledIndex(std::vector<Operand>& offsets, uint32_t& constant_offset, const ir::Operand& index, uint64_t stride) {
        if (stride == 0) {
            return;
        }
        uint32_t step = checkedOffset(stride);
        unsigned bits = width(index.type);
        if (const auto* imm = std::get_if<ir::Immediate>(&index.data)) {
            uint32_t value = signExtendConstant(imm->bits, bits);
            constant_offset += value * step;
            return;
        }
        Operand scaled = signExtend(operand(index), bits);
        if (step != 1) {
            if ((step & (step - 1)) == 0) {
                uint32_t shift = 0;
                while ((uint32_t{1} << shift) < step) {
                    shift++;
                }
                scaled = temporary(BinaryOp::Sll, scaled, shift);
            } else {
                scaled = temporary(BinaryOp::Mul, scaled, step);
            }
        }
        offsets.push_back(scaled);
    }

    void select(const ir::Instruction& inst, const ir::Gep& data) {
        VReg dest{inst.result.value()};
        Operand current = operand(data.base);
        if (data.indices.empty()) {
            emit(Copy{dest, current});
            return;
        }
        std::vector<Operand> offsets;
        uint32_t constant_offset = 0;
        auto base_layout = layout_.layoutOf(data.type);
        addScaledIndex(offsets, constant_offset, data.indices.front(), base_layout.size);
        ir::TypeId current_type = data.type;
        for (size_t i = 1; i < data.indices.size(); i++) {
            auto type = module_.types.get(current_type);
            if (const auto* array = std::get_if<ir::ArrayType>(&type)) {
                auto array_layout = layout_.layoutOf(current_type);
                addScaledIndex(offsets, constant_offset, data.indices[i], array_layout.array_stride.value());
                current_type = array->element;
            } else if (const auto* named = std::get_if<ir::NamedStructType>(&type)) {
                const auto* imm = std::get_if<ir::Immediate>(&data.indices[i].data);
                if (!imm) {
                    throw std::logic_error("getelementptr struct index must be constant");
                }
                auto struct_layout = layout_.layoutOf(current_type);
                const auto& fields = module_.structs.at(named->id).fields.value();
                constant_offset += checkedOffset(struct_layout.field_offsets.at(imm->bits));
                current_type = fields.at(imm->bits);
            } else {
                throw std::logic_error("getelementptr cannot index scalar type");
            }
        }
        if (constant_offset != 0) {
            offsets.push_back(constant_offset);
        }
        if (offsets.empty()) {
            emit(Copy{dest, current});
            return;
        }
        for (size_t i = 0; i + 1 < offsets.size(); i++) {
            current = temporary(BinaryOp::Add, current, offsets[i]);
        }
        emit(Binary{BinaryOp::Add, dest, current, offsets.back()});
    }

    Terminator selectTerminator(const ir::Br& br) {
        return terminator(br);
    }

    Terminator selectTerminator(const ir::CondBr& br) {
        return terminator(br);
    }

    Terminator selectTerminator(const ir::Unreachable& unreach) {
        return terminator(unreach);
    }

    Terminator selectTerminator(const ir::Ret& ret) {
        if (sret_) {
            if (!ret.value || !std::holds_alternative<ir::LocalValue>(ret.value->data)) {
                throw std::logic_error("aggregate return value must be a local value");
            }
            auto object_layout = layout_.layoutOf(ret.value->type);
            uint32_t bytes = checkedOffset(object_layout.size);
            if (bytes > 0) {
                emit(MemCopy{*sret_, operand(*ret.value), bytes, object_layout.alignment});
            }
            return Return{std::nullopt};
        }
        Return result;
        if (ret.value) {
            result.value = operand(*ret.value);
        }
        return result;
    }

    void select(const ir::Instruction& inst, const ir::Phi& data) {
        if (!inst.result.has_value()) {
            throw std::logic_error("phi instruction must produce a result");
        }
        if (isAggregate(data.type)) {
            throw std::logic_error("aggregate phi requires scalar replacement");
        }
        width(data.type);
    }

    struct ParallelCopy {
        VReg dst;
        Operand src;
    };

    std::vector<Instruction> sequentializeCopies(std::vector<ParallelCopy> pending) {
        std::vector<Instruction> result;
        if (pending.empty()) {
            return result;
        }
        std::unordered_map<size_t, size_t> src_uses;
        for (const auto& copy: pending) {
            if (const auto* src_reg = std::get_if<VReg>(&copy.src)) {
                src_uses[src_reg->id]++;
            }
        }
        while (!pending.empty()) {
            auto ready = std::find_if(pending.begin(), pending.end(), [&](const ParallelCopy& copy) {
                auto it = src_uses.find(copy.dst.id);
                return it == src_uses.end() || it->second == 0;
            });
            if (ready != pending.end()) {
                ParallelCopy copy = *ready;
                pending.erase(ready);
                result.push_back(Copy{copy.dst, copy.src});
                if (const auto* src_reg = std::get_if<VReg>(&copy.src)) {
                    src_uses[src_reg->id]--;
                }
                continue;
            }
            // Every remaining destination is read by another pending copy (pure cycle).
            // Save one destination into a fresh temporary register to break the cycle.
            VReg broken = pending.front().dst;
            VReg temp{target_.register_count++};
            result.push_back(Copy{temp, broken});
            size_t rewritten = 0;
            for (auto& copy: pending) {
                if (auto* src_reg = std::get_if<VReg>(&copy.src); src_reg && src_reg->id == broken.id) {
                    copy.src = temp;
                    rewritten++;
                }
            }
            src_uses[broken.id] = 0;
            src_uses[temp.id] = rewritten;
        }
        return result;
    }

    void eliminatePhis() {
        std::unordered_map<ir::BlockId, size_t> block_index;
        std::unordered_map<ir::BlockId, size_t> pred_count;
        ir::BlockId next_block_id = 0;
        for (size_t i = 0; i < source_.blocks.size(); i++) {
            ir::BlockId id = source_.blocks[i].id;
            block_index.emplace(id, i);
            next_block_id = std::max(next_block_id, id + 1);
            const auto& term = source_.blocks[i].terminator.value();
            if (const auto* br = std::get_if<ir::Br>(&term)) {
                pred_count[br->target]++;
            } else if (const auto* cond = std::get_if<ir::CondBr>(&term)) {
                pred_count[cond->yes]++;
                pred_count[cond->no]++;
            }
        }
        std::map<std::pair<ir::BlockId, ir::BlockId>, std::vector<ParallelCopy>> edge_copies;
        for (const auto& block: source_.blocks) {
            for (const auto& inst: block.instructions) {
                const auto* phi = std::get_if<ir::Phi>(&inst.data);
                if (!phi) {
                    break;
                }
                VReg dst{inst.result.value()};
                std::unordered_set<ir::BlockId> seen_preds;
                for (const auto& edge: phi->incoming) {
                    if (!seen_preds.insert(edge.block).second) {
                        continue;
                    }
                    Operand src = operand(edge.value);
                    if (const auto* src_reg = std::get_if<VReg>(&src); src_reg && src_reg->id == dst.id) {
                        continue;
                    }
                    edge_copies[{edge.block, block.id}].push_back(ParallelCopy{dst, src});
                }
            }
        }
        std::vector<MachineBlock> split_blocks;
        for (auto& [edge, copies]: edge_copies) {
            auto [pred_id, succ_id] = edge;
            auto seq = sequentializeCopies(std::move(copies));
            if (seq.empty()) {
                continue;
            }
            MachineBlock& pred_block = target_.blocks.at(block_index.at(pred_id));
            if (std::holds_alternative<Jump>(pred_block.terminator)) {
                pred_block.instructions.insert(
                    pred_block.instructions.end(),
                    std::make_move_iterator(seq.begin()),
                    std::make_move_iterator(seq.end())
                );
            } else if (auto* br = std::get_if<Branch>(&pred_block.terminator)) {
                if (br->yes == succ_id && br->no == succ_id) {
                    pred_block.instructions.insert(
                        pred_block.instructions.end(),
                        std::make_move_iterator(seq.begin()),
                        std::make_move_iterator(seq.end())
                    );
                } else if (pred_count[succ_id] <= 1) {
                    MachineBlock& succ_block = target_.blocks.at(block_index.at(succ_id));
                    succ_block.instructions.insert(
                        succ_block.instructions.begin(),
                        std::make_move_iterator(seq.begin()),
                        std::make_move_iterator(seq.end())
                    );
                } else {
                    ir::BlockId split_id = next_block_id++;
                    split_blocks.push_back(MachineBlock{split_id, std::move(seq), Jump{succ_id}});
                    if (br->yes == succ_id) {
                        br->yes = split_id;
                    }
                    if (br->no == succ_id) {
                        br->no = split_id;
                    }
                }
            } else {
                throw std::logic_error("phi predecessor block does not branch to phi block");
            }
        }
        for (auto& block: split_blocks) {
            target_.blocks.push_back(std::move(block));
        }
    }

    void select(const ir::Instruction& inst, const ir::Call& data) {
        const auto& callee = module_.functions.at(data.func);
        bool external = isExternal(callee);
        Call call;
        call.target = data.func;
        ir::TypeId return_type = callee.signature.return_type;
        if (isAggregate(return_type)) {
            if (external) {
                throw std::logic_error("external functions cannot return aggregate values");
            }
            auto object_layout = layout_.layoutOf(return_type);
            checkedOffset(object_layout.size);
            FrameIndex object{target_.objects.size()};
            target_.objects.push_back({object_layout.size, object_layout.alignment});
            VReg dest = inst.result ? VReg{*inst.result} : VReg{target_.register_count++};
            emit(FrameAddress{dest, object});
            call.arguments.push_back(dest);
        } else if (inst.result) {
            width(return_type);
            call.result = VReg{*inst.result};
        }
        for (const auto& arg: data.args) {
            if (isAggregate(arg.type)) {
                if (external) {
                    throw std::logic_error("external functions cannot accept aggregate arguments");
                }
                if (!std::holds_alternative<ir::LocalValue>(arg.data)) {
                    throw std::logic_error("aggregate call argument must be a local value");
                }
            } else {
                width(arg.type);
            }
            call.arguments.push_back(operand(arg));
        }
        emit(std::move(call));
    }
};

}

MachineFunction selectInstructions(const ir::Module& module, const ir::Function& function, ir::TargetLayout& layout) {
    return Selector(module, function, layout).run();
}

}
