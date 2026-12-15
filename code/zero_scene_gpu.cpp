// The renderer. This file runs on the GPU: clang (LLVM) compiles it, nak_compiler.cpp makes machine code out of that.
// One thread per pixel, each one sphere traces a distance field.

#include "zero_scene.h"

#define gpu_function static inline __attribute__((device, always_inline))

gpu_function r32 SquareRoot(r32 A) { return __nvvm_sqrt_rn_f(A); }
gpu_function r32 Floor(r32 A) { return __nvvm_floor_f(A); }
gpu_function r32 AbsoluteValue(r32 A) { return __nvvm_fabs_f(A); }
gpu_function r32 Min(r32 A, r32 B) { return __nvvm_fmin_f(A, B); }
gpu_function r32 Max(r32 A, r32 B) { return __nvvm_fmax_f(A, B); }
gpu_function r32 Clamp01(r32 A) { return Min(Max(A, 0.0f), 1.0f); }
gpu_function r32 Square(r32 A) { return A*A; }
gpu_function r32 Lerp(r32 A, r32 t, r32 B) { return A + (B - A)*t; }
gpu_function r32 Pow(r32 A, r32 B) { return __nvvm_ex2_approx_f(B*__nvvm_lg2_approx_f(Max(A, 1e-6f))); }

gpu_function v3 V3(r32 x, r32 y, r32 z) { v3 Result = {x, y, z}; return Result; }
gpu_function v3 operator+(v3 A, v3 B) { return V3(A.x + B.x, A.y + B.y, A.z + B.z); }
gpu_function v3 operator-(v3 A, v3 B) { return V3(A.x - B.x, A.y - B.y, A.z - B.z); }
gpu_function v3 operator*(v3 A, r32 B) { return V3(A.x*B, A.y*B, A.z*B); }
gpu_function v3 operator*(v3 A, v3 B) { return V3(A.x*B.x, A.y*B.y, A.z*B.z); }
gpu_function r32 Dot(v3 A, v3 B) { return A.x*B.x + A.y*B.y + A.z*B.z; }
gpu_function r32 Length(v3 A) { return SquareRoot(Dot(A, A)); }
gpu_function v3 Normalize(v3 A) { return A*(1.0f / Length(A)); }
gpu_function v3 Lerp(v3 A, r32 t, v3 B) { return A + (B - A)*t; }

#define SUN_DIRECTION V3(0.480f, 0.720f, -0.500f)
#define FAR_DISTANCE 14.0f

gpu_function r32
SmoothUnion(r32 A, r32 B, r32 Softness)
{
    r32 h = Max(Softness - AbsoluteValue(A - B), 0.0f) / Softness;
    return Min(A, B) - h*h*Softness*0.25f;
}

gpu_function r32
SceneDistance(scene_uniforms *Scene, v3 P)
{
    // a rounded cube, spinning around two axes
    r32 x = P.x*Scene->CubeCosA - P.z*Scene->CubeSinA;
    r32 w = P.x*Scene->CubeSinA + P.z*Scene->CubeCosA;
    r32 v = P.y - 1.35f;
    r32 y = v*Scene->CubeCosB - w*Scene->CubeSinB;
    r32 z = v*Scene->CubeSinB + w*Scene->CubeCosB;
    v3 q = V3(AbsoluteValue(x) - 0.52f, AbsoluteValue(y) - 0.52f, AbsoluteValue(z) - 0.52f);
    r32 Result = Length(V3(Max(q.x, 0.0f), Max(q.y, 0.0f), Max(q.z, 0.0f)))
               + Min(Max(q.x, Max(q.y, q.z)), 0.0f) - 0.16f;

    // the balls melt into it
    for(s32 Ball = 0; Ball < SCENE_BALL_COUNT; ++Ball)
    {
        Result = SmoothUnion(Result, Length(P - Scene->BallP[Ball]) - Scene->BallRadius[Ball], 0.55f);
    }
    return Result;
}

gpu_function v3
SceneNormal(scene_uniforms *Scene, v3 P)
{
    r32 e = 0.002f;
    v3 A = V3(e, -e, -e), B = V3(-e, -e, e), C = V3(-e, e, -e), D = V3(e, e, e);
    return Normalize(A*SceneDistance(Scene, P + A) + B*SceneDistance(Scene, P + B) +
                     C*SceneDistance(Scene, P + C) + D*SceneDistance(Scene, P + D));
}

gpu_function v3
SkyColor(v3 Ray)
{
    r32 Glow = Square(Square(Square(Clamp01(Dot(Ray, SUN_DIRECTION)))));
    r32 Disc = Square(Square(Square(Glow)));
    v3 Result = Lerp(V3(0.95f, 0.55f, 0.42f), SquareRoot(Clamp01(Ray.y)), V3(0.10f, 0.16f, 0.38f));
    return Result + V3(1.0f, 0.7f, 0.4f)*(Glow*0.35f) + V3(1.2f, 1.2f, 1.2f)*Disc;
}

