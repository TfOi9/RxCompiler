#include "codegen/regalloc.hpp"
#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>
#include <unordered_map>

namespace codegen {
namespace {

class BitSet {
public:
    BitSet() = default;
    explicit BitSet(size_t bits): words_((bits + 63) / 64, 0) {}

    void set(size_t bit) {
        words_[bit / 64] |= uint64_t{1} << (bit % 64);
    }

    void reset(size_t bit) {
        words_[bit / 64] &= ~(uint64_t{1} << (bit % 64));
    }

    bool test(size_t bit) const {
        return (words_[bit / 64] & (uint64_t{1} << (bit % 64))) != 0;
    }

    bool unionWith(const BitSet& other) {
        bool changed = false;
        for (size_t i = 0; i < words_.size(); i++) {
            uint64_t merged = words_[i] | other.words_[i];
            if (merged != words_[i]) {
                words_[i] = merged;
                changed = true;
            }
        }
        return changed;
    }

    // Computes dst = use | (out & ~def), returning true if *this changed.
    bool assignLiveIn(const BitSet& use, const BitSet& out, const BitSet& def) {
        bool changed = false;
        for (size_t i = 0; i < words_.size(); i++) {
            uint64_t next = use.words_[i] | (out.words_[i] & ~def.words_[i]);
            if (next != words_[i]) {
                words_[i] = next;
                changed = true;
            }
        }
        return changed;
    }

