// Placeholder used by CI to compile the runtime without game files.
// The real file is generated from Tungsten.xex by XenonRecomp (same values).
#pragma once
#ifndef PPC_CONFIG_H_INCLUDED
#define PPC_CONFIG_H_INCLUDED

#define PPC_CONFIG_SKIP_LR
#define PPC_CONFIG_CTR_AS_LOCAL
#define PPC_CONFIG_XER_AS_LOCAL
#define PPC_CONFIG_RESERVED_AS_LOCAL
#define PPC_CONFIG_SKIP_MSR
#define PPC_CONFIG_CR_AS_LOCAL
#define PPC_CONFIG_NON_ARGUMENT_AS_LOCAL
#define PPC_CONFIG_NON_VOLATILE_AS_LOCAL

#define PPC_IMAGE_BASE 0x82000000ull
#define PPC_IMAGE_SIZE 0x1830000ull
#define PPC_CODE_BASE 0x824E0000ull
#define PPC_CODE_SIZE 0xE4B0F4ull

#endif
