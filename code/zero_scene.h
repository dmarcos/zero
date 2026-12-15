#pragma once
// What the CPU hands to the GPU every frame. Passed by value: it lands in the shader's constant buffer.

#include "zero_platform.h"

struct v3 { r32 x, y, z; };

#define SCENE_BALL_COUNT 3
#define THREAD_GROUP_SIZE 8 // 8x8 pixels

struct scene_uniforms
{
    u32 *Pixels;
    s32 Width, Height;

    v3 CameraP, CameraX, CameraY, CameraZ;

    r32 CubeCosA, CubeSinA;
    r32 CubeCosB, CubeSinB;

    v3 BallP[SCENE_BALL_COUNT];
    r32 BallRadius[SCENE_BALL_COUNT];
};