    template <typename Fn>
    void forEachSetBit(Fn&& fn) const {
        for (size_t w = 0; w < words_.size(); w++) {
            uint64_t word = words_[w];
            while (word != 0) {
                unsigned tz = static_cast<unsigned>(__builtin_ctzll(word));
                fn(w * 64 + tz);
                word &= word - 1;
            }
        }
    }

private:
    std::vector<uint64_t> words_;
};

template <typename Fn>
void forEachOperandVReg(const Operand& op, Fn&& fn) {
    if (const auto* reg = std::get_if<VReg>(&op)) {
        fn(reg->id);
    }
}

template <typename Fn>
void forEachInstUse(const Instruction& inst, Fn&& fn) {
    std::visit([&](const auto& data) {
        using T = std::decay_t<decltype(data)>;
        if constexpr (std::is_same_v<T, Binary>) {
            forEachOperandVReg(data.lhs, fn);
            forEachOperandVReg(data.rhs, fn);
        } else if constexpr (std::is_same_v<T, Copy>) {
            forEachOperandVReg(data.value, fn);
        } else if constexpr (std::is_same_v<T, FrameAddress>) {
            // no uses
        } else if constexpr (std::is_same_v<T, Load>) {
            forEachOperandVReg(data.address, fn);
        } else if constexpr (std::is_same_v<T, Store>) {
            forEachOperandVReg(data.value, fn);
            forEachOperandVReg(data.address, fn);
        } else if constexpr (std::is_same_v<T, MemCopy>) {
            forEachOperandVReg(data.dst, fn);
            forEachOperandVReg(data.src, fn);
        } else if constexpr (std::is_same_v<T, Call>) {
            for (const auto& arg: data.arguments) {
                forEachOperandVReg(arg, fn);
            }
        }
    }, inst);
}

template <typename Fn>
void forEachInstDef(const Instruction& inst, Fn&& fn) {
    std::visit([&](const auto& data) {
        using T = std::decay_t<decltype(data)>;
        if constexpr (std::is_same_v<T, Binary> ||
                      std::is_same_v<T, Copy> ||
                      std::is_same_v<T, FrameAddress> ||
                      std::is_same_v<T, Load>) {
            fn(data.result.id);
        } else if constexpr (std::is_same_v<T, Call>) {
            if (data.result) {
                fn(data.result->id);
            }
        }
    }, inst);
}

template <typename Fn>
void forEachTermUse(const Terminator& term, Fn&& fn) {
    std::visit([&](const auto& data) {
        using T = std::decay_t<decltype(data)>;
        if constexpr (std::is_same_v<T, Branch>) {
            forEachOperandVReg(data.condition, fn);
        } else if constexpr (std::is_same_v<T, Return>) {
            if (data.value) {
                forEachOperandVReg(*data.value, fn);
            }
        }
    }, term);
}

bool isCallLike(const Instruction& inst) {
    if (std::holds_alternative<Call>(inst)) {
        return true;
    }
    if (const auto* copy = std::get_if<MemCopy>(&inst)) {
        return copy->bytes > 0 && copy->usesLibraryCall();
    }
    return false;
}

struct LiveInterval {
    size_t vreg_id = 0;
    int start = std::numeric_limits<int>::max();
    int end = -1;
    bool crosses_call = false;
    std::optional<PhysReg> hint;
};

struct ActiveEntry {
    size_t vreg_id;
    int end;
    PhysReg reg;
};

} // namespace

const char* physRegName(PhysReg reg) {
    switch (reg) {
        case PhysReg::T4: return "t4";
        case PhysReg::T5: return "t5";
        case PhysReg::T6: return "t6";
        case PhysReg::A0: return "a0";
        case PhysReg::A1: return "a1";
        case PhysReg::A2: return "a2";
        case PhysReg::A3: return "a3";
        case PhysReg::A4: return "a4";
        case PhysReg::A5: return "a5";
        case PhysReg::A6: return "a6";
        case PhysReg::A7: return "a7";
        case PhysReg::S0: return "s0";
        case PhysReg::S1: return "s1";
        case PhysReg::S2: return "s2";
        case PhysReg::S3: return "s3";
        case PhysReg::S4: return "s4";
        case PhysReg::S5: return "s5";
        case PhysReg::S6: return "s6";
        case PhysReg::S7: return "s7";
        case PhysReg::S8: return "s8";
        case PhysReg::S9: return "s9";
        case PhysReg::S10: return "s10";
        case PhysReg::S11: return "s11";
        case PhysReg::Count: break;
    }
    throw std::logic_error("unknown RV32 physical register");
}

bool isCalleeSaved(PhysReg reg) {
    return static_cast<uint8_t>(reg) >= static_cast<uint8_t>(PhysReg::S0) &&
           static_cast<uint8_t>(reg) < static_cast<uint8_t>(PhysReg::Count);
}

std::optional<PhysReg> argumentPhysReg(unsigned arg_index) {
    if (arg_index >= 8) {
        return std::nullopt;
    }
    return static_cast<PhysReg>(static_cast<uint8_t>(PhysReg::A0) + arg_index);
}

RegAllocResult allocateRegisters(const MachineFunction& function) {
    RegAllocResult result;
    result.locations.resize(function.register_count);
    if (function.blocks.empty()) {
        return result;
    }

    // 1. Build block ID -> index map and compute reachable RPO block order.
    std::unordered_map<ir::BlockId, size_t> id_to_idx;
    id_to_idx.reserve(function.blocks.size());
    for (size_t i = 0; i < function.blocks.size(); i++) {
        id_to_idx.emplace(function.blocks[i].id, i);
    }

    std::vector<std::vector<size_t>> succs(function.blocks.size());
    for (size_t i = 0; i < function.blocks.size(); i++) {
        const auto& term = function.blocks[i].terminator;
        if (const auto* jmp = std::get_if<Jump>(&term)) {
            succs[i].push_back(id_to_idx.at(jmp->target));
        } else if (const auto* br = std::get_if<Branch>(&term)) {
            size_t yes_idx = id_to_idx.at(br->yes);
            size_t no_idx = id_to_idx.at(br->no);
            succs[i].push_back(yes_idx);
            if (no_idx != yes_idx) {
                succs[i].push_back(no_idx);
            }
        }
    }

    std::vector<bool> visited(function.blocks.size(), false);
    std::vector<size_t> postorder;
    postorder.reserve(function.blocks.size());

    // Iterative DFS to avoid stack overflow on functions with thousands of blocks.
    struct Frame {
        size_t block;
        size_t next_succ;
    };
    std::vector<Frame> dfs_stack;
    visited[0] = true;
    dfs_stack.push_back({0, 0});
    while (!dfs_stack.empty()) {
        auto& top = dfs_stack.back();
        if (top.next_succ < succs[top.block].size()) {
            size_t next = succs[top.block][top.next_succ++];
            if (!visited[next]) {
                visited[next] = true;
                dfs_stack.push_back({next, 0});
            }
        } else {
            postorder.push_back(top.block);
            dfs_stack.pop_back();
        }
    }

    result.block_order.assign(postorder.rbegin(), postorder.rend());
    const size_t num_rpo = result.block_order.size();
    std::vector<size_t> orig_to_rpo(function.blocks.size(), num_rpo);
    for (size_t r = 0; r < num_rpo; r++) {
        orig_to_rpo[result.block_order[r]] = r;
    }

    // 2. Number program points in RPO order and collect call positions.
    // Position 0 is reserved for function entry parameter definitions.
    std::vector<int> block_start(num_rpo, 0);
    std::vector<int> block_end(num_rpo, 0);
    std::vector<int> call_positions;

    int next_pos = 1;
    for (size_t r = 0; r < num_rpo; r++) {
        const auto& block = function.blocks[result.block_order[r]];
        block_start[r] = next_pos;
        for (const auto& inst: block.instructions) {
            int pos = next_pos++;
            if (isCallLike(inst)) {
                call_positions.push_back(pos);
            }
        }
        // Terminator gets its own strictly greater position so any live_out vreg
        // extends strictly past any Call/MemCopy in this block.
        block_end[r] = next_pos++;
    }

    if (function.register_count == 0) {
        return result;
    }

    // 3. Block-level backward liveness analysis on reachable blocks.
    const size_t nregs = function.register_count;
    std::vector<BitSet> use_set(num_rpo, BitSet(nregs));
    std::vector<BitSet> def_set(num_rpo, BitSet(nregs));
    std::vector<BitSet> live_in(num_rpo, BitSet(nregs));
    std::vector<BitSet> live_out(num_rpo, BitSet(nregs));
    std::vector<bool> ever_used(nregs, false);

    for (size_t r = 0; r < num_rpo; r++) {
        const auto& block = function.blocks[result.block_order[r]];
        // Scan instructions in reverse: for each instruction, defs kill uses below,
        // and uses become exposed upward.
        forEachTermUse(block.terminator, [&](size_t id) {
            use_set[r].set(id);
            ever_used[id] = true;
        });
        for (auto it = block.instructions.rbegin(); it != block.instructions.rend(); ++it) {
            forEachInstDef(*it, [&](size_t id) {
                use_set[r].reset(id);
                def_set[r].set(id);
            });
            forEachInstUse(*it, [&](size_t id) {
                use_set[r].set(id);
                ever_used[id] = true;
            });
        }
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t r = num_rpo; r-- > 0;) {
            size_t orig = result.block_order[r];
            for (size_t succ_orig: succs[orig]) {
                size_t succ_r = orig_to_rpo[succ_orig];
                if (succ_r < num_rpo) {
                    if (live_out[r].unionWith(live_in[succ_r])) {
                        changed = true;
                    }
                }
            }
            if (live_in[r].assignLiveIn(use_set[r], live_out[r], def_set[r])) {
                changed = true;
            }
        }
    }

