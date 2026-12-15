#pragma once
// data/scene.shader: what nak_compiler.cpp writes and the driver loads. The machine code follows the header.

#include "zero_platform.h"

#define SHADER_MAGIC 0x5a455230

struct shader_header
{
    u32 Magic;
    u32 CodeSize;
    u32 RegisterCount;
    u32 ThreadGroupSize[3];
};