gpu_function v3
FloorColor(scene_uniforms *Scene, v3 Origin, v3 Ray)
{
    r32 t = Min(Origin.y / Max(-Ray.y, 1e-3f), 60.0f);
    v3 P = V3(Origin.x + Ray.x*t, 0.0f, Origin.z + Ray.z*t);
    s32 Checker = ((s32)Floor(P.x*0.8f) + (s32)Floor(P.z*0.8f)) & 1;

    // soft shadow: how close does the way to the sun get to something?
    r32 Light = 1.0f;
    r32 Distance = 0.05f;
    for(s32 Step = 0; Step < 32; ++Step)
    {
        r32 h = SceneDistance(Scene, P + SUN_DIRECTION*Distance);
        Light = Min(Light, 7.0f*h / Distance);
        Distance += Min(Max(h, 0.04f), 0.5f);
    }
    r32 Occlusion = Min(Max(SceneDistance(Scene, P)*0.9f + 0.35f, 0.3f), 1.0f);
    r32 Fog = 1.0f - __nvvm_ex2_approx_f(-0.1f*t);

    v3 Result = Checker ? V3(0.85f, 0.80f, 0.74f) : V3(0.10f, 0.12f, 0.20f);
    return Lerp(Result*((0.22f + 0.78f*Clamp01(Light))*Occlusion), Fog, SkyColor(Ray));
}

gpu_function v3
TraceRay(scene_uniforms *Scene, v3 Origin, v3 Ray)
{
    r32 t = 0.0f;
    r32 h = 1.0f;
    for(s32 Step = 0; (Step < 128) && (h > 0.0005f) && (t < FAR_DISTANCE); ++Step)
    {
        h = SceneDistance(Scene, Origin + Ray*t);
        t += h;
    }

    if(t >= FAR_DISTANCE)
    {
        return (Ray.y < 0.0f) ? FloorColor(Scene, Origin, Ray) : SkyColor(Ray);
    }

    // polished metal: it shows what it reflects, tinted by the direction it faces
    v3 P = Origin + Ray*t;
    v3 N = SceneNormal(Scene, P);
    v3 Bounce = Ray - N*(2.0f*Dot(Ray, N));
    v3 Reflection = (Bounce.y < 0.0f) ? FloorColor(Scene, P, Bounce) : SkyColor(Bounce);

    r32 Facing = Clamp01(N.y*0.5f + 0.5f);
    v3 Tint = Lerp(V3(0.75f, 0.12f, 0.95f), Facing, V3(0.15f, 0.95f, 0.95f));
    r32 Fresnel = 0.45f + 0.55f*Square(Square(Clamp01(1.0f + Dot(Ray, N))));
    r32 Diffuse = Clamp01(Dot(N, SUN_DIRECTION));
    r32 Specular = Pow(Clamp01(Dot(Bounce, SUN_DIRECTION)), 48.0f);
    return Reflection*(V3(0.4f, 0.4f, 0.4f) + Tint*0.6f)*Fresnel + Tint*(Diffuse*0.5f + 0.06f) +
           V3(Specular, Specular, Specular);
}

extern "C" __attribute__((global)) void
RenderScene(scene_uniforms Scene)
{
    // no ntid here: that one isn't a register, it's a constant the driver would have to provide
    s32 X = __nvvm_read_ptx_sreg_ctaid_x()*THREAD_GROUP_SIZE + __nvvm_read_ptx_sreg_tid_x();
    s32 Y = __nvvm_read_ptx_sreg_ctaid_y()*THREAD_GROUP_SIZE + __nvvm_read_ptx_sreg_tid_y();
    if((X >= Scene.Width) || (Y >= Scene.Height)) return;

    v3 Color = V3(0, 0, 0);
    for(s32 Sample = 0; Sample < 4; ++Sample) // 2x2 antialiasing
    {
        r32 u = (2.0f*(X + 0.25f + 0.5f*(Sample & 1)) - Scene.Width) / Scene.Height;
        r32 v = (Scene.Height - 2.0f*(Y + 0.25f + 0.5f*(Sample >> 1))) / Scene.Height;
        v3 Ray = Normalize(Scene.CameraZ*1.9f + Scene.CameraX*u + Scene.CameraY*v);
        v3 S = TraceRay(&Scene, Scene.CameraP, Ray);
        // filmic tonemap
        Color = Color + V3(S.x*(2.51f*S.x + 0.03f) / (S.x*(2.43f*S.x + 0.59f) + 0.14f),
                           S.y*(2.51f*S.y + 0.03f) / (S.y*(2.43f*S.y + 0.59f) + 0.14f),
                           S.z*(2.51f*S.z + 0.03f) / (S.z*(2.43f*S.z + 0.59f) + 0.14f))*0.25f;
    }
    u32 R = (u32)(255.0f*Pow(Clamp01(Color.x), 1.0f / 2.2f) + 0.5f);
    u32 G = (u32)(255.0f*Pow(Clamp01(Color.y), 1.0f / 2.2f) + 0.5f);
    u32 B = (u32)(255.0f*Pow(Clamp01(Color.z), 1.0f / 2.2f) + 0.5f);
    Scene.Pixels[Y*Scene.Width + X] = 0xff000000 | (R << 16) | (G << 8) | B; // BGRA in memory
}
