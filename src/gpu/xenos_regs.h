// Xenos register indices (dword index into the register file at 0x7FC80000).
#pragma once

#include <cstdint>

namespace wolf::xenos
{
    enum Reg : uint32_t
    {
        RB_SURFACE_INFO = 0x2000,
        RB_COLOR_INFO = 0x2001,
        RB_DEPTH_INFO = 0x2002,
        RB_COLOR1_INFO = 0x2003,
        RB_COLOR2_INFO = 0x2004,
        RB_COLOR3_INFO = 0x2005,
        PA_SC_WINDOW_OFFSET = 0x2080,
        PA_SC_WINDOW_SCISSOR_TL = 0x2081,
        PA_SC_WINDOW_SCISSOR_BR = 0x2082,
        VGT_MAX_VTX_INDX = 0x2100,
        VGT_MIN_VTX_INDX = 0x2101,
        VGT_INDX_OFFSET = 0x2102,
        VGT_MULTI_PRIM_IB_RESET_INDX = 0x2103,
        RB_COLOR_MASK = 0x2104,
        RB_BLEND_RED = 0x2105,
        RB_BLEND_GREEN = 0x2106,
        RB_BLEND_BLUE = 0x2107,
        RB_BLEND_ALPHA = 0x2108,
        RB_STENCILREFMASK = 0x210D,
        RB_ALPHA_REF = 0x210E,
        PA_CL_VPORT_XSCALE = 0x210F,
        PA_CL_VPORT_XOFFSET = 0x2110,
        PA_CL_VPORT_YSCALE = 0x2111,
        PA_CL_VPORT_YOFFSET = 0x2112,
        PA_CL_VPORT_ZSCALE = 0x2113,
        PA_CL_VPORT_ZOFFSET = 0x2114,
        SQ_PROGRAM_CNTL = 0x2180,
        SQ_CONTEXT_MISC = 0x2181,
        RB_DEPTHCONTROL = 0x2200,
        RB_BLENDCONTROL0 = 0x2201,
        RB_COLORCONTROL = 0x2202,
        PA_CL_CLIP_CNTL = 0x2204,
        PA_SU_SC_MODE_CNTL = 0x2205,
        PA_CL_VTE_CNTL = 0x2206,
        RB_MODECONTROL = 0x2208,
        RB_BLENDCONTROL1 = 0x2209,
        RB_BLENDCONTROL2 = 0x220A,
        RB_BLENDCONTROL3 = 0x220B,
        RB_COPY_CONTROL = 0x2318,
        RB_COPY_DEST_BASE = 0x2319,
        RB_COPY_DEST_PITCH = 0x231A,
        RB_COPY_DEST_INFO = 0x231B,
        RB_DEPTH_CLEAR = 0x231D,
        RB_COLOR_CLEAR = 0x231E,
        RB_COLOR_CLEAR_LO = 0x231F,
        SHADER_CONSTANT_000_X = 0x4000,   // 512 float4 (VS 0-255, PS 256-511)
        SHADER_CONSTANT_FETCH_00_0 = 0x4800,
        SHADER_CONSTANT_BOOL_000_031 = 0x4900,
        SHADER_CONSTANT_LOOP_00 = 0x4908,
    };

    enum PrimitiveType : uint32_t
    {
        kPointList = 1, kLineList = 2, kLineStrip = 3, kTriangleList = 4, kTriangleFan = 5,
        kTriangleStrip = 6, kRectangleList = 8, kLineLoop = 12, kQuadList = 13, kQuadStrip = 14,
    };
}
