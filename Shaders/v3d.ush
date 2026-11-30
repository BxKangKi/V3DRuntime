// Copyright (c) 2026 BxKangKi. SPDX-License-Identifier: MIT
//
// Virtual3d (V3D) Shader Library, version 1.
// Mapped to /V3D/v3d.ush by V3DRuntimeModule.
// Engine-independent HLSL core (Shader Model 5 / 6 / Metal / Vulkan compatible)
// with modular Unreal Engine 5 Custom-node entry points.
//
// Architecture for Extensibility:
//   Section 1: Version & Tunable Constants (override via #define before #include)
//   Section 2: Common Math, Basis & Transform Primitives
//   Section 3: Unified Surface Output Contract (V3D_SurfaceOutput -> float4x3)
//   Section 4: 4-Layer Terrain Shading Module  (V3D_TERRAIN_HLSL_INCLUDED)
//   Section 5: Octahedral Impostor Module      (V3D_IMPOSTOR_HLSL_INCLUDED)
//
// To add a new shader feature (e.g. Foliage, Water, Decal):
//   1. Guard it with #ifndef V3D_&lt;FEATURE&gt;_HLSL_INCLUDED.
//   2. Reuse Section 2 math/basis primitives and Section 3 V3D_SurfaceOutput.
//   3. Keep core sampling engine-independent; isolate UE Parameters in *_VS / *_PS wrappers.

#ifndef V3D_SHADER_COMMON_INCLUDED
#define V3D_SHADER_COMMON_INCLUDED

// ============================================================================
// 1. Version & Tunable Constants
// ============================================================================
#define V3D_SHADER_VERSION 1

#ifndef V3D_EPSILON_LEN_SQ
#define V3D_EPSILON_LEN_SQ 1.0e-8
#endif

#ifndef V3D_EPSILON_DIR_SQ
#define V3D_EPSILON_DIR_SQ 1.0e-6
#endif

#ifndef V3D_EPSILON_WEIGHT
#define V3D_EPSILON_WEIGHT 1.0e-4
#endif

#ifndef V3D_EPSILON_WEIGHT_SUM
#define V3D_EPSILON_WEIGHT_SUM 1.0e-6
#endif

#ifndef V3D_TERRAIN_LAYER_COUNT
#define V3D_TERRAIN_LAYER_COUNT 4
#endif
#if V3D_TERRAIN_LAYER_COUNT < 1 || V3D_TERRAIN_LAYER_COUNT > 4
#error Terrain layer count must fit the four packed vertex weight channels.
#endif

#ifndef V3D_IMPOSTOR_CELL_PAD
#define V3D_IMPOSTOR_CELL_PAD 0.004
#endif

#ifndef V3D_UP_SINGULARITY_COS
#define V3D_UP_SINGULARITY_COS 0.995
#endif

#ifndef V3D_ORTHO_UP_THRESHOLD
#define V3D_ORTHO_UP_THRESHOLD 0.95
#endif

// ============================================================================
// 2. Common Math, Basis & Transform Primitives
// ============================================================================

// Branchless non-zero sign in {-1, +1} per component (SM5+ vectorized VALU).
float2 V3D_SignNotZero(float2 V)
{
    return float2(V.x >= 0.0 ? 1.0 : -1.0, V.y >= 0.0 ? 1.0 : -1.0);
}

// Safe normalize with explicit fallback vector and squared-length threshold.
float3 V3D_SafeNormalize(float3 V, float3 Fallback, float MinLenSq)
{
    float LenSq = dot(V, V);
    return isfinite(LenSq) && LenSq > MinLenSq ? V * rsqrt(max(LenSq, MinLenSq)) : Fallback;
}

// Builds a right-handed orthonormal basis around a unit Forward vector.
// Because Forward and Right are unit and orthogonal, cross(Forward, Right) is already unit length.
void V3D_BuildOrthoBasis(float3 Forward, out float3 Right, out float3 Up)
{
    float3 UpRef = abs(Forward.z) < V3D_UP_SINGULARITY_COS
        ? float3(0.0, 0.0, 1.0)
        : float3(0.0, 1.0, 0.0);
    Right = normalize(cross(UpRef, Forward));
    Up    = cross(Forward, Right);
}

