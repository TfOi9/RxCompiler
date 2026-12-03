#pragma once
#include "ir/function.hpp"
#include <iosfwd>

namespace codegen {

void emitRv32Assembly(const ir::Module& module, std::ostream& out);

}
