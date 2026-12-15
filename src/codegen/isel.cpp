#include "codegen/isel.hpp"
#include <stdexcept>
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
    return uint32_t{0};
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

Terminator terminator(const ir::Ret& ret) {
    Return result;
    if (ret.value) {
        result.value = operand(*ret.value);
    }
    return result;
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
        if (source_.signature.return_type != module_.types.none()) {
            width(source_.signature.return_type);
        }
        for (const auto& parameter: source_.parameters) {
            width(parameter.type);
            target_.parameters.push_back(VReg{parameter.value});
        }
        for (const auto& block: source_.blocks) {
            target_.blocks.push_back({block.id, {}, std::visit([](const auto& br) {
                return terminator(br);
            }, block.terminator.value())});
            for (const auto& inst: block.instructions) {
                std::visit([&](const auto& data) { select(inst, data); }, inst.data);
            }
        }
        return std::move(target_);
    }

private:
    const ir::Module& module_;
    ir::TargetLayout& layout_;
    const ir::Function& source_;
    MachineFunction target_;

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
        unsigned bits = width(data.type);
        VReg dest{inst.result.value()};
        VReg loaded = bits == 1 ? VReg{target_.register_count++} : dest;
        emit(Load{loaded, operand(data.address), bits == 32 ? 4u : 1u, data.align});
        if (bits == 1) {
            narrow(dest, loaded, bits);
        }
    }

    void select(const ir::Instruction&, const ir::Store& data) {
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

    void select(const ir::Instruction&, const ir::Gep&) {
        throw std::logic_error("getelementptr requires aggregate address lowering");
    }

    void select(const ir::Instruction& inst, const ir::Call& data) {
        Call call;
        call.target = data.func;
        if (inst.result) {
            width(source_.value_types.at(*inst.result));
            call.result = VReg{*inst.result};
        }
        for (const auto& arg: data.args) {
            width(arg.type);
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