// Exact 3x3 adjugate inverse mapping a world-space direction into instance local space.
// Handles arbitrary rotations, non-uniform scales, parent-child shear, and negative mirrors.
float3 V3D_InverseTransformDir3x3(float3 DirWS, float3 AxisX, float3 AxisY, float3 AxisZ)
{
    float3 CofX = cross(AxisY, AxisZ);
    float3 CofY = cross(AxisZ, AxisX);
    float3 CofZ = cross(AxisX, AxisY);
    float Det   = dot(AxisX, CofX);
    float InvDet = abs(Det) > V3D_EPSILON_LEN_SQ ? rcp(Det) : 1.0;
    float3 LocalDir = float3(dot(DirWS, CofX), dot(DirWS, CofY), dot(DirWS, CofZ)) * InvDet;
    return V3D_SafeNormalize(LocalDir, float3(1.0, 0.0, 0.0), V3D_EPSILON_LEN_SQ);
}

// ============================================================================
// 3. Unified Surface Output Contract
// ============================================================================

struct V3D_SurfaceOutput
{
    float3 BaseColor; // Row 0: Linear BaseColor RGB
    float3 Normal;    // Row 1: Normalized Normal (TS for Terrain, OS/WS for Impostor)
    float3 Material;  // Row 2: ORM=(Occlusion,Roughness,Metallic) or (Opacity,Roughness,Metallic)
    float3 Emissive;  // Row 3: Linear Emissive RGB (or auxiliary channel)
};

float4x3 V3D_PackSurfaceOutput(V3D_SurfaceOutput S)
{
    float4x3 Result;
    Result[0] = max(S.BaseColor, 0.0);
    Result[1] = S.Normal;
    Result[2] = S.Material;
    Result[3] = S.Emissive;
    return Result;
}

#endif // V3D_SHADER_COMMON_INCLUDED

// ============================================================================
// 4. 4-Layer Terrain Shading Module
// ============================================================================
// Each texture is a Texture2DArray with FOUR equally sized slices. Source factors
// are already baked into the pixels. Base color/emissive use their declared sRGB
// view; normals and ORM MUST use a linear view. Normal pixels contain RGB UNORM
// tangent-space normals (not BC5, DXT5nm, or Unreal's unpacked Normal sampler).
// Vertex RGBA stores layer WEIGHTS, never an interpolated material index.
#ifndef V3D_TERRAIN_HLSL_INCLUDED
#define V3D_TERRAIN_HLSL_INCLUDED

float4 V3D_NormalizeTerrainWeights(float4 VertexWeights)
{
    float4 W = max(VertexWeights, 0.0);
    float Sum = dot(W, float4(1.0, 1.0, 1.0, 1.0));
    return Sum > V3D_EPSILON_WEIGHT_SUM
        ? W * rcp(max(Sum, V3D_EPSILON_WEIGHT_SUM))
        : float4(1.0, 0.0, 0.0, 0.0);
}

float3 V3D_NormalizeTerrainNormal(float3 N)
{
    return V3D_SafeNormalize(N, float3(0.0, 0.0, 1.0), V3D_EPSILON_LEN_SQ);
}

// Useful for previewing baked RGBA weights. Alpha is layer 3, not opacity.
float3 V3D_TerrainWeightDebug(float4 VertexWeights)
{
    float4 W = V3D_NormalizeTerrainWeights(VertexWeights);
    return W.rgb + W.a * float3(1.0, 1.0, 0.0);
}

// Raster uses quad derivatives; non-raster material permutations have no pixel neighbors.
float4 V3D_ReadTerrainTexel(Texture2DArray Layers, SamplerState LayerSampler,
    float3 UVLayer, float2 DdxUV, float2 DdyUV)
{
#if PIXELSHADER
    return Layers.SampleGrad(LayerSampler, UVLayer, DdxUV, DdyUV);
#else
    return Layers.SampleLevel(LayerSampler, UVLayer, 0.0f);
#endif
}

