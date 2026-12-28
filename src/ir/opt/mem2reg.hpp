#pragma once
#include "ir/function.hpp"

namespace ir::opt {

// Promotes non-escaping scalar entry allocas to SSA values and Phis,
// folds redundant bool zext/trunc conversions, and compacts ValueIds.
void runMem2Reg(Module& module);

} // namespace ir::opt
