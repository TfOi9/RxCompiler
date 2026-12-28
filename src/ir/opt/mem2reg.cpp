#include "ir/opt/mem2reg.hpp"
#include "ir/block.hpp"
#include "ir/instruction.hpp"
#include "ir/ir_ids.hpp"
#include "ir/opt/cfg.hpp"
#include "ir/types.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace ir::opt {

namespace {

bool isScalarType(const TypeTable& types, TypeId type) {
    return types.isInteger(type) || types.isPointer(type);
}

template <typename Fn>
void forEachOperand(Instruction& inst, Fn&& fn) {
    if (auto* load = std::get_if<Load>(&inst.data)) {
        fn(load->address);
    } else if (auto* store = std::get_if<Store>(&inst.data)) {
        fn(store->value);
        fn(store->address);
    } else if (auto* bin = std::get_if<Binary>(&inst.data)) {
        fn(bin->lhs);
        fn(bin->rhs);
    } else if (auto* icmp = std::get_if<ICmp>(&inst.data)) {
        fn(icmp->lhs);
        fn(icmp->rhs);
    } else if (auto* zext = std::get_if<ZExt>(&inst.data)) {
        fn(zext->value);
    } else if (auto* trunc = std::get_if<Trunc>(&inst.data)) {
        fn(trunc->value);
    } else if (auto* gep = std::get_if<Gep>(&inst.data)) {
        fn(gep->base);
        for (auto& idx: gep->indices) {
            fn(idx);
        }
    } else if (auto* call = std::get_if<Call>(&inst.data)) {
        for (auto& arg: call->args) {
            fn(arg);
        }
    } else if (auto* phi = std::get_if<Phi>(&inst.data)) {
        for (auto& edge: phi->incoming) {
            fn(edge.value);
        }
    }
}

template <typename Fn>
void forEachOperand(const Instruction& inst, Fn&& fn) {
    if (const auto* load = std::get_if<Load>(&inst.data)) {
        fn(load->address);
    } else if (const auto* store = std::get_if<Store>(&inst.data)) {
        fn(store->value);
        fn(store->address);
    } else if (const auto* bin = std::get_if<Binary>(&inst.data)) {
        fn(bin->lhs);
        fn(bin->rhs);
    } else if (const auto* icmp = std::get_if<ICmp>(&inst.data)) {
        fn(icmp->lhs);
        fn(icmp->rhs);
    } else if (const auto* zext = std::get_if<ZExt>(&inst.data)) {
        fn(zext->value);
    } else if (const auto* trunc = std::get_if<Trunc>(&inst.data)) {
        fn(trunc->value);
    } else if (const auto* gep = std::get_if<Gep>(&inst.data)) {
        fn(gep->base);
        for (const auto& idx: gep->indices) {
            fn(idx);
        }
    } else if (const auto* call = std::get_if<Call>(&inst.data)) {
        for (const auto& arg: call->args) {
            fn(arg);
        }
    } else if (const auto* phi = std::get_if<Phi>(&inst.data)) {
        for (const auto& edge: phi->incoming) {
            fn(edge.value);
        }
    }
}

template <typename Fn>
void forEachTerminatorOperand(Terminator& term, Fn&& fn) {
    if (auto* cond = std::get_if<CondBr>(&term)) {
        fn(cond->condition);
    } else if (auto* ret = std::get_if<Ret>(&term); ret && ret->value.has_value()) {
        fn(*ret->value);
    }
}

template <typename Fn>
void forEachTerminatorOperand(const Terminator& term, Fn&& fn) {
    if (const auto* cond = std::get_if<CondBr>(&term)) {
        fn(cond->condition);
    } else if (const auto* ret = std::get_if<Ret>(&term); ret && ret->value.has_value()) {
        fn(*ret->value);
    }
}

Operand resolveReplacement(Operand op, const std::unordered_map<ValueId, Operand>& replacements) {
    while (const auto* local = std::get_if<LocalValue>(&op.data)) {
        auto it = replacements.find(local->id);
        if (it == replacements.end()) {
            break;
        }
        op = it->second;
    }
    return op;
}

void applyReplacements(Function& func, const std::unordered_map<ValueId, Operand>& replacements) {
    if (replacements.empty()) {
        return;
    }
    for (auto& block: func.blocks) {
        for (auto& inst: block.instructions) {
            forEachOperand(inst, [&](Operand& op) {
                op = resolveReplacement(op, replacements);
            });
        }
        if (block.terminator.has_value()) {
            forEachTerminatorOperand(*block.terminator, [&](Operand& op) {
                op = resolveReplacement(op, replacements);
            });
        }
    }
}

struct PromotableAlloca {
    ValueId value_id;
    TypeId type;
    std::vector<BlockId> def_blocks;
    bool has_load = false;
    std::optional<BlockId> single_block;
    bool multi_block = false;
};

void recordAllocaBlock(PromotableAlloca& info, BlockId block) {
    if (!info.single_block.has_value()) {
        info.single_block = block;
    } else if (*info.single_block != block) {
        info.multi_block = true;
    }
}

void promoteFunction(const Module& module, Function& func) {
    if (func.form != FunctionForm::Definition || func.blocks.empty()) {
        return;
    }

    simplifyAndPruneCfg(func);
    const FunctionCfg cfg = buildFunctionCfg(func);
    const size_t num_blocks = func.blocks.size();

    // 1. Collect candidate scalar allocas in the entry block.
    std::unordered_map<ValueId, TypeId> candidate_types;
    std::vector<ValueId> candidate_order;
    for (const auto& inst: func.blocks.front().instructions) {
        const auto* alloca = std::get_if<Alloca>(&inst.data);
        if (!alloca || !inst.result.has_value()) {
            continue;
        }
        if (isScalarType(module.types, alloca->type)) {
            candidate_types.emplace(*inst.result, alloca->type);
            candidate_order.push_back(*inst.result);
        }
    }
    if (candidate_order.empty()) {
        return;
    }

    // 2. Escape analysis: disqualify any candidate used outside exact-typed Load/Store addresses.
    std::unordered_set<ValueId> disqualified;
    auto checkEscaping = [&](const Operand& op) {
        if (const auto* local = std::get_if<LocalValue>(&op.data)) {
            if (candidate_types.count(local->id)) {
                disqualified.insert(local->id);
            }
        }
    };

    for (const auto& block: func.blocks) {
        for (const auto& inst: block.instructions) {
            if (const auto* load = std::get_if<Load>(&inst.data)) {
                if (const auto* local = std::get_if<LocalValue>(&load->address.data)) {
                    if (auto it = candidate_types.find(local->id); it != candidate_types.end()) {
                        if (load->type != it->second) {
                            disqualified.insert(local->id);
                        }
                    }
                }
            } else if (const auto* store = std::get_if<Store>(&inst.data)) {
                checkEscaping(store->value);
                if (const auto* local = std::get_if<LocalValue>(&store->address.data)) {
                    if (auto it = candidate_types.find(local->id); it != candidate_types.end()) {
                        if (store->value.type != it->second) {
                            disqualified.insert(local->id);
                        }
                    }
                }
            } else {
                forEachOperand(inst, checkEscaping);
            }
        }
        if (block.terminator.has_value()) {
            forEachTerminatorOperand(*block.terminator, checkEscaping);
        }
    }

    std::vector<PromotableAlloca> allocas;
    std::unordered_map<ValueId, size_t> val_to_alloca;
    for (ValueId id: candidate_order) {
        if (disqualified.count(id)) {
            continue;
        }
        size_t idx = allocas.size();
        allocas.push_back(PromotableAlloca{id, candidate_types.at(id), {}, false, std::nullopt, false});
        val_to_alloca.emplace(id, idx);
    }
    if (allocas.empty()) {
        return;
    }

    const size_t num_allocas = allocas.size();

    // 3. Collect per-block def/use summaries for pruned-SSA liveness.
    // Use bit-packed uint64_t words for fast liveness propagation.
    const size_t words = (num_allocas + 63) / 64;
    std::vector<std::vector<uint64_t>> use_before_def(num_blocks, std::vector<uint64_t>(words, 0));
    std::vector<std::vector<uint64_t>> killed(num_blocks, std::vector<uint64_t>(words, 0));

    auto setBit = [](std::vector<uint64_t>& bits, size_t idx) {
        bits[idx / 64] |= (uint64_t{1} << (idx % 64));
    };
    auto testBit = [](const std::vector<uint64_t>& bits, size_t idx) -> bool {
        return (bits[idx / 64] & (uint64_t{1} << (idx % 64))) != 0;
    };

    for (BlockId b = 0; b < num_blocks; b++) {
        for (const auto& inst: func.blocks[b].instructions) {
            if (const auto* load = std::get_if<Load>(&inst.data)) {
                if (const auto* local = std::get_if<LocalValue>(&load->address.data)) {
                    if (auto it = val_to_alloca.find(local->id); it != val_to_alloca.end()) {
                        size_t a = it->second;
                        allocas[a].has_load = true;
                        recordAllocaBlock(allocas[a], b);
                        if (!testBit(killed[b], a)) {
                            setBit(use_before_def[b], a);
                        }
                    }
                }
            } else if (const auto* store = std::get_if<Store>(&inst.data)) {
                if (const auto* local = std::get_if<LocalValue>(&store->address.data)) {
                    if (auto it = val_to_alloca.find(local->id); it != val_to_alloca.end()) {
                        size_t a = it->second;
                        recordAllocaBlock(allocas[a], b);
                        if (!testBit(killed[b], a)) {
                            setBit(killed[b], a);
                            allocas[a].def_blocks.push_back(b);
                        }
                    }
                }
            }
        }
    }

    // Backward liveness fixed-point on reverse RPO.
    std::vector<std::vector<uint64_t>> live_in(num_blocks, std::vector<uint64_t>(words, 0));
    std::vector<std::vector<uint64_t>> live_out(num_blocks, std::vector<uint64_t>(words, 0));
    bool liveness_changed = true;
    while (liveness_changed) {
        liveness_changed = false;
        for (size_t ri = cfg.rpo.size(); ri-- > 0;) {
            BlockId b = cfg.rpo[ri];
            for (size_t w = 0; w < words; w++) {
                uint64_t out_w = 0;
                for (BlockId s: cfg.succs[b]) {
                    out_w |= live_in[s][w];
                }
                uint64_t in_w = use_before_def[b][w] | (out_w & ~killed[b][w]);
                if (out_w != live_out[b][w] || in_w != live_in[b][w]) {
                    live_out[b][w] = out_w;
                    live_in[b][w] = in_w;
                    liveness_changed = true;
                }
            }
        }
    }

    // 4. Insert pruned Phis using Iterated Dominance Frontier.
    std::unordered_map<ValueId, size_t> phi_to_alloca;
    std::vector<bool> has_phi(num_blocks, false);
    std::vector<bool> in_worklist(num_blocks, false);
    std::vector<BlockId> worklist;

    for (size_t a = 0; a < num_allocas; a++) {
        if (!allocas[a].has_load || !allocas[a].multi_block) {
            continue;
        }
        std::fill(has_phi.begin(), has_phi.end(), false);
        std::fill(in_worklist.begin(), in_worklist.end(), false);
        worklist.clear();
        for (BlockId def_b: allocas[a].def_blocks) {
            in_worklist[def_b] = true;
            worklist.push_back(def_b);
        }
        while (!worklist.empty()) {
            BlockId x = worklist.back();
            worklist.pop_back();
            for (BlockId y: cfg.dom_frontier[x]) {
                if (y == 0 || has_phi[y] || !testBit(live_in[y], a)) {
                    continue;
                }
                ValueId phi_id = static_cast<ValueId>(func.value_types.size());
                func.value_types.push_back(allocas[a].type);
                func.blocks[y].instructions.insert(
                    func.blocks[y].instructions.begin(),
                    Instruction{phi_id, Phi{allocas[a].type, {}}}
                );
                phi_to_alloca.emplace(phi_id, a);
                has_phi[y] = true;
                if (!in_worklist[y]) {
                    in_worklist[y] = true;
                    worklist.push_back(y);
                }
            }
        }
    }

    // 5. Rename along dominator tree (iterative DFS) and collect erased instructions.
    std::vector<std::vector<Operand>> def_stacks(num_allocas);
    for (size_t a = 0; a < num_allocas; a++) {
        def_stacks[a].push_back(Operand{allocas[a].type, Undef{}});
    }
    std::unordered_map<ValueId, Operand> replacements;
    std::vector<std::vector<bool>> erase_mask(num_blocks);
    for (BlockId b = 0; b < num_blocks; b++) {
        erase_mask[b].assign(func.blocks[b].instructions.size(), false);
    }

    struct RenameFrame {
        BlockId block;
        size_t next_child;
        std::vector<std::pair<size_t, size_t>> pushes; // (alloca_idx, count)
    };

    auto processBlock = [&](BlockId b, std::vector<std::pair<size_t, size_t>>& pushes) {
        std::unordered_map<size_t, size_t> push_counts;
        auto pushDef = [&](size_t a, Operand val) {
            def_stacks[a].push_back(val);
            push_counts[a]++;
        };

        auto& insts = func.blocks[b].instructions;
        for (size_t i = 0; i < insts.size(); i++) {
            auto& inst = insts[i];
            if (std::holds_alternative<Phi>(inst.data)) {
                if (inst.result.has_value()) {
                    if (auto it = phi_to_alloca.find(*inst.result); it != phi_to_alloca.end()) {
                        size_t a = it->second;
                        pushDef(a, Operand{allocas[a].type, LocalValue{*inst.result, func.id}});
                    }
                }
                continue;
            }
            if (std::holds_alternative<Alloca>(inst.data)) {
                if (inst.result.has_value() && val_to_alloca.count(*inst.result)) {
                    erase_mask[b][i] = true;
                }
                continue;
            }
            if (auto* load = std::get_if<Load>(&inst.data)) {
                if (const auto* local = std::get_if<LocalValue>(&load->address.data)) {
                    if (auto it = val_to_alloca.find(local->id); it != val_to_alloca.end()) {
                        size_t a = it->second;
                        replacements.emplace(*inst.result, def_stacks[a].back());
                        erase_mask[b][i] = true;
                        continue;
                    }
                }
            }
            if (auto* store = std::get_if<Store>(&inst.data)) {
                store->value = resolveReplacement(store->value, replacements);
                if (const auto* local = std::get_if<LocalValue>(&store->address.data)) {
                    if (auto it = val_to_alloca.find(local->id); it != val_to_alloca.end()) {
                        pushDef(it->second, store->value);
                        erase_mask[b][i] = true;
                        continue;
                    }
                }
                store->address = resolveReplacement(store->address, replacements);
                continue;
            }
            forEachOperand(inst, [&](Operand& op) {
                op = resolveReplacement(op, replacements);
            });
        }
        if (func.blocks[b].terminator.has_value()) {
            forEachTerminatorOperand(*func.blocks[b].terminator, [&](Operand& op) {
                op = resolveReplacement(op, replacements);
            });
        }

        // Fill incoming edges for mem2reg-inserted Phis in all successor blocks.
        for (BlockId succ: cfg.succs[b]) {
            for (auto& inst: func.blocks[succ].instructions) {
                auto* phi = std::get_if<Phi>(&inst.data);
                if (!phi) {
                    break;
                }
                if (!inst.result.has_value()) {
                    continue;
                }
                if (auto it = phi_to_alloca.find(*inst.result); it != phi_to_alloca.end()) {
                    size_t a = it->second;
                    phi->incoming.push_back(PhiIncoming{def_stacks[a].back(), b});
                }
            }
        }

        pushes.reserve(push_counts.size());
        for (const auto& kv: push_counts) {
            pushes.push_back(kv);
        }
    };

    std::vector<RenameFrame> dfs;
    dfs.push_back(RenameFrame{0, 0, {}});
    processBlock(0, dfs.back().pushes);

    while (!dfs.empty()) {
        auto& frame = dfs.back();
        if (frame.next_child < cfg.dom_children[frame.block].size()) {
            BlockId child = cfg.dom_children[frame.block][frame.next_child++];
            dfs.push_back(RenameFrame{child, 0, {}});
            processBlock(child, dfs.back().pushes);
        } else {
            for (const auto& [a, count]: frame.pushes) {
                def_stacks[a].resize(def_stacks[a].size() - count);
            }
            dfs.pop_back();
        }
    }

    // 6. Erase promoted allocas/loads/stores and resolve any remaining uses (including pre-existing Phis).
    for (BlockId b = 0; b < num_blocks; b++) {
        auto& insts = func.blocks[b].instructions;
        std::vector<Instruction> kept;
        kept.reserve(insts.size());
        for (size_t i = 0; i < insts.size(); i++) {
            if (!erase_mask[b][i]) {
                kept.push_back(std::move(insts[i]));
            }
        }
        insts = std::move(kept);
    }
    applyReplacements(func, replacements);
}

void simplifyBoolConversions(const Module& module, Function& func) {
    if (func.form != FunctionForm::Definition || func.blocks.empty()) {
        return;
    }

    const TypeId i1 = module.types.i1();
    const TypeId i8 = module.types.i8();

    // First pass: collect zext i1 -> i8 definitions and fold constant/undef zexts.
    std::unordered_map<ValueId, Operand> zext_source;
    std::unordered_map<ValueId, Operand> replacements;

    for (const auto& block: func.blocks) {
        for (const auto& inst: block.instructions) {
            if (const auto* zext = std::get_if<ZExt>(&inst.data)) {
                if (inst.result.has_value() && zext->value.type == i1 && zext->type == i8) {
                    if (const auto* imm = std::get_if<Immediate>(&zext->value.data)) {
                        replacements.emplace(*inst.result, Operand{i8, Immediate{imm->bits & 1u}});
                    } else if (std::holds_alternative<Undef>(zext->value.data)) {
                        replacements.emplace(*inst.result, Operand{i8, Undef{}});
                    } else {
                        zext_source.emplace(*inst.result, zext->value);
                    }
                }
            }
        }
    }

    // Second pass: fold trunc i8 -> i1 over constants, undefs, and zext i1 -> i8 sources.
    for (const auto& block: func.blocks) {
        for (const auto& inst: block.instructions) {
            if (const auto* trunc = std::get_if<Trunc>(&inst.data)) {
                if (!inst.result.has_value() || trunc->type != i1) {
                    continue;
                }
                Operand src = resolveReplacement(trunc->value, replacements);
                if (const auto* imm = std::get_if<Immediate>(&src.data)) {
                    replacements.emplace(*inst.result, Operand{i1, Immediate{imm->bits & 1u}});
                } else if (std::holds_alternative<Undef>(src.data)) {
                    replacements.emplace(*inst.result, Operand{i1, Undef{}});
                } else if (const auto* local = std::get_if<LocalValue>(&src.data)) {
                    if (auto it = zext_source.find(local->id); it != zext_source.end()) {
                        replacements.emplace(*inst.result, resolveReplacement(it->second, replacements));
                    }
                }
            }
        }
    }

    if (replacements.empty()) {
        return;
    }

    applyReplacements(func, replacements);

    // Count uses and erase dead ZExt/Trunc instructions.
    std::vector<uint32_t> use_count(func.value_types.size(), 0);
    auto countOp = [&](const Operand& op) {
        if (const auto* local = std::get_if<LocalValue>(&op.data)) {
            if (local->id < use_count.size()) {
                use_count[local->id]++;
            }
        }
    };
    for (const auto& block: func.blocks) {
        for (const auto& inst: block.instructions) {
            forEachOperand(inst, countOp);
        }
        if (block.terminator.has_value()) {
            forEachTerminatorOperand(*block.terminator, countOp);
        }
    }

    for (auto& block: func.blocks) {
        std::vector<Instruction> kept;
        kept.reserve(block.instructions.size());
        for (auto& inst: block.instructions) {
            bool is_cast = std::holds_alternative<ZExt>(inst.data) || std::holds_alternative<Trunc>(inst.data);
            if (is_cast && inst.result.has_value() && use_count[*inst.result] == 0) {
                continue;
            }
            kept.push_back(std::move(inst));
        }
        block.instructions = std::move(kept);
    }
}

void compactValues(Function& func) {
    if (func.form != FunctionForm::Definition) {
        return;
    }

    std::vector<ValueId> old_to_new(func.value_types.size(), std::numeric_limits<ValueId>::max());
    std::vector<TypeId> new_types;
    new_types.reserve(func.value_types.size());

    // Parameters retain 0..P-1.
    for (auto& param: func.parameters) {
        ValueId new_id = static_cast<ValueId>(new_types.size());
        old_to_new[param.value] = new_id;
        param.value = new_id;
        new_types.push_back(param.type);
    }

    // Renumber all surviving instruction results densely.
    for (auto& block: func.blocks) {
        for (auto& inst: block.instructions) {
            if (!inst.result.has_value()) {
                continue;
            }
            ValueId old_id = *inst.result;
            ValueId new_id = static_cast<ValueId>(new_types.size());
            old_to_new[old_id] = new_id;
            *inst.result = new_id;
            new_types.push_back(func.value_types[old_id]);
        }
    }

    auto remap = [&](Operand& op) {
        if (auto* local = std::get_if<LocalValue>(&op.data)) {
            local->id = old_to_new[local->id];
        }
    };

    for (auto& block: func.blocks) {
        for (auto& inst: block.instructions) {
            forEachOperand(inst, remap);
        }
        if (block.terminator.has_value()) {
            forEachTerminatorOperand(*block.terminator, remap);
        }
    }

    func.value_types = std::move(new_types);
}

} // namespace

void runMem2Reg(Module& module) {
    for (auto& func: module.functions) {
        if (func.form != FunctionForm::Definition || func.blocks.empty()) {
            continue;
        }
        promoteFunction(module, func);
        simplifyBoolConversions(module, func);
        compactValues(func);
    }
}

} // namespace ir::opt