// Accumulates a single weighted terrain layer using explicit screen-space derivatives.
void V3D_AccumulateTerrainLayer(
    Texture2DArray BaseColorArray, SamplerState BaseColorArraySampler,
    Texture2DArray NormalArray, SamplerState NormalArraySampler,
    Texture2DArray ORMArray, SamplerState ORMArraySampler,
    Texture2DArray EmissiveArray, SamplerState EmissiveArraySampler,
    float2 UV, float2 DdxUV, float2 DdyUV, float LayerIndex, float Weight,
    inout V3D_SurfaceOutput Accum)
{
    const float3 UVLayer = float3(UV, LayerIndex);
    Accum.BaseColor += Weight * V3D_ReadTerrainTexel(
        BaseColorArray, BaseColorArraySampler, UVLayer, DdxUV, DdyUV).rgb;
    const float3 N = V3D_ReadTerrainTexel(
        NormalArray, NormalArraySampler, UVLayer, DdxUV, DdyUV).xyz * 2.0 - 1.0;
    Accum.Normal    += Weight * V3D_NormalizeTerrainNormal(N);
    Accum.Material  += Weight * V3D_ReadTerrainTexel(
        ORMArray, ORMArraySampler, UVLayer, DdxUV, DdyUV).rgb;
    Accum.Emissive  += Weight * V3D_ReadTerrainTexel(
        EmissiveArray, EmissiveArraySampler, UVLayer, DdxUV, DdyUV).rgb;
}

// Raster UV derivatives give every array slice consistent mip selection.
// Pass the texture object's generated sampler explicitly from a UE Custom node.
// Other stages use the same base-mip fallback as impostor hit shaders.
float4x3 V3D_SampleTerrain(
    Texture2DArray BaseColorArray, SamplerState BaseColorArraySampler,
    Texture2DArray NormalArray, SamplerState NormalArraySampler,
    Texture2DArray ORMArray, SamplerState ORMArraySampler,
    Texture2DArray EmissiveArray, SamplerState EmissiveArraySampler,
    float2 UV, float4 VertexWeights)
{
    const float4 W     = V3D_NormalizeTerrainWeights(VertexWeights);
#if PIXELSHADER
    const float2 DdxUV = ddx(UV);
    const float2 DdyUV = ddy(UV);
#else
    const float2 DdxUV = 0.0f, DdyUV = 0.0f;
#endif

    V3D_SurfaceOutput Accum;
    Accum.BaseColor = float3(0.0, 0.0, 0.0);
    Accum.Normal    = float3(0.0, 0.0, 0.0);
    Accum.Material  = float3(0.0, 0.0, 0.0);
    Accum.Emissive  = float3(0.0, 0.0, 0.0);

    // SampleGrad uses explicit screen-space derivatives computed above, so skipping
    // zero-weight layers preserves identical mip selection while saving up to 75% texture bandwidth.
    [unroll]
    for (int Layer = 0; Layer < V3D_TERRAIN_LAYER_COUNT; ++Layer)
    {
        const float Weight = W[Layer];
        [branch] if (Weight > V3D_EPSILON_WEIGHT)
        {
            V3D_AccumulateTerrainLayer(
                BaseColorArray, BaseColorArraySampler,
                NormalArray, NormalArraySampler,
                ORMArray, ORMArraySampler,
                EmissiveArray, EmissiveArraySampler,
                UV, DdxUV, DdyUV, float(Layer), Weight, Accum);
        }
    }

    Accum.Normal = V3D_NormalizeTerrainNormal(Accum.Normal);

    // Energy-conserving terrain BaseColor, roughness floor, and Lumen/exposure-safe Emissive
    // so terrain never amplifies Lumen GI bounce or blows out under auto-exposure.
    const float3 SafeBase = max(all(isfinite(Accum.BaseColor)) ? Accum.BaseColor : float3(0.0f, 0.0f, 0.0f), 0.0f);
    const float3 SafeORM = saturate(all(isfinite(Accum.Material)) ? Accum.Material : float3(1.0f, 0.85f, 0.0f));
    Accum.Material = float3(SafeORM.x, clamp(SafeORM.y, 0.38f, 1.0f), SafeORM.z);

#if RAYHITGROUPSHADER || RAYCALLABLESHADER
    Accum.BaseColor = min(SafeBase * 0.65f, float3(0.48f, 0.48f, 0.48f));
    Accum.Emissive  = float3(0.0f, 0.0f, 0.0f);
#else
    const float3 CompressedBase = SafeBase / (1.0f + max(SafeBase - 0.50f, 0.0f) * 0.70f);
    Accum.BaseColor = min(CompressedBase, float3(0.70f, 0.70f, 0.70f));

    const float3 SafeEmis = max(all(isfinite(Accum.Emissive)) ? Accum.Emissive : float3(0.0f, 0.0f, 0.0f), 0.0f);
    if (dot(SafeEmis, SafeEmis) > 1.0e-8f)
    {
#if PIXELSHADER
        const float RawInvPreExposure = ResolvedView.OneOverPreExposure;
        const float ExposureComp = (isfinite(RawInvPreExposure) && RawInvPreExposure > 0.0f)
            ? clamp(RawInvPreExposure, 0.02f, 1.0f)
            : 1.0f;
#else
        const float ExposureComp = 1.0f;
#endif
        Accum.Emissive = min(SafeEmis / (1.0f + SafeEmis * 1.5f), float3(0.55f, 0.55f, 0.55f)) * ExposureComp;
    }
    else
    {
        Accum.Emissive = float3(0.0f, 0.0f, 0.0f);
    }
#endif
    return V3D_PackSurfaceOutput(Accum);
}