    // 4. Construct conservative live intervals [start, end] for all used VRegs.
    std::vector<int> iv_start(nregs, std::numeric_limits<int>::max());
    std::vector<int> iv_end(nregs, -1);
    auto extend = [&](size_t id, int pos) {
        if (pos < iv_start[id]) {
            iv_start[id] = pos;
        }
        if (pos > iv_end[id]) {
            iv_end[id] = pos;
        }
    };

    std::vector<std::optional<PhysReg>> hints(nregs, std::nullopt);
    for (size_t i = 0; i < function.parameters.size(); i++) {
        size_t id = function.parameters[i].id;
        if (ever_used[id]) {
            extend(id, 0);
            if (auto arg_reg = argumentPhysReg(static_cast<unsigned>(i))) {
                hints[id] = *arg_reg;
            }
        }
    }

    for (size_t r = 0; r < num_rpo; r++) {
        const auto& block = function.blocks[result.block_order[r]];
        live_in[r].forEachSetBit([&](size_t id) {
            extend(id, block_start[r]);
        });
        live_out[r].forEachSetBit([&](size_t id) {
            extend(id, block_end[r]);
        });
        int pos = block_start[r];
        for (const auto& inst: block.instructions) {
            forEachInstUse(inst, [&](size_t id) {
                extend(id, pos);
            });
            forEachInstDef(inst, [&](size_t id) {
                if (ever_used[id]) {
                    extend(id, pos);
                }
            });
            pos++;
        }
        forEachTermUse(block.terminator, [&](size_t id) {
            extend(id, block_end[r]);
        });
    }

