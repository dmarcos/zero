// The CPU's part of the scene: where things are at a point in time.

internal v3
Cross(v3 A, v3 B)
{
    v3 Result = {A.y*B.z - A.z*B.y, A.z*B.x - A.x*B.z, A.x*B.y - A.y*B.x};
    return Result;
}

internal v3
NormalizeV3(v3 A)
{
    r32 OneOverLength = 1.0f / sqrtf(A.x*A.x + A.y*A.y + A.z*A.z);
    v3 Result = {A.x*OneOverLength, A.y*OneOverLength, A.z*OneOverLength};
    return Result;
}

internal void
UpdateScene(scene_uniforms *Scene, r32 Time, s32 Width, s32 Height)
{
    r32 t = Time*0.16f;
    Scene->Width = Width;
    Scene->Height = Height;

    // the camera orbits and looks at the middle
    v3 P = {5.2f*sinf(t), 2.3f, -5.2f*cosf(t)};
    v3 Target = {0.0f, 1.15f, 0.0f};
    v3 Up = {0.0f, 1.0f, 0.0f};
    v3 Z = {Target.x - P.x, Target.y - P.y, Target.z - P.z};
    Scene->CameraP = P;
    Scene->CameraZ = NormalizeV3(Z);
    Scene->CameraX = NormalizeV3(Cross(Up, Scene->CameraZ));
    Scene->CameraY = Cross(Scene->CameraZ, Scene->CameraX);

    Scene->CubeCosA = cosf(4.0f*t);
    Scene->CubeSinA = sinf(4.0f*t);
    Scene->CubeCosB = cosf(2.0f*t);
    Scene->CubeSinB = sinf(2.0f*t);

    r32 Speeds[SCENE_BALL_COUNT] = {6.0f, 5.0f, 8.0f};
    r32 Radii[SCENE_BALL_COUNT] = {0.42f, 0.50f, 0.36f};
    for(s32 Ball = 0; Ball < SCENE_BALL_COUNT; ++Ball)
    {
        r32 Phase = 2.1f*Ball;
        v3 BallP = {1.45f*cosf(4.0f*t + Phase), 1.35f + 0.75f*sinf(Speeds[Ball]*t + Phase), 1.45f*sinf(4.0f*t + Phase)};
        Scene->BallP[Ball] = BallP;
        Scene->BallRadius[Ball] = Radii[Ball];
    }
}