#endif // V3D_TERRAIN_HLSL_INCLUDED

// ============================================================================
// 5. Octahedral Impostor Module
// ============================================================================
// Supports 2-slice Texture2DArray (Slice 0 = BaseColor+Alpha, Slice 1 = WorldNormal+Roughness).
#ifndef V3D_IMPOSTOR_HLSL_INCLUDED
#define V3D_IMPOSTOR_HLSL_INCLUDED

// Encodes any 3D unit direction vector into full-sphere octahedral UV coordinates in [0, 1]^2.
// Branchless VALU implementation; handles arbitrary rotations & mirrors without hemisphere clamping.
float2 V3D_DirToHemiOctahedron(float3 Dir)
{
    float3 N = V3D_SafeNormalize(Dir, float3(0.0, 0.0, 1.0), V3D_EPSILON_LEN_SQ);
    float L1 = abs(N.x) + abs(N.y) + abs(N.z);
    N *= rcp(max(L1, V3D_EPSILON_DIR_SQ));
    float2 Folded = (1.0 - abs(N.yx)) * V3D_SignNotZero(N.xy);
    float2 Oct = (N.z >= 0.0) ? N.xy : Folded;
    return saturate(Oct * 0.5 + 0.5);
}

// Decodes full-sphere octahedral UV coordinates in [0, 1]^2 back to a 3D unit direction vector.
// Branchless octahedral unfold (bit-identical math to V3DImpostor.cpp).
float3 V3D_HemiOctahedronToDir(float2 UV)
{
    float2 Oct = UV * 2.0 - 1.0;
    float3 Dir = float3(Oct.x, Oct.y, 1.0 - abs(Oct.x) - abs(Oct.y));
    float T = saturate(-Dir.z);
    Dir.xy += V3D_SignNotZero(Dir.xy) * (-T);
    return V3D_SafeNormalize(Dir, float3(0.0, 0.0, 1.0), V3D_EPSILON_LEN_SQ);
}

// Computes camera-facing billboard offset in INSTANCE LOCAL SPACE (recommended for HISM/ISM & StaticMesh).
float3 V3D_ImpostorBillboardLocalWPO(
    float2 LocalUV,
    float3 LocalPosition,
    float3 ImpostorCenter,
    float3 LocalViewDir,
    float ImpostorRadius)
{
    float3 Forward = V3D_SafeNormalize(LocalViewDir, float3(1.0, 0.0, 0.0), V3D_EPSILON_DIR_SQ);
    float3 Right, Up;
    V3D_BuildOrthoBasis(Forward, Right, Up);

    float SafeRadius = clamp(ImpostorRadius, 1.0, 100000.0);
    float2 Centered  = (LocalUV - 0.5) * 2.0;
    float3 TargetLocalPos = ImpostorCenter + (Right * Centered.x - Up * Centered.y) * SafeRadius;
    return TargetLocalPos - LocalPosition;
}

