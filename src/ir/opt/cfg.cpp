#include "ir/opt/cfg.hpp"
#include "ir/block.hpp"
#include "ir/instruction.hpp"
#include <algorithm>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>

namespace ir::opt {

namespace {

void deduplicatePhiPredecessor(BasicBlock& block, BlockId pred) {
    for (auto& inst: block.instructions) {
        auto* phi = std::get_if<Phi>(&inst.data);
        if (!phi) {
            break;
        }
        bool seen = false;
        std::vector<PhiIncoming> filtered;
        filtered.reserve(phi->incoming.size());
        for (const auto& edge: phi->incoming) {
            if (edge.block == pred) {
                if (seen) {
                    continue;
                }
                seen = true;
            }
            filtered.push_back(edge);
        }
        phi->incoming = std::move(filtered);
    }
}

} // namespace

void simplifyAndPruneCfg(Function& func) {
    if (func.form != FunctionForm::Definition || func.blocks.empty()) {
        return;
    }

    std::unordered_map<BlockId, size_t> id_to_index;
    id_to_index.reserve(func.blocks.size());
    for (size_t i = 0; i < func.blocks.size(); i++) {
        id_to_index.emplace(func.blocks[i].id, i);
    }

    // 1. Fold degenerate CondBr(c, T, T) into Br(T) and deduplicate T's phi entries.
    for (auto& block: func.blocks) {
        if (!block.terminator.has_value()) {
            continue;
        }
        if (const auto* cond = std::get_if<CondBr>(&*block.terminator); cond && cond->yes == cond->no) {
            BlockId target = cond->yes;
            block.terminator = Br{target};
            deduplicatePhiPredecessor(func.blocks.at(id_to_index.at(target)), block.id);
        }
    }

    // 2. Mark reachable blocks from entry block (index 0) via iterative DFS.
    const size_t n = func.blocks.size();
    std::vector<bool> reachable(n, false);
    std::vector<size_t> stack;
    stack.push_back(0);
    reachable[0] = true;
    while (!stack.empty()) {
        size_t cur = stack.back();
        stack.pop_back();
        const auto& term = func.blocks[cur].terminator;
        if (!term.has_value()) {
            continue;
        }
        auto visit = [&](BlockId target) {
            size_t idx = id_to_index.at(target);
            if (!reachable[idx]) {
                reachable[idx] = true;
                stack.push_back(idx);
            }
        };
        if (const auto* br = std::get_if<Br>(&*term)) {
            visit(br->target);
        } else if (const auto* cond = std::get_if<CondBr>(&*term)) {
            visit(cond->yes);
            visit(cond->no);
        }
    }

    // 3. Build dense new BlockId mapping for reachable blocks.
    std::unordered_map<BlockId, BlockId> old_to_new;
    old_to_new.reserve(n);
    std::vector<BasicBlock> new_blocks;
    new_blocks.reserve(n);
    for (size_t i = 0; i < n; i++) {
        if (!reachable[i]) {
            continue;
        }
        BlockId new_id = static_cast<BlockId>(new_blocks.size());
        old_to_new.emplace(func.blocks[i].id, new_id);
        new_blocks.push_back(std::move(func.blocks[i]));
        new_blocks.back().id = new_id;
    }

    // 4. Rewrite all BlockId references in terminators and Phis (dropping dead predecessors).
    for (auto& block: new_blocks) {
        for (auto& inst: block.instructions) {
            auto* phi = std::get_if<Phi>(&inst.data);
            if (!phi) {
                break;
            }
            std::vector<PhiIncoming> filtered;
            filtered.reserve(phi->incoming.size());
            for (const auto& edge: phi->incoming) {
                if (auto it = old_to_new.find(edge.block); it != old_to_new.end()) {
                    filtered.push_back(PhiIncoming{edge.value, it->second});
                }
            }
            phi->incoming = std::move(filtered);
        }
        if (!block.terminator.has_value()) {
            continue;
        }
        if (auto* br = std::get_if<Br>(&*block.terminator)) {
            br->target = old_to_new.at(br->target);
        } else if (auto* cond = std::get_if<CondBr>(&*block.terminator)) {
            cond->yes = old_to_new.at(cond->yes);
            cond->no = old_to_new.at(cond->no);
        }
    }

    func.blocks = std::move(new_blocks);
}

FunctionCfg buildFunctionCfg(const Function& func) {
    const size_t n = func.blocks.size();
    FunctionCfg cfg;
    cfg.preds.assign(n, {});
    cfg.succs.assign(n, {});
    cfg.rpo_num.assign(n, FunctionCfg::kInvalidBlock);
    cfg.idom.assign(n, FunctionCfg::kInvalidBlock);
    cfg.dom_children.assign(n, {});
    cfg.dom_frontier.assign(n, {});

    if (n == 0) {
        return cfg;
    }

    // 1. Build predecessor/successor lists.
    for (size_t i = 0; i < n; i++) {
        if (func.blocks[i].id != i) {
            throw std::logic_error("CFG analysis requires densely numbered basic blocks");
        }
        const auto& term = func.blocks[i].terminator;
        if (!term.has_value()) {
            continue;
        }
        auto addEdge = [&](BlockId to) {
            cfg.succs[i].push_back(to);
            cfg.preds[to].push_back(static_cast<BlockId>(i));
        };
        if (const auto* br = std::get_if<Br>(&*term)) {
            addEdge(br->target);
        } else if (const auto* cond = std::get_if<CondBr>(&*term)) {
            addEdge(cond->yes);
            if (cond->no != cond->yes) {
                addEdge(cond->no);
            }
        }
    }

    // 2. Iterative DFS for postorder -> reverse postorder (RPO).
    std::vector<bool> visited(n, false);
    std::vector<std::pair<BlockId, size_t>> dfs;
    std::vector<BlockId> postorder;
    postorder.reserve(n);
    visited[0] = true;
    dfs.emplace_back(0, 0);
    while (!dfs.empty()) {
        auto& [u, next_idx] = dfs.back();
        if (next_idx < cfg.succs[u].size()) {
            BlockId v = cfg.succs[u][next_idx++];
            if (!visited[v]) {
                visited[v] = true;
                dfs.emplace_back(v, 0);
            }
        } else {
            postorder.push_back(u);
            dfs.pop_back();
        }
    }
    cfg.rpo.assign(postorder.rbegin(), postorder.rend());
    for (size_t i = 0; i < cfg.rpo.size(); i++) {
        cfg.rpo_num[cfg.rpo[i]] = static_cast<uint32_t>(i);
    }

    // 3. Cooper-Harvey-Kennedy iterative dominator algorithm.
    cfg.idom[0] = 0;
    auto intersect = [&](BlockId b1, BlockId b2) -> BlockId {
        while (b1 != b2) {
            while (cfg.rpo_num[b1] > cfg.rpo_num[b2]) {
                b1 = cfg.idom[b1];
            }
            while (cfg.rpo_num[b2] > cfg.rpo_num[b1]) {
                b2 = cfg.idom[b2];
            }
        }
        return b1;
    };

    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t i = 1; i < cfg.rpo.size(); i++) {
            BlockId b = cfg.rpo[i];
            BlockId new_idom = FunctionCfg::kInvalidBlock;
            for (BlockId p: cfg.preds[b]) {
                if (cfg.idom[p] == FunctionCfg::kInvalidBlock) {
                    continue;
                }
                if (new_idom == FunctionCfg::kInvalidBlock) {
                    new_idom = p;
                } else {
                    new_idom = intersect(p, new_idom);
                }
            }
            if (cfg.idom[b] != new_idom) {
                cfg.idom[b] = new_idom;
                changed = true;
            }
        }
    }

    // 4. Build dominator tree children.
    for (size_t i = 1; i < cfg.rpo.size(); i++) {
        BlockId b = cfg.rpo[i];
        cfg.dom_children[cfg.idom[b]].push_back(b);
    }

    // 5. Compute dominance frontiers.
    std::vector<std::unordered_set<BlockId>> df_sets(n);
    for (BlockId b: cfg.rpo) {
        if (cfg.preds[b].size() < 2) {
            continue;
        }
        for (BlockId p: cfg.preds[b]) {
            if (cfg.idom[p] == FunctionCfg::kInvalidBlock) {
                continue;
            }
            BlockId runner = p;
            while (runner != cfg.idom[b]) {
                if (df_sets[runner].insert(b).second) {
                    cfg.dom_frontier[runner].push_back(b);
                }
                runner = cfg.idom[runner];
            }
        }
    }

    return cfg;
}

} // namespace ir::opt