    std::vector<LiveInterval> intervals;
    intervals.reserve(nregs);
    for (size_t id = 0; id < nregs; id++) {
        if (!ever_used[id] || iv_end[id] < 0) {
            continue;
        }
        LiveInterval iv;
        iv.vreg_id = id;
        iv.start = iv_start[id];
        iv.end = iv_end[id];
        iv.hint = hints[id];
        // A value crosses a call iff some call point c satisfies start < c < end.
        auto it = std::upper_bound(call_positions.begin(), call_positions.end(), iv.start);
        if (it != call_positions.end() && *it < iv.end) {
            iv.crosses_call = true;
        }
        intervals.push_back(iv);
    }

    std::sort(intervals.begin(), intervals.end(),
              [](const LiveInterval& a, const LiveInterval& b) {
                  if (a.start != b.start) {
                      return a.start < b.start;
                  }
                  if (a.end != b.end) {
                      return a.end < b.end;
                  }
                  return a.vreg_id < b.vreg_id;
              });

    // 5. Dual-pool linear scan (caller-saved + callee-saved).
    // Pop from the back: prefer t4-t6 first, then a7..a0 (reverse order of args).
    std::vector<PhysReg> free_caller = {
        PhysReg::A0, PhysReg::A1, PhysReg::A2, PhysReg::A3,
        PhysReg::A4, PhysReg::A5, PhysReg::A6, PhysReg::A7,
        PhysReg::T6, PhysReg::T5, PhysReg::T4,
    };
    std::vector<PhysReg> free_callee = {
        PhysReg::S11, PhysReg::S10, PhysReg::S9, PhysReg::S8,
        PhysReg::S7,  PhysReg::S6,  PhysReg::S5, PhysReg::S4,
        PhysReg::S3,  PhysReg::S2,  PhysReg::S1, PhysReg::S0,
    };

    std::vector<ActiveEntry> active;
    active.reserve(static_cast<size_t>(PhysReg::Count));

    auto returnReg = [&](PhysReg reg) {
        if (isCalleeSaved(reg)) {
            free_callee.push_back(reg);
        } else {
            free_caller.push_back(reg);
        }
    };

    auto insertActive = [&](const ActiveEntry& entry) {
        auto it = std::lower_bound(
            active.begin(), active.end(), entry,
            [](const ActiveEntry& a, const ActiveEntry& b) { return a.end < b.end; });
        active.insert(it, entry);
    };