// World-space billboard fallback (clamped to prevent HISM component-origin stretch).
float3 V3D_ImpostorBillboardWPO(
    float2 LocalUV,
    float3 ObjectCenterWS,
    float3 CameraPosWS,
    float3 CurrentWorldPos,
    float RadiusWS)
{
    float3 Forward = V3D_SafeNormalize(CameraPosWS - ObjectCenterWS, float3(1.0, 0.0, 0.0), V3D_EPSILON_DIR_SQ);
    float3 Right, Up;
    V3D_BuildOrthoBasis(Forward, Right, Up);

    float SafeRadius = clamp(RadiusWS, 1.0, 100000.0);
    float2 Centered  = (LocalUV - 0.5) * 2.0;
    float3 TargetPosWS = ObjectCenterWS + (Right * Centered.x - Up * Centered.y) * SafeRadius;
    float3 Offset = TargetPosWS - CurrentWorldPos;
    float MaxOffset = SafeRadius * 2.5;
    return dot(Offset, Offset) > (MaxOffset * MaxOffset) ? float3(0.0, 0.0, 0.0) : Offset;
}

// Computes 3-frame barycentric octahedral cell indices and blend weights (branchless).
void V3D_ImpostorOctahedralGrid(
    float3 LocalViewDir,
    float GridFrames,
    out float2 Frame0,
    out float2 Frame1,
    out float2 Frame2,
    out float3 Weights)
{
    const float SafeFrames = max(floor(GridFrames), 2.0);
    const float Span       = SafeFrames - 1.0;
    const float2 OctUV     = V3D_DirToHemiOctahedron(LocalViewDir);
    const float2 GridPos   = OctUV * Span;
    const float2 BaseCell  = floor(GridPos);
    const float2 Frac      = GridPos - BaseCell;
    const float2 MaxCell   = float2(Span, Span);

    const bool bUpperTri = (Frac.x + Frac.y) <= 1.0;
    Frame0 = clamp(BaseCell + (bUpperTri ? float2(0.0, 0.0) : float2(1.0, 1.0)), 0.0, MaxCell);
    Frame1 = clamp(BaseCell + float2(1.0, 0.0), 0.0, MaxCell);
    Frame2 = clamp(BaseCell + float2(0.0, 1.0), 0.0, MaxCell);

    Weights = bUpperTri
        ? float3(1.0 - Frac.x - Frac.y, Frac.x, Frac.y)
        : float3(Frac.x + Frac.y - 1.0, 1.0 - Frac.y, 1.0 - Frac.x);
    Weights = max(Weights, 0.0);
    Weights *= rcp(max(Weights.x + Weights.y + Weights.z, V3D_EPSILON_WEIGHT_SUM));
}

// Reprojects a billboard point onto a single baked octahedral cell's camera plane.
float2 V3D_ReprojectImpostorCellUV(
    float3 BillboardLocalPos,
    float2 FrameCell,
    float InvGridSpan,
    float InvFrames)
{
    float3 CellDir = V3D_HemiOctahedronToDir(FrameCell * InvGridSpan);
    float3 CellRight, CellUp;
    V3D_BuildOrthoBasis(CellDir, CellRight, CellUp);
    float2 LocalCellUV = float2(
        dot(BillboardLocalPos, CellRight) * 0.5 + 0.5,
        -dot(BillboardLocalPos, CellUp) * 0.5 + 0.5);
    float2 ClampedUV = clamp(LocalCellUV, V3D_IMPOSTOR_CELL_PAD, 1.0 - V3D_IMPOSTOR_CELL_PAD);
    return (FrameCell + ClampedUV) * InvFrames;
}

