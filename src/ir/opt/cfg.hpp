#pragma once
#include "ir/function.hpp"
#include "ir/ir_ids.hpp"
#include <cstdint>
#include <limits>
#include <vector>

namespace ir::opt {

struct FunctionCfg {
    static constexpr BlockId kInvalidBlock = std::numeric_limits<BlockId>::max();

    std::vector<std::vector<BlockId>> preds;
    std::vector<std::vector<BlockId>> succs;
    std::vector<BlockId> rpo;
    std::vector<uint32_t> rpo_num;
    std::vector<BlockId> idom;
    std::vector<std::vector<BlockId>> dom_children;
    std::vector<std::vector<BlockId>> dom_frontier;
};

// Removes unreachable basic blocks, folds degenerate CondBr(c, T, T) into Br(T),
// renumbers surviving blocks densely to 0..N-1, and fixes all block references.
void simplifyAndPruneCfg(Function& func);

// Builds CFG adjacency, RPO, Cooper-Harvey-Kennedy dominator tree, and dominance frontiers.
// Requires func.blocks to be non-empty, densely indexed 0..N-1, and all reachable from block 0.
FunctionCfg buildFunctionCfg(const Function& func);

} // namespace ir::opt
