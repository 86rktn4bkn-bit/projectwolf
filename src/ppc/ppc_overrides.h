// Force-included in front of every generated ppc_recomp.*.cpp file (see CMakeLists.txt).
// Hooks the generated code into the projectwolf runtime. Nothing from the game is in here.
#pragma once

#include <cstdint>

struct PPCContext;

// Indirect calls (bctrl/bctr through the function table). The runtime checks the table, then
// host exports (kernel thunks, XexGetProcedureAddress stubs) and logs unknown targets instead of
// jumping into a null pointer.
void WolfIndirectCall(uint32_t target, PPCContext& ctx, uint8_t* base);
#define PPC_CALL_INDIRECT_FUNC(x) WolfIndirectCall(uint32_t(x), ctx, base)