// Samples a 2-slice Texture2DArray impostor atlas (Slice 0: BaseColor+Alpha, Slice 1: Normal+Roughness).
// Skips zero-weight barycentric cells while keeping explicit mip derivatives consistent.
// Returns float4x3:
//   [0] = Linear BaseColor (RGB)
//   [1] = Object-space Normal (RGB, normalized)
//   [2] = float3(Opacity, Roughness, Metallic)
//   [3] = float3(0, 0, 0)
float4x3 V3D_SampleImpostorArray(
    Texture2DArray ImpostorAtlasArray,
    SamplerState ImpostorAtlasArraySampler,
    float2 LocalUV,
    float3 LocalViewDir,
    float GridFrames)
{
    const float SafeFrames  = max(floor(GridFrames), 2.0);
    const float InvFrames   = rcp(SafeFrames);
    const float InvGridSpan = rcp(max(SafeFrames - 1.0, 1.0));

    float2 Frames[3];
    float3 W;
    V3D_ImpostorOctahedralGrid(LocalViewDir, SafeFrames, Frames[0], Frames[1], Frames[2], W);

    // Build billboard local tangent plane matching V3D_ImpostorWPO_VS verbatim.
    float3 ViewFwd = V3D_SafeNormalize(LocalViewDir, float3(1.0, 0.0, 0.0), V3D_EPSILON_DIR_SQ);
    float3 ViewRight, ViewUp;
    V3D_BuildOrthoBasis(ViewFwd, ViewRight, ViewUp);
    const float2 QuadCoord         = (saturate(LocalUV) - 0.5) * 2.0;
    const float3 BillboardLocalPos = ViewRight * QuadCoord.x - ViewUp * QuadCoord.y;

#if PIXELSHADER
    const float2 DdxUV = ddx(LocalUV) * InvFrames;
    const float2 DdyUV = ddy(LocalUV) * InvFrames;
#endif

    float  AlphaSum     = 0.0;
    float3 PremulColor  = float3(0.0, 0.0, 0.0);
    float3 FallbackCol  = float3(0.0, 0.0, 0.0);
    float3 NormalSum    = float3(0.0, 0.0, 0.0);
    float  RoughnessSum = 0.0;

    [unroll]
    for (int i = 0; i < 3; ++i)
    {
        const float Weight = W[i];
        [branch] if (Weight > V3D_EPSILON_WEIGHT)
        {
            const float2 AtlasUV = V3D_ReprojectImpostorCellUV(
                BillboardLocalPos, Frames[i], InvGridSpan, InvFrames);
#if PIXELSHADER
            const float4 C = ImpostorAtlasArray.SampleGrad(
                ImpostorAtlasArraySampler, float3(AtlasUV, 0.0), DdxUV, DdyUV);
            const float4 N = ImpostorAtlasArray.SampleGrad(
                ImpostorAtlasArraySampler, float3(AtlasUV, 1.0), DdxUV, DdyUV);
#else
            // Ray Tracing Hit Group shaders lack 2x2 pixel quads (ddx/ddy are illegal in DXC/SM6).
            const float4 C = ImpostorAtlasArray.SampleLevel(
                ImpostorAtlasArraySampler, float3(AtlasUV, 0.0), 0.0);
            const float4 N = ImpostorAtlasArray.SampleLevel(
                ImpostorAtlasArraySampler, float3(AtlasUV, 1.0), 0.0);
#endif
            const float AlphaWeight = C.a * Weight;
            AlphaSum     += AlphaWeight;
            PremulColor  += C.rgb * AlphaWeight;
            FallbackCol  += C.rgb * Weight;
            NormalSum    += (N.rgb * 2.0 - 1.0) * AlphaWeight;
            RoughnessSum += N.a * Weight;
        }
    }

    V3D_SurfaceOutput Out;
    Out.BaseColor = AlphaSum > V3D_EPSILON_WEIGHT ? (PremulColor * rcp(AlphaSum)) : FallbackCol;
    Out.Normal    = V3D_SafeNormalize(NormalSum, float3(0.0, 0.0, 1.0), V3D_EPSILON_LEN_SQ);
    Out.Material  = float3(saturate(AlphaSum), saturate(RoughnessSum), 0.0);
    Out.Emissive  = float3(0.0, 0.0, 0.0);
    return V3D_PackSurfaceOutput(Out);
}

// ============================================================================
// 5b. Unreal Engine 5 Material Custom-Node Entry Points
// ============================================================================

bool V3D_IsVerticalOrthoCapture()
{
    return (ResolvedView.ViewToClip[3][3] > 0.5) &&
           (abs(ResolvedView.ViewForward.z) > V3D_ORTHO_UP_THRESHOLD);
}

