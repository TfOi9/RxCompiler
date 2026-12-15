#pragma once
#include "codegen/machine_ir.hpp"
#include "ir/function.hpp"
#include "ir/layout.hpp"

namespace codegen {

MachineFunction selectInstructions(const ir::Module& module, const ir::Function& function, ir::TargetLayout& layout);

}