    auto takeRegFrom = [](std::vector<PhysReg>& pool, std::optional<PhysReg> hint) -> PhysReg {
        if (hint) {
            auto it = std::find(pool.begin(), pool.end(), *hint);
            if (it != pool.end()) {
                PhysReg reg = *it;
                pool.erase(it);
                return reg;
            }
        }
        PhysReg reg = pool.back();
        pool.pop_back();
        return reg;
    };

    auto allocSpillSlot = [&]() -> uint32_t {
        return result.spill_slot_count++;
    };

    for (const auto& cur: intervals) {
        // Expire finished intervals (strict '<' avoids same-instruction overlap hazards).
        auto exp_end = active.begin();
        while (exp_end != active.end() && exp_end->end < cur.start) {
            returnReg(exp_end->reg);
            ++exp_end;
        }
        if (exp_end != active.begin()) {
            active.erase(active.begin(), exp_end);
        }

        if (cur.crosses_call) {
            if (!free_callee.empty()) {
                PhysReg reg = takeRegFrom(free_callee, std::nullopt);
                result.locations[cur.vreg_id] = {VRegLocation::Kind::Reg, reg, 0};
                insertActive({cur.vreg_id, cur.end, reg});
                continue;
            }
            // No free callee-saved register: find latest-ending callee-saved active interval.
            auto victim = active.end();
            for (auto it = active.end(); it != active.begin();) {
                --it;
                if (isCalleeSaved(it->reg)) {
                    victim = it;
                    break;
                }
            }
            if (victim != active.end() && victim->end > cur.end) {
                PhysReg reg = victim->reg;
                size_t victim_id = victim->vreg_id;
                active.erase(victim);
                result.locations[victim_id] = {VRegLocation::Kind::Spill, PhysReg::T4, allocSpillSlot()};
                result.locations[cur.vreg_id] = {VRegLocation::Kind::Reg, reg, 0};
                insertActive({cur.vreg_id, cur.end, reg});
            } else {
                result.locations[cur.vreg_id] = {VRegLocation::Kind::Spill, PhysReg::T4, allocSpillSlot()};
            }
        } else {
            if (!free_caller.empty()) {
                PhysReg reg = takeRegFrom(free_caller, cur.hint);
                result.locations[cur.vreg_id] = {VRegLocation::Kind::Reg, reg, 0};
                insertActive({cur.vreg_id, cur.end, reg});
                continue;
            }
            if (!free_callee.empty()) {
                PhysReg reg = takeRegFrom(free_callee, std::nullopt);
                result.locations[cur.vreg_id] = {VRegLocation::Kind::Reg, reg, 0};
                insertActive({cur.vreg_id, cur.end, reg});
                continue;
            }
            // Both pools exhausted: spill latest-ending active interval if it ends later.
            if (!active.empty() && active.back().end > cur.end) {
                ActiveEntry victim = active.back();
                active.pop_back();
                result.locations[victim.vreg_id] = {VRegLocation::Kind::Spill, PhysReg::T4, allocSpillSlot()};
                result.locations[cur.vreg_id] = {VRegLocation::Kind::Reg, victim.reg, 0};
                insertActive({cur.vreg_id, cur.end, victim.reg});
            } else {
                result.locations[cur.vreg_id] = {VRegLocation::Kind::Spill, PhysReg::T4, allocSpillSlot()};
            }
        }
    }

    // 6. Collect all callee-saved registers that were actually used.
    std::array<bool, static_cast<size_t>(PhysReg::Count)> used{};
    for (const auto& loc: result.locations) {
        if (loc.kind == VRegLocation::Kind::Reg && isCalleeSaved(loc.reg)) {
            used[static_cast<size_t>(loc.reg)] = true;
        }
    }
    for (size_t i = static_cast<size_t>(PhysReg::S0); i < static_cast<size_t>(PhysReg::Count); i++) {
        if (used[i]) {
            result.used_callee_saved.push_back(static_cast<PhysReg>(i));
        }
    }

    return result;
}

} // namespace codegen