void V3D_ExtractInstanceBasis_PS(
    FMaterialPixelParameters Parameters,
    out float3 AxisX, out float3 AxisY, out float3 AxisZ)
{
    // BuildBillboardQuadMesh authors Normal=+X, Tangent=+Y, BiTangent=+Z.
    AxisX = Parameters.TangentToWorld[2];
    AxisY = Parameters.TangentToWorld[0];
    AxisZ = Parameters.TangentToWorld[1];
}

// Full Vertex-Shader / RT-WPO Compute entry point for UE5 Custom node (WorldPositionOffset).
// Handles StaticMesh, ISM/HISM per-instance transforms, rotation/scale, and LWC automatically.
float3 V3D_ImpostorWPO_VS(
    FMaterialVertexParameters Parameters,
    float3 ImpostorCenter,
    float ImpostorRadius)
{
    const float3 LocalPos = Parameters.PreSkinnedPosition;
#if NUM_MATERIAL_TEXCOORDS_VERTEX > 0
    const float2 LocalUV = Parameters.TexCoords[0].xy;
#else
    const float3 RelPos     = LocalPos - ImpostorCenter;
    const float  HorizCoord = (abs(RelPos.y) >= abs(RelPos.x)) ? RelPos.y : RelPos.x;
    const float2 LocalUV    = float2(HorizCoord >= 0.0 ? 1.0 : 0.0, RelPos.z >= 0.0 ? 0.0 : 1.0);
#endif

    // Instance basis vectors in world space (identical for StaticMesh, ISM, and HISM).
    const float3 AxisX = TransformLocalVectorToWorld(Parameters, float3(1.0, 0.0, 0.0));
    const float3 AxisY = TransformLocalVectorToWorld(Parameters, float3(0.0, 1.0, 0.0));
    const float3 AxisZ = TransformLocalVectorToWorld(Parameters, float3(0.0, 0.0, 1.0));

    // Derive ImpostorCenter in Translated World Space (pure float3, LWC-safe).
    const float3 DeltaLocal = ImpostorCenter - LocalPos;
    const float3 DeltaWS    = AxisX * DeltaLocal.x + AxisY * DeltaLocal.y + AxisZ * DeltaLocal.z;

    // Collapse impostor billboards to degenerate zero-area triangles in vertical ortho weather captures.
    if (V3D_IsVerticalOrthoCapture())
    {
        return DeltaWS;
    }

    const float3 CenterTWS    = Parameters.WorldPosition + DeltaWS;
    const float3 ViewDirWS    = ResolvedView.TranslatedWorldCameraOrigin - CenterTWS;
    const float3 LocalForward = V3D_InverseTransformDir3x3(ViewDirWS, AxisX, AxisY, AxisZ);

    float3 LocalRight, LocalUp;
    V3D_BuildOrthoBasis(LocalForward, LocalRight, LocalUp);

    const float  SafeRadius  = clamp(ImpostorRadius, 1.0, 100000.0);
    const float2 Centered    = (LocalUV - 0.5) * 2.0;
    const float3 TargetLocal = ImpostorCenter + (LocalRight * Centered.x - LocalUp * Centered.y) * SafeRadius;
    const float3 OffsetLocal = TargetLocal - LocalPos;

    return AxisX * OffsetLocal.x + AxisY * OffsetLocal.y + AxisZ * OffsetLocal.z;
}

// Computes normalized camera-to-instance direction in Instance Local Space for Pixel Shader.
float3 V3D_ImpostorLocalViewDir_PS(FMaterialPixelParameters Parameters)
{
    float3 AxisX, AxisY, AxisZ;
    V3D_ExtractInstanceBasis_PS(Parameters, AxisX, AxisY, AxisZ);
    return V3D_InverseTransformDir3x3(Parameters.CameraVector, AxisX, AxisY, AxisZ);
}

// Full Pixel-Shader entry point for UE5 Custom node.
// Returns float4x3:
//   [0] = Linear BaseColor (RGB)
//   [1] = World-Space Normal (RGB, normalized)
//   [2] = float3(Opacity, Roughness, Metallic)
//   [3] = float3(0, 0, 0)
float4x3 V3D_SampleImpostorArray_PS(
    FMaterialPixelParameters Parameters,
    Texture2DArray ImpostorAtlasArray,
    SamplerState ImpostorAtlasArraySampler,
    float GridFrames,
    float2 LocalUV)
{
    // Belt-and-suspenders alpha clip for vertical orthographic weather ceiling captures.
    if (V3D_IsVerticalOrthoCapture())
    {
        V3D_SurfaceOutput EmptyOut;
        EmptyOut.BaseColor = float3(0.0, 0.0, 0.0);
        EmptyOut.Normal    = float3(0.0, 0.0, 1.0);
        EmptyOut.Material  = float3(0.0, 1.0, 0.0); // Opacity = 0.0 -> masked out
        EmptyOut.Emissive  = float3(0.0, 0.0, 0.0);
        return V3D_PackSurfaceOutput(EmptyOut);
    }

    float3 AxisX, AxisY, AxisZ;
    V3D_ExtractInstanceBasis_PS(Parameters, AxisX, AxisY, AxisZ);
    const float3 LocalViewDir = V3D_InverseTransformDir3x3(
        Parameters.CameraVector, AxisX, AxisY, AxisZ);

    float4x3 Sampled = V3D_SampleImpostorArray(
        ImpostorAtlasArray,
        ImpostorAtlasArraySampler,
        LocalUV,
        LocalViewDir,
        GridFrames);

    const float3 NormalWS = AxisX * Sampled[1].x + AxisY * Sampled[1].y + AxisZ * Sampled[1].z;
    Sampled[1] = V3D_SafeNormalize(NormalWS, float3(0.0, 0.0, 1.0), V3D_EPSILON_LEN_SQ);
    return Sampled;
}

float4x3 V3D_SampleImpostorArray_PS(
    FMaterialPixelParameters Parameters,
    Texture2DArray ImpostorAtlasArray,
    SamplerState ImpostorAtlasArraySampler,
    float GridFrames)
{
    float2 LocalUV = float2(0.5, 0.5);
#if NUM_TEX_COORD_INTERPOLATORS > 0
    LocalUV = Parameters.TexCoords[0].xy;
#endif
    return V3D_SampleImpostorArray_PS(
        Parameters,
        ImpostorAtlasArray,
        ImpostorAtlasArraySampler,
        GridFrames,
        LocalUV);
}

#endif // V3D_IMPOSTOR_HLSL_INCLUDED

// ============================================================================
// 6. Deferred Decal Static-Only Mask Module
// ============================================================================
// Static actors render with CustomDepthStencilValue == 1, while dynamic actors
// render with CustomDepthStencilValue == 0. Materials ending in .decal.static
// set scalar parameter StaticOnly = 1.0 (0.0 for .decal).
//
// Unreal Material Custom Node usage (Deferred Decal / DBuffer Decal):
//   Include File Path: /V3D/v3d.ush
//   Inputs: StaticOnly (ScalarParameter, default 0.0)
//   Code:   return V3D_DecalStaticMask_PS(Parameters, StaticOnly);
//   Multiply the returned mask with your decal Opacity output.
#ifndef V3D_DECAL_HLSL_INCLUDED
#define V3D_DECAL_HLSL_INCLUDED

#ifndef V3D_STATIC_ACTOR_STENCIL
#define V3D_STATIC_ACTOR_STENCIL 1.0
#endif

#ifndef PPI_CustomStencil
#define PPI_CustomStencil 25
#endif

float V3D_DecalStaticMask(float CustomStencilValue, float StaticOnly)
{
    const float IsStatic = abs(CustomStencilValue - V3D_STATIC_ACTOR_STENCIL) < 0.5 ? 1.0 : 0.0;
    return StaticOnly >= 0.5 ? IsStatic : 1.0;
}

#if PIXELSHADER && MATERIAL_DOMAIN_DEFERREDDECAL
float V3D_DecalStaticMask_PS(FMaterialPixelParameters Parameters, float StaticOnly)
{
    if (StaticOnly < 0.5)
    {
        return 1.0;
    }
    const float2 StencilUV = GetDefaultSceneTextureUV(Parameters, PPI_CustomStencil);
    const float StencilVal = SceneTextureLookup(ClampSceneTextureUV(StencilUV, PPI_CustomStencil), PPI_CustomStencil, false).r;
    return V3D_DecalStaticMask(StencilVal, StaticOnly);
}
#endif

#endif // V3D_DECAL_HLSL_INCLUDED
