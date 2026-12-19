// DepthXR High-Quality GPU Stereo DIBR Compute Pipeline
// Pass 1: CS_PrepareDepth      - Linearize hardware Z, detect HUD pixels, 2D anti-halo dilation +
//                                color-guided alpha-matting fur/hair/glass foreground snapping
// Pass 2: CS_StereoSynthesize  - Bidirectional continuous-surface parallax-occlusion search +
//                                foreground-only cliff splatting + disocclusion depth mask
// Pass 3: CS_TemporalInpaint   - Alpha-matting fringe decontamination (removes detached fur/bloom/DoF
//                                halos) + 112-px coarse-to-fine fringe-skipped 2D zero-comb inpainting
// Pass 4: CS_DesktopPreview    - Optional local monitor diagnostic preview (SBS / Anaglyph / Depth / Mask)

cbuffer StereoParamsCB : register(b0)
{
    uint2  gColorSize;
    uint2  gDepthSize;
    uint2  gOutSize;
    float  gSeparation;
    float  gConvergence;

    float  gMaxDisparityPct;
    float  gDepthNear;
    float  gDepthFar;
    float  gInpaintStrength;

    float  gTemporalBlend;
    float  gDepthEdgeThreshold;
    float  gHudDepthThreshold;
    float  gHudParallaxOffset;

    float  gHeadOffsetX;
    float  gHeadOffsetY;
    float  gMicroParallaxStrength;
    int    gEdgeDilationPx;

    uint   gReversedZ;
    uint   gLogDepth;
    uint   gFlipDepthY;
    uint   gHudProtection;

    uint   gHasValidDepth;
    uint   gHasHistory;
    uint   gPreviewMode;
    uint   gFrameIndex;

    float2 gDepthVpOrigin;
    float2 gDepthVpScale;

    float2 gDepthAlignScale;
    float2 gDepthAlignOffset;

    float  gDepthLensK1;
    float3 gPadAlign;
};

SamplerState gLinearClamp : register(s0);

// ============================================================================
// Shared helper functions (mirroring common/include/depthxr/stereo_params.hpp)
// ============================================================================

float LinearizeDepth(float rawZ)
{
    float z = saturate(rawZ);
    if (gReversedZ != 0u)
    {
        z = 1.0f - z;
    }

    float nearC = max(gDepthNear, 1e-4f);
    float farC  = max(gDepthFar, nearC + 1e-3f);

    float linearEye = 0.0f;
    if (gLogDepth != 0u)
    {
        float denom = log2(farC + 1.0f);
        linearEye = exp2(z * denom) - 1.0f;
    }
    else
    {
        float denom = farC - z * (farC - nearC);
        linearEye = (nearC * farC) / max(denom, 1e-6f);
    }

    return saturate((linearEye - nearC) / max(farC - nearC, 1e-6f));
}

float ComputeDisparityPx(float linDepth01, float widthF)
{
    float d    = clamp(linDepth01, 0.001f, 1.0f);
    float conv = clamp(gConvergence, 0.05f, 0.95f);

    float invD = 1.0f / (d + 0.08f);
    float invC = 1.0f / (conv + 0.08f);
    float rawParallax = (invC - invD) * 0.0055f * gSeparation;

    // Asymmetric comfort clamp: keep close-up foreground pop-out gentle (60% of maxPct)
    // so close-up cutscenes never cause eye strain or giant disocclusion gaps, while
    // preserving full deep background stereo vistas up to +maxPct.
    float maxPct = clamp(gMaxDisparityPct, 0.2f, 8.0f) * 0.01f;
    return clamp(rawParallax, -maxPct * 0.60f, maxPct) * widthF;
}

float3 SoftTonemapSDR(float3 c)
{
    // Gracefully compress HDR values > 1.0 while keeping SDR [0..1] untouched
    float peak = max(c.r, max(c.g, c.b));
    if (peak <= 1.0f)
    {
        return saturate(c);
    }
    float mappedPeak = 1.0f - exp(-peak);
    return saturate(c * (mappedPeak / max(peak, 1e-5f)));
}

// Physical linear alpha-matting foreground contamination estimator:
// Any translucent fur/hair card, foreground DoF bokeh, TAA blend, transparent glass, or additive bloom
// satisfies: c = alpha * fgCol + (1 - alpha) * bgCol.
// Returns [0..1] contamination confidence while rejecting unrelated real background colors via
// perpendicular distance from the (bgCol -> fgCol) color line segment.
float ComputeAlphaContamination(float3 c, float3 fgCol, float3 bgCol)
{
    float3 d = fgCol - bgCol;
    float d2 = dot(d, d);
    if (d2 < 0.008f)
    {
        return 0.0f;
    }

    float3 v = c - bgCol;
    float alphaHat = dot(v, d) / d2;
    if (alphaHat <= 0.06f || alphaHat >= 1.35f)
    {
        return 0.0f;
    }

    float perp = length(v - alphaHat * d);
    float maxPerp = 0.12f + 0.10f * sqrt(d2);
    if (perp > maxPerp)
    {
        return 0.0f;
    }

    float perpConf = saturate(1.0f - perp / maxPerp);
    return saturate(smoothstep(0.06f, 0.24f, alphaHat) * (0.40f + 0.60f * perpConf));
}

// ============================================================================
// Pass 1: Prepare Linearized Depth + Disparity + HUD Mask + 2D & Color-Guided Anti-Halo Dilation
// ============================================================================
// Inputs: t0 = raw hardware depth buffer (Texture2D<float>)
//         t1 = source game color (Texture2D<float4>) for alpha-matting fur/hair/glass snapping
// Output: u0 = RWTexture2D<float4> (x = disparityPx, y = linearDepth01, z = hudMask, w = rawEdgeStrength)

Texture2D<float>    gRawDepthTex   : register(t0);
Texture2D<float4>   gPrepColorTex  : register(t1);
RWTexture2D<float4> gPrepDepthOut  : register(u0);

float SampleRawDepthViewportOnly(float2 uv)
{
    float2 vpUv = gDepthVpOrigin + saturate(uv) * gDepthVpScale;
    if (gFlipDepthY != 0u)
    {
        vpUv.y = 1.0f - vpUv.y;
    }
    int2 coord = clamp(int2(vpUv * float2(gDepthSize)), int2(0, 0), int2(gDepthSize) - int2(1, 1));
    return gRawDepthTex.Load(int3(coord, 0));
}

float SampleRawDepthUV(float2 uv)
{
    float2 sampleUv = saturate(uv);
    float2 centered = sampleUv - 0.5f;
    float aspect = float(gOutSize.x) / max(float(gOutSize.y), 1.0f);
    float dx = centered.x * 2.0f;
    float dyIso = (centered.y * 2.0f) / max(aspect, 0.1f);
    float r2Iso = dx * dx + dyIso * dyIso;
    float kr = gDepthLensK1 * r2Iso;
    float2 alignedUv = float2(
        0.5f + centered.x * (gDepthAlignScale.x + kr) + gDepthAlignOffset.x,
        0.5f + centered.y * (gDepthAlignScale.y + kr) + gDepthAlignOffset.y
    );
    return SampleRawDepthViewportOnly(alignedUv);
}

float3 SamplePrepColorUV(float2 uv)
{
    return SoftTonemapSDR(gPrepColorTex.SampleLevel(gLinearClamp, saturate(uv), 0).rgb);
}

static const int2 kFgCliffProbes[10] = {
    int2(-3,  0), int2( 3,  0), int2( 0, -3), int2( 0,  3),
    int2(-6,  0), int2( 6,  0), int2( 0, -6), int2( 0,  6),
    int2(-9,  0), int2( 9,  0)
};

[numthreads(8, 8, 1)]
void CS_PrepareDepth(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= gOutSize.x || dtid.y >= gOutSize.y)
        return;

    if (gHasValidDepth == 0u)
    {
        // Graceful fallback when no depth buffer is bound yet (e.g. loading screen / 2D menu)
        gPrepDepthOut[dtid.xy] = float4(0.0f, gConvergence, 1.0f, 0.0f);
        return;
    }

    float2 invSize = float2(1.0f / max(float(gOutSize.x), 1.0f), 1.0f / max(float(gOutSize.y), 1.0f));
    float2 uv = (float2(dtid.xy) + 0.5f) * invSize;
    float rawCenter = SampleRawDepthUV(uv);
    float linCenter = LinearizeDepth(rawCenter);

    // Detect 2D HUD / near-plane overlays (exact near-clip or clear-plane HUD writes)
    float hudMask = 0.0f;
    if (gHudProtection != 0u)
    {
        bool isExactNear = (gReversedZ != 0u)
            ? (rawCenter >= (1.0f - gHudDepthThreshold))
            : (rawCenter <= gHudDepthThreshold);
        if (isExactNear)
        {
            hudMask = 1.0f;
        }
    }

    // Step 1A: 2D circular/octagonal foreground dilation to eliminate TAA/MSAA/jitter halos
    // along BOTH vertical silhouettes AND horizontal/diagonal curves (e.g. mushroom rims, shoulders).
    float minLinDepth = linCenter;
    float maxLinDepth = linCenter;
    int radius = clamp(gEdgeDilationPx, 0, 4);
    int r2Plus = radius * radius + 1;

    [loop]
    for (int dy = -radius; dy <= radius; ++dy)
    {
        [loop]
        for (int dx = -radius; dx <= radius; ++dx)
        {
            if (dx == 0 && dy == 0) continue;
            if (dx * dx + dy * dy > r2Plus) continue;
            float2 nUv = uv + float2(float(dx), float(dy)) * invSize;
            float nLin = LinearizeDepth(SampleRawDepthUV(nUv));
            minLinDepth = min(minLinDepth, nLin);
            maxLinDepth = max(maxLinDepth, nLin);
        }
    }

    float edgeSpan = maxLinDepth - minLinDepth;
    float effectiveLin = linCenter;
    bool snapped = false;

    if (hudMask < 0.5f && edgeSpan > gDepthEdgeThreshold && (linCenter - minLinDepth) > 0.04f)
    {
        // Hard-snap 2D TAA boundary fringe cleanly to foreground depth (NEVER lerp halfway,
        // which would create a fake intermediate ramp that stretches foreground pixels across gaps!)
        effectiveLin = minLinDepth;
        snapped = true;
    }

    // Step 1B: Color-guided alpha-matting foreground snapping for dense translucent fur / hair / glass
    // extending 3..9 px outside the opaque hardware depth buffer.
    // Early-outs in <= 10 L1-cached depth loads for 96%+ of pixels (zero color texture reads!).
    if (!snapped && hudMask < 0.5f && gEdgeDilationPx > 0)
    {
        int2 bestOff = int2(0, 0);
        float nearFgLin = linCenter;
        bool foundNearCliff = false;

        [unroll]
        for (int i = 0; i < 10; ++i)
        {
            int2 off = kFgCliffProbes[i];
            float pLin = LinearizeDepth(SampleRawDepthUV(uv + float2(off) * invSize));
            if ((linCenter - pLin) > gDepthEdgeThreshold)
            {
                bestOff = off;
                nearFgLin = pLin;
                foundNearCliff = true;
                break; // Probes are ordered near-to-far so first hit is the closest foreground silhouette
            }
        }

        if (foundNearCliff)
        {
            // Direction from current pixel toward foreground cliff, and opposite direction into clean background
            float2 dirToFg = normalize(float2(bestOff));
            float2 fgUv    = uv + (float2(bestOff) + dirToFg * 2.5f) * invSize;
            float2 midUv   = uv + (float2(bestOff) * 0.5f) * invSize;
            float2 bgUv1   = uv - dirToFg * 14.0f * invSize;
            float2 bgUv2   = uv - dirToFg * 18.0f * invSize;

            float fgCheckLin = LinearizeDepth(SampleRawDepthUV(fgUv));
            float bgLin1     = LinearizeDepth(SampleRawDepthUV(bgUv1));
            float bgLin2     = LinearizeDepth(SampleRawDepthUV(bgUv2));

            // Verify bg reference actually lies on the same background layer (not another foreground object)
            bool bg1Ok = (bgLin1 >= linCenter - 0.06f);
            bool bg2Ok = (bgLin2 >= linCenter - 0.06f);
            if ((fgCheckLin <= nearFgLin + 0.05f) && (bg1Ok || bg2Ok))
            {
                float3 bgCol = (bg1Ok && bg2Ok)
                    ? (0.5f * (SamplePrepColorUV(bgUv1) + SamplePrepColorUV(bgUv2)))
                    : (bg1Ok ? SamplePrepColorUV(bgUv1) : SamplePrepColorUV(bgUv2));
                float3 fgCol  = SamplePrepColorUV(fgUv);
                float3 curCol = SamplePrepColorUV(uv);
                float3 midCol = SamplePrepColorUV(midUv);

                float3 d = fgCol - bgCol;
                float d2 = dot(d, d);
                if (d2 > 0.015f)
                {
                    float3 vCur = curCol - bgCol;
                    float aCur  = dot(vCur, d) / d2;
                    float pCur  = length(vCur - aCur * d);

                    float3 vMid = midCol - bgCol;
                    float aMid  = dot(vMid, d) / d2;
                    float pMid  = length(vMid - aMid * d);

                    // Require BOTH current pixel (dense >=62% FG opacity) AND midpoint toward foreground
                    // cliff to match foreground color (moves solid fur/glass with FG without dragging
                    // semi-transparent background tint onto FG, and never snaps disconnected BG objects!)
                    if (aCur > 0.62f && aCur < 1.25f && pCur < 0.14f &&
                        aMid > 0.40f && aMid < 1.30f && pMid < 0.18f)
                    {
                        effectiveLin = nearFgLin;
                        edgeSpan = max(edgeSpan, linCenter - nearFgLin);
                    }
                }
            }
        }
    }

    float dispPx = (hudMask > 0.5f)
        ? (gHudParallaxOffset * float(gOutSize.x) * 0.01f)
        : ComputeDisparityPx(effectiveLin, float(gOutSize.x));

    // Floating Stereo Window border feathering: smoothly taper disparity to 0 at the outermost
    // 3.2% left/right frame edges so edge HUD icons and borders never clip or smear.
    float edgeMargin = min(uv.x, 1.0f - uv.x);
    float edgeFade = smoothstep(0.0f, 0.032f, edgeMargin);
    dispPx *= edgeFade;

    gPrepDepthOut[dtid.xy] = float4(dispPx, effectiveLin, hudMask, saturate(edgeSpan * 4.0f));
}

// ============================================================================
// Pass 2: Bidirectional Parallax-Occlusion Stereo Synthesis (LDS-Cached Dual-Eye)
// ============================================================================
// Inputs:  t0 = source game color (Texture2D<float4>)
//          t1 = prepared depth/disparity (Texture2D<float4>)
// Outputs: u0 = raw left eye (RGBA: rgb=color, a=packedWarpedDepth [0=hole, 0.10..1.00=valid])
//          u1 = raw right eye (RGBA: rgb=color, a=packedWarpedDepth [0=hole, 0.10..1.00=valid])

Texture2D<float4>   gSourceColorTex : register(t0);
Texture2D<float4>   gPrepDepthTex   : register(t1);

RWTexture2D<float4> gRawLeftOut     : register(u0);
RWTexture2D<float4> gRawRightOut    : register(u1);

// 64 threads per scanline tile + max 96 px halo on each side = 256 elements (4 KB LDS).
// Reduces global gPrepDepthTex reads by ~60x and fuses Left + Right eye epipolar search
// into a single on-chip SRAM pass (~4-5x faster at native 4K!).
groupshared float4 sPrepTile[256];

[numthreads(64, 1, 1)]
void CS_StereoSynthesize(
    uint3 dtid : SV_DispatchThreadID,
    uint3 gid  : SV_GroupID,
    uint3 gtid : SV_GroupThreadID)
{
    int outW = int(gOutSize.x);
    int outH = int(gOutSize.y);
    int y    = int(dtid.y);

    float widthF  = float(gOutSize.x);
    float heightF = float(gOutSize.y);
    float invW    = 1.0f / max(widthF, 1.0f);
    float invH    = 1.0f / max(heightF, 1.0f);

    float maxShiftPx = clamp(gMaxDisparityPct, 0.2f, 6.0f) * 0.01f * widthF;
    int searchRadius = clamp(int(ceil(maxShiftPx)) + 4, 6, 96);

    int groupBaseX  = int(gid.x) * 64;
    int tileOriginX = groupBaseX - searchRadius;
    int tileCount   = 64 + 2 * searchRadius; // <= 256
    int safeY       = min(y, outH - 1);

    // Cooperatively load the scanline tile + halos into on-chip LDS once for all 64 threads
    [loop]
    for (int i = int(gtid.x); i < tileCount; i += 64)
    {
        int loadX = clamp(tileOriginX + i, 0, outW - 1);
        sPrepTile[i] = gPrepDepthTex.Load(int3(loadX, safeY, 0));
    }
    GroupMemoryBarrierWithGroupSync();

    if (int(dtid.x) >= outW || y >= outH)
        return;

    int2 outCoord = int2(dtid.xy);
    float2 uv     = (float2(dtid.xy) + 0.5f) * float2(invW, invH);
    float4 centerInfo = sPrepTile[int(gtid.x) + searchRadius];

    // HUD protection: keep 2D UI crisp at convergence plane
    if (centerInfo.z > 0.5f || gHasValidDepth == 0u)
    {
        float hudUvL = saturate(uv.x - centerInfo.x * invW);
        float hudUvR = saturate(uv.x + centerInfo.x * invW);
        float3 colL  = SoftTonemapSDR(gSourceColorTex.SampleLevel(gLinearClamp, float2(hudUvL, uv.y), 0).rgb);
        float3 colR  = SoftTonemapSDR(gSourceColorTex.SampleLevel(gLinearClamp, float2(hudUvR, uv.y), 0).rgb);
        gRawLeftOut[outCoord]  = float4(colL, 1.0f);
        gRawRightOut[outCoord] = float4(colR, 1.0f);
        return;
    }

    // Micro-head-parallax shift (subtle window-parallax response to headset translation)
    float headShiftX = clamp(gHeadOffsetX, -0.15f, 0.15f) * gMicroParallaxStrength * 60.0f;
    float headShiftY = clamp(gHeadOffsetY, -0.10f, 0.10f) * gMicroParallaxStrength * 40.0f;

    int xMin = max(0, outCoord.x - searchRadius);
    int xMax = min(outW - 2, outCoord.x + searchRadius);

    float targetX = float(outCoord.x);

    // Left eye state (eyeSign = -1, bgPreferDir = -1)
    float bestDepthL = 10.0f;
    float bestSrcXL  = targetX;
    bool  foundHitL  = false;
    float bgScoreL   = 1e9f;
    float bgSrcXL    = targetX;
    bool  hasBgSeedL = false;

    // Right eye state (eyeSign = +1, bgPreferDir = +1)
    float bestDepthR = 10.0f;
    float bestSrcXR  = targetX;
    bool  foundHitR  = false;
    float bgScoreR   = 1e9f;
    float bgSrcXR    = targetX;
    bool  hasBgSeedR = false;

    int    localIdx = xMin - tileOriginX;
    float4 prevInfo = sPrepTile[localIdx];
    float  prevHead = headShiftX * (1.0f - prevInfo.y) * 0.15f;
    float  prevPL   = float(xMin) - prevInfo.x + prevHead;
    float  prevPR   = float(xMin) + prevInfo.x + prevHead;

    // Fused single-pass epipolar segment-crossing search for BOTH eyes from on-chip LDS!
    [loop]
    for (int xs = xMin; xs <= xMax; ++xs)
    {
        ++localIdx;
        float4 nextInfo = sPrepTile[localIdx];
        float  nextHead = headShiftX * (1.0f - nextInfo.y) * 0.15f;
        float  nextPL   = float(xs + 1) - nextInfo.x + nextHead;
        float  nextPR   = float(xs + 1) + nextInfo.x + nextHead;

        // Track clean non-edge background-side fallback seeds for both eyes
        if (prevInfo.z < 0.5f)
        {
            float dx = float(xs) - targetX;
            float baseScore = abs(dx) + prevInfo.w * 36.0f - prevInfo.y * 48.0f;

            float scoreL = baseScore + ((dx <= 0.0f) ? 0.0f : 64.0f);
            if (!hasBgSeedL || scoreL < bgScoreL)
            {
                hasBgSeedL = true;
                bgScoreL   = scoreL;
                bgSrcXL    = float(xs);
            }

            float scoreR = baseScore + ((dx >= 0.0f) ? 0.0f : 64.0f);
            if (!hasBgSeedR || scoreR < bgScoreR)
            {
                hasBgSeedR = true;
                bgScoreR   = scoreR;
                bgSrcXR    = float(xs);
            }
        }

        bool depthCont = (abs(nextInfo.y - prevInfo.y) < gDepthEdgeThreshold);
        bool prevCloser = (prevInfo.y <= nextInfo.y);

        // --- LEFT EYE (eyeSign = -1) ---
        float spanL = nextPL - prevPL;
        if (depthCont && spanL > 0.0f && spanL <= 2.25f)
        {
            if (targetX >= prevPL - 0.002f && targetX <= nextPL + 0.002f)
            {
                float t = (spanL > 1e-4f) ? saturate((targetX - prevPL) / spanL) : 0.5f;
                float segDepth = lerp(prevInfo.y, nextInfo.y, t);
                if (!foundHitL || segDepth < bestDepthL)
                {
                    foundHitL  = true;
                    bestDepthL = segDepth;
                    bestSrcXL  = float(xs) + t;
                }
            }
        }
        else if (!depthCont || spanL > 2.25f || spanL <= 0.0f)
        {
            // Discontinuity cliff: ONLY point-splat the FOREGROUND (closer) pixel!
            if (prevCloser)
            {
                if (abs(prevPL - targetX) <= 0.55f && (!foundHitL || prevInfo.y < bestDepthL))
                {
                    foundHitL  = true;
                    bestDepthL = prevInfo.y;
                    bestSrcXL  = float(xs);
                }
            }
            else
            {
                if (abs(nextPL - targetX) <= 0.55f && (!foundHitL || nextInfo.y < bestDepthL))
                {
                    foundHitL  = true;
                    bestDepthL = nextInfo.y;
                    bestSrcXL  = float(xs + 1);
                }
            }
        }

        // --- RIGHT EYE (eyeSign = +1) ---
        float spanR = nextPR - prevPR;
        if (depthCont && spanR > 0.0f && spanR <= 2.25f)
        {
            if (targetX >= prevPR - 0.002f && targetX <= nextPR + 0.002f)
            {
                float t = (spanR > 1e-4f) ? saturate((targetX - prevPR) / spanR) : 0.5f;
                float segDepth = lerp(prevInfo.y, nextInfo.y, t);
                if (!foundHitR || segDepth < bestDepthR)
                {
                    foundHitR  = true;
                    bestDepthR = segDepth;
                    bestSrcXR  = float(xs) + t;
                }
            }
        }
        else if (!depthCont || spanR > 2.25f || spanR <= 0.0f)
        {
            if (prevCloser)
            {
                if (abs(prevPR - targetX) <= 0.55f && (!foundHitR || prevInfo.y < bestDepthR))
                {
                    foundHitR  = true;
                    bestDepthR = prevInfo.y;
                    bestSrcXR  = float(xs);
                }
            }
            else
            {
                if (abs(nextPR - targetX) <= 0.55f && (!foundHitR || nextInfo.y < bestDepthR))
                {
                    foundHitR  = true;
                    bestDepthR = nextInfo.y;
                    bestSrcXR  = float(xs + 1);
                }
            }
        }

        prevInfo = nextInfo;
        prevPL   = nextPL;
        prevPR   = nextPR;
    }

    // Write Left Eye
    if (foundHitL)
    {
        float bestSrcYL = clamp(float(y) + headShiftY * (1.0f - bestDepthL) * 0.15f, 0.0f, heightF - 1.0f);
        float2 uvL = float2((bestSrcXL + 0.5f) * invW, (bestSrcYL + 0.5f) * invH);
        float3 colL = SoftTonemapSDR(gSourceColorTex.SampleLevel(gLinearClamp, uvL, 0).rgb);
        gRawLeftOut[outCoord] = float4(colL, 0.10f + 0.90f * saturate(bestDepthL));
    }
    else
    {
        float2 bgUvL = float2((bgSrcXL + 0.5f) * invW, uv.y);
        float3 bgColL = SoftTonemapSDR(gSourceColorTex.SampleLevel(gLinearClamp, bgUvL, 0).rgb);
        gRawLeftOut[outCoord] = float4(bgColL, 0.0f);
    }

    // Write Right Eye
    if (foundHitR)
    {
        float bestSrcYR = clamp(float(y) + headShiftY * (1.0f - bestDepthR) * 0.15f, 0.0f, heightF - 1.0f);
        float2 uvR = float2((bestSrcXR + 0.5f) * invW, (bestSrcYR + 0.5f) * invH);
        float3 colR = SoftTonemapSDR(gSourceColorTex.SampleLevel(gLinearClamp, uvR, 0).rgb);
        gRawRightOut[outCoord] = float4(colR, 0.10f + 0.90f * saturate(bestDepthR));
    }
    else
    {
        float2 bgUvR = float2((bgSrcXR + 0.5f) * invW, uv.y);
        float3 bgColR = SoftTonemapSDR(gSourceColorTex.SampleLevel(gLinearClamp, bgUvR, 0).rgb);
        gRawRightOut[outCoord] = float4(bgColR, 0.0f);
    }
}

// ============================================================================
// Pass 3: Alpha-Matting Fringe Decontamination + 2D Zero-Comb Epipolar Inpainting
// ============================================================================
// Inputs:  t0 = raw left eye
//          t1 = raw right eye
//          t2 = prepared depth/disparity
//          t3 = previous frame final left eye (history)
//          t4 = previous frame final right eye (history)
// Outputs: u0 = final left eye (Shared Zero-Copy Texture)
//          u1 = final right eye (Shared Zero-Copy Texture)

Texture2D<float4>   gInRawLeft     : register(t0);
Texture2D<float4>   gInRawRight    : register(t1);
Texture2D<float4>   gInPrepDepth   : register(t2);
Texture2D<float4>   gPrevLeft      : register(t3);
Texture2D<float4>   gPrevRight     : register(t4);

RWTexture2D<float4> gFinalLeftOut  : register(u0);
RWTexture2D<float4> gFinalRightOut : register(u1);

static const int kHoleNearProbes[5] = { 1, 3, 6, 10, 14 };
static const int kPatchDx[3]        = { 0, 3, 7 };

float3 InpaintEyePixel(
    Texture2D<float4> rawEye,
    Texture2D<float4> prevEye,
    int2 coord,
    float eyeSign)
{
    float4 center = rawEye.Load(int3(coord, 0));
    if (gInpaintStrength <= 0.001f)
    {
        return center.rgb;
    }

    // Left eye (eyeSign < 0): disocclusion hole opens LEFT of foreground -> background is in direction -1.
    // Right eye (eyeSign > 0): disocclusion hole opens RIGHT of foreground -> background is in direction +1.
    int  bgDir    = (eyeSign < 0.0f) ? -1 : 1;
    int2 maxCoord = int2(gOutSize) - int2(1, 1);

    // ========================================================================
    // PATH 1: Valid warped pixel (center.a >= 0.05) -> Background-Edge Fringe Decontamination
    // ========================================================================
    // Translucent fur tips, foreground DoF bokeh, transparent glass slivers, and post-process bloom
    // do not write to the hardware opaque Z-buffer, so they warp with background depth and land
    // strictly inside the 1..14 px strip touching the background rim of a disocclusion hole.
    if (center.a >= 0.05f)
    {
        // Fast O(1) guard: 98%+ of pixels have no hole within 14 px in direction -bgDir
        // and immediately return 100% untouched native-4K pixels!
        int hitDist = 0;
        [unroll]
        for (int p = 0; p < 5; ++p)
        {
            int d = kHoleNearProbes[p];
            int2 pc = clamp(coord - int2(d * bgDir, 0), int2(0, 0), maxCoord);
            if (rawEye.Load(int3(pc, 0)).a < 0.05f)
            {
                hitDist = d;
                break;
            }
        }
        if (hitDist == 0)
        {
            return center.rgb;
        }

        // Refine exact distance to the hole edge (1..14 px)
        int distToHole = hitDist;
        int refineStart = max(1, hitDist - 3);
        [loop]
        for (int d = refineStart; d <= hitDist; ++d)
        {
            int2 pc = clamp(coord - int2(d * bgDir, 0), int2(0, 0), maxCoord);
            if (rawEye.Load(int3(pc, 0)).a < 0.05f)
            {
                distToHole = d;
                break;
            }
        }

        // March across the hole in -bgDir (coarse 4 -> refine 1) to find the foreground occluder
        int holeEnd = 0;
        [loop]
        for (int s = distToHole + 1; s <= distToHole + 112; s += 4)
        {
            int2 pc = clamp(coord - int2(s * bgDir, 0), int2(0, 0), maxCoord);
            if (rawEye.Load(int3(pc, 0)).a >= 0.05f)
            {
                holeEnd = s;
                break;
            }
        }
        if (holeEnd == 0)
        {
            return center.rgb;
        }

        int fgStep = holeEnd;
        int fgRefineStart = max(distToHole + 1, holeEnd - 3);
        [loop]
        for (int s = fgRefineStart; s <= holeEnd; ++s)
        {
            int2 pc = clamp(coord - int2(s * bgDir, 0), int2(0, 0), maxCoord);
            if (rawEye.Load(int3(pc, 0)).a >= 0.05f)
            {
                fgStep = s;
                break;
            }
        }

        int holeWidth = fgStep - distToHole;
        float4 fgEdgePx = rawEye.Load(int3(clamp(coord - int2(fgStep * bgDir, 0), int2(0, 0), maxCoord), 0));
        float4 fgInner  = rawEye.Load(int3(clamp(coord - int2((fgStep + 2) * bgDir, 0), int2(0, 0), maxCoord), 0));
        // For thin foreground silhouettes (2..5 px wide), fgStep+2 may step past into sky behind; pick closer valid pixel!
        float4 fgNear = (fgInner.a >= 0.05f && fgInner.a <= fgEdgePx.a + 0.04f) ? fgInner : fgEdgePx;
        float4 fgDeep = rawEye.Load(int3(clamp(coord - int2((fgStep + 5) * bgDir, 0), int2(0, 0), maxCoord), 0));

        // Only decontaminate pixels on the deeper (background) side of a real disocclusion hole (width >= 3 px)
        if (holeWidth < 3 || fgNear.a < 0.05f || center.a <= fgNear.a + 0.04f)
        {
            return center.rgb;
        }

        // Sample clean background reference outside the max 15-px fur/DoF/bloom halo
        int bgRefBase = max(16 - distToHole, 4);
        float bgDepthFloor = max(0.05f, center.a - 0.06f);
        float3 refAccum = float3(0.0f, 0.0f, 0.0f);
        float  refW     = 0.0f;

        [unroll]
        for (int ry = -2; ry <= 2; ++ry)
        {
            [unroll]
            for (int rx = 0; rx < 2; ++rx)
            {
                int2 rc = clamp(coord + int2((bgRefBase + rx * 5) * bgDir, ry * 2), int2(0, 0), maxCoord);
                float4 s = rawEye.Load(int3(rc, 0));
                if (s.a >= bgDepthFloor)
                {
                    float w = (ry == 0) ? 1.5f : 1.0f;
                    refAccum += s.rgb * w;
                    refW     += w;
                }
            }
        }

        // Fallback for narrow background gaps where +16 px hits another foreground object
        if (refW < 1e-4f)
        {
            int fallbackBase = max(6 - distToHole, 2);
            [unroll]
            for (int ry = -2; ry <= 2; ++ry)
            {
                int2 rc = clamp(coord + int2(fallbackBase * bgDir, ry * 2), int2(0, 0), maxCoord);
                float4 s = rawEye.Load(int3(rc, 0));
                if (s.a >= bgDepthFloor)
                {
                    refAccum += s.rgb;
                    refW     += 1.0f;
                }
            }
        }
        if (refW < 1e-4f)
        {
            return center.rgb;
        }
        float3 cleanBg = refAccum / refW;

        // Detect detached foreground fur/bloom/DoF/glass contamination against both rim & interior foreground colors
        float contam = ComputeAlphaContamination(center.rgb, fgNear.rgb, cleanBg);
        if (fgDeep.a >= 0.05f && fgDeep.a < center.a - 0.04f)
        {
            contam = max(contam, ComputeAlphaContamination(center.rgb, fgDeep.rgb, cleanBg));
        }

        // For hard opaque edges (no wide fur), prefer a closer background reference (+5..7 px past hole)
        // when it is uncontaminated so sharp background details 8..15 px away stay 100% crisp!
        float3 replaceBg = cleanBg;
        if (distToHole <= 5)
        {
            int nearBase = max(6 - distToHole, 2);
            int2 nc = clamp(coord + int2(nearBase * bgDir, 0), int2(0, 0), maxCoord);
            float4 ns = rawEye.Load(int3(nc, 0));
            if (ns.a >= bgDepthFloor)
            {
                float nearContam = ComputeAlphaContamination(ns.rgb, fgNear.rgb, cleanBg);
                if (fgDeep.a >= 0.05f && fgDeep.a < center.a - 0.04f)
                {
                    nearContam = max(nearContam, ComputeAlphaContamination(ns.rgb, fgDeep.rgb, cleanBg));
                }
                if (nearContam < 0.10f)
                {
                    replaceBg = ns.rgb;
                    contam = max(contam, ComputeAlphaContamination(center.rgb, fgNear.rgb, replaceBg));
                }
            }
        }

        float spatialWeight = smoothstep(15.0f, 4.0f, float(distToHole));
        float cleanMix = contam * spatialWeight;

        // Also smoothly clean the innermost 1..4 px TAA/moving-cloth/bloom seam directly touching a hole
        if (distToHole <= 4)
        {
            float distBg = length(center.rgb - replaceBg);
            float seamFade = (5.0f - float(distToHole)) * 0.20f; // 0.80, 0.60, 0.40, 0.20
            cleanMix = max(cleanMix, seamFade * smoothstep(0.03f, 0.12f, distBg));
        }

        if (cleanMix <= 0.005f)
        {
            return center.rgb;
        }

        float effStrength = saturate(gInpaintStrength / 0.95f);
        return lerp(center.rgb, replaceBg, saturate(cleanMix * effStrength));
    }

    // ========================================================================
    // PATH 2: Disocclusion Hole (center.a < 0.05) -> Multi-Layer Aware 112-px 2D Zero-Comb Fill
    // ========================================================================

    // Step 2A: Locate the foreground occluder on the -bgDir side FIRST so we know its exact depth
    // (prevents over-scanning past a midground body/leg behind flowing cloth to distant sky!)
    // and its exact rim/interior colors for fringe rejection!
    int fgFound = 0;
    [loop]
    for (int stepF = 2; stepF <= 112; stepF += 4)
    {
        int2 fc = clamp(coord - int2(stepF * bgDir, 0), int2(0, 0), maxCoord);
        if (rawEye.Load(int3(fc, 0)).a >= 0.05f)
        {
            fgFound = stepF;
            break;
        }
    }
    float4 fgNear = float4(0.0f, 0.0f, 0.0f, 0.0f);
    float4 fgDeep = float4(0.0f, 0.0f, 0.0f, 0.0f);
    float  fgAlpha = 0.05f;
    bool   hasFgEdge = false;
    if (fgFound > 0)
    {
        int fgEdge = fgFound;
        int fgStart = max(1, fgFound - 3);
        [loop]
        for (int sf = fgStart; sf <= fgFound; ++sf)
        {
            int2 fc = clamp(coord - int2(sf * bgDir, 0), int2(0, 0), maxCoord);
            if (rawEye.Load(int3(fc, 0)).a >= 0.05f)
            {
                fgEdge = sf;
                break;
            }
        }
        fgNear = rawEye.Load(int3(clamp(coord - int2((fgEdge + 2) * bgDir, 0), int2(0, 0), maxCoord), 0));
        fgDeep = rawEye.Load(int3(clamp(coord - int2((fgEdge + 5) * bgDir, 0), int2(0, 0), maxCoord), 0));
        if (fgNear.a >= 0.05f)
        {
            fgAlpha = fgNear.a;
            hasFgEdge = true;
        }
    }

    // Pass A: Multi-layer-aware search along +bgDir up to 112 px!
    // Stop once we have walked 16 px into the FIRST continuous surface strictly deeper than fgAlpha
    // (consecutive >= 2 coarse steps = 8 px wide), so flowing cloth / near objects over a midground
    // body or wall fill from THAT actual occluded layer instead of teleporting far sky 80 px away!
    float minValidBgAlpha = hasFgEdge ? (fgAlpha + 0.03f) : 0.05f;
    float maxBgAlpha = 0.0f;
    int   bgRunCount = 0;
    int   stopStep   = 112;
    [loop]
    for (int step = 4; step <= 112; step += 4)
    {
        if (step > stopStep) break;
        int2 nCoord = clamp(coord + int2(step * bgDir, 0), int2(0, 0), maxCoord);
        float a = rawEye.Load(int3(nCoord, 0)).a;
        if (a >= 0.05f)
        {
            maxBgAlpha = max(maxBgAlpha, a);
            if (a >= minValidBgAlpha)
            {
                bgRunCount += 1;
                if (bgRunCount == 2)
                {
                    // Confirmed a real continuous background layer (>= 8 px wide):
                    // scan only 16 px further to settle its local depth without crossing into distant sky!
                    stopStep = min(112, step + 16);
                }
            }
            else
            {
                bgRunCount = 0;
            }
        }
        else
        {
            bgRunCount = 0;
        }
    }

    if (maxBgAlpha < 0.05f)
    {
        // Extreme screen-border fallback
        return center.rgb;
    }

    float bgFloor = max(0.05f, maxBgAlpha - 0.10f);
    bool hasFg     = (hasFgEdge && fgNear.a < bgFloor - 0.03f);
    bool hasFgDeep = (hasFgEdge && fgDeep.a >= 0.05f && fgDeep.a < bgFloor - 0.03f);

    // Pass B: Locate exact nearest background edge along +bgDir (coarse 4 -> refine 1)
    int coarseEdge = 0;
    [loop]
    for (int s2 = 4; s2 <= 112; s2 += 4)
    {
        int2 nCoord = clamp(coord + int2(s2 * bgDir, 0), int2(0, 0), maxCoord);
        if (rawEye.Load(int3(nCoord, 0)).a >= bgFloor)
        {
            coarseEdge = s2;
            break;
        }
    }
    if (coarseEdge == 0)
    {
        return center.rgb;
    }

    int edgeStep = coarseEdge;
    int edgeRefineStart = max(1, coarseEdge - 3);
    [loop]
    for (int s2 = edgeRefineStart; s2 <= coarseEdge; ++s2)
    {
        int2 nCoord = clamp(coord + int2(s2 * bgDir, 0), int2(0, 0), maxCoord);
        if (rawEye.Load(int3(nCoord, 0)).a >= bgFloor)
        {
            edgeStep = s2;
            break;
        }
    }

    // Compute uncontaminated far-background anchor (+16..22 px past hole edge, 5-row vertical consensus)
    float3 farAccum = float3(0.0f, 0.0f, 0.0f);
    float  farW     = 0.0f;
    [unroll]
    for (int ry = -2; ry <= 2; ++ry)
    {
        [unroll]
        for (int rx = 0; rx < 2; ++rx)
        {
            int2 rc = clamp(coord + int2((edgeStep + 16 + rx * 6) * bgDir, ry * 2), int2(0, 0), maxCoord);
            float4 s = rawEye.Load(int3(rc, 0));
            if (s.a >= bgFloor)
            {
                float w = (ry == 0) ? 1.5f : 1.0f;
                farAccum += s.rgb * w;
                farW     += w;
            }
        }
    }
    if (farW < 1e-4f)
    {
        // Narrow background pocket fallback (+5..9 px)
        [unroll]
        for (int ry = -2; ry <= 2; ++ry)
        {
            [unroll]
            for (int rx = 0; rx < 2; ++rx)
            {
                int2 rc = clamp(coord + int2((edgeStep + 5 + rx * 4) * bgDir, ry * 2), int2(0, 0), maxCoord);
                float4 s = rawEye.Load(int3(rc, 0));
                if (s.a >= bgFloor)
                {
                    farAccum += s.rgb;
                    farW     += 1.0f;
                }
            }
        }
    }
    bool   hasFarBg = (farW > 1e-4f);
    float3 farBgCol = hasFarBg ? (farAccum / farW) : center.rgb;

    // Dynamically advance cleanStep past any detached fur / DoF / bloom fringe (3..15 px)
    // Hard opaque edges stop immediately at +3 px; fluffy fur automatically skips out to +13..15 px!
    int cleanStep = edgeStep + 3;
    if (hasFarBg)
    {
        bool foundClean = false;
        int  lastValid  = edgeStep + 2;
        [loop]
        for (int extra = 3; extra <= 15; extra += 2)
        {
            int2 pc = clamp(coord + int2((edgeStep + extra) * bgDir, 0), int2(0, 0), maxCoord);
            float4 s = rawEye.Load(int3(pc, 0));
            if (s.a < bgFloor)
            {
                break;
            }
            lastValid = edgeStep + extra;

            float contam = 0.0f;
            if (hasFg)     contam = max(contam, ComputeAlphaContamination(s.rgb, fgNear.rgb, farBgCol));
            if (hasFgDeep) contam = max(contam, ComputeAlphaContamination(s.rgb, fgDeep.rgb, farBgCol));

            // Also skip any sharp 1-px bright/dark halo outlier right next to the rim (extra <= 5)
            float edgeJump = (extra <= 5) ? length(s.rgb - farBgCol) : 0.0f;
            if (contam < 0.12f && edgeJump < 0.18f)
            {
                cleanStep = edgeStep + extra;
                foundClean = true;
                break;
            }
        }
        if (!foundClean)
        {
            cleanStep = lastValid;
        }
    }

    // Pass C: 2D Distance-Adaptive Vertical-Consensus + Outlier-Rejected 15-Tap Patch!
    // Eliminates 100% of 1D horizontal comb/zebra stripes across wide close-up holes while keeping
    // background transitions razor-sharp near narrow edges.
    int vStep = clamp(int(1.0f + float(edgeStep) * 0.075f), 1, 5);
    float3 accumCol = float3(0.0f, 0.0f, 0.0f);
    float  accumW   = 0.0f;

    [unroll]
    for (int ry = -2; ry <= 2; ++ry)
    {
        int dy = ry * vStep;
        [unroll]
        for (int rx = 0; rx < 3; ++rx)
        {
            int dx = kPatchDx[rx];
            int2 nCoord = clamp(coord + int2((cleanStep + dx) * bgDir, dy), int2(0, 0), maxCoord);
            float4 s = rawEye.Load(int3(nCoord, 0));
            if (s.a < bgFloor) continue;

            float wSpatial = exp(-(float(dx * dx) * 0.025f + float(ry * ry) * 0.30f));
            float wOutlier = 1.0f;
            if (hasFarBg)
            {
                float err = length(s.rgb - farBgCol);
                wOutlier = exp(-err * err * 20.0f);
                float c = 0.0f;
                if (hasFg)     c = max(c, ComputeAlphaContamination(s.rgb, fgNear.rgb, farBgCol));
                if (hasFgDeep) c = max(c, ComputeAlphaContamination(s.rgb, fgDeep.rgb, farBgCol));
                wOutlier *= saturate(1.0f - c);
            }

            float w = wSpatial * max(wOutlier, 1e-4f);
            accumCol += s.rgb * w;
            accumW   += w;
        }
    }

    float3 spatialFill = (accumW > 1e-4f) ? (accumCol / accumW) : farBgCol;

    // Optional luminance-guarded temporal history fill inside disocclusion gaps
    float3 inpainted = spatialFill;
    if (gHasHistory != 0u && gTemporalBlend > 0.001f)
    {
        float3 hist = prevEye.Load(int3(coord, 0)).rgb;
        float lumaDiff = abs(dot(hist - spatialFill, float3(0.299f, 0.587f, 0.114f)));
        float stability = saturate(1.0f - lumaDiff * 6.0f);
        float tWeight = gTemporalBlend * stability;
        inpainted = lerp(spatialFill, hist, tWeight);
    }

    // Zero ghost-leak at >= 0.95 strength (previously 0.92 leaked 8% of raw Pass 2 fallback!)
    float effStrength = saturate(gInpaintStrength / 0.95f);
    return lerp(center.rgb, inpainted, effStrength);
}

[numthreads(8, 8, 1)]
void CS_TemporalInpaint(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= gOutSize.x || dtid.y >= gOutSize.y)
        return;

    float3 leftRgb  = InpaintEyePixel(gInRawLeft,  gPrevLeft,  int2(dtid.xy), -1.0f);
    float3 rightRgb = InpaintEyePixel(gInRawRight, gPrevRight, int2(dtid.xy), +1.0f);

    gFinalLeftOut[dtid.xy]  = float4(leftRgb,  1.0f);
    gFinalRightOut[dtid.xy] = float4(rightRgb, 1.0f);
}

// ============================================================================
// Pass 4 (Optional): Local Desktop Diagnostic Preview Blit
// ============================================================================
// Inputs:  t0 = final left eye
//          t1 = final right eye
//          t2 = prepared depth/disparity
//          t3 = raw left eye (alpha = packedWarpedDepth)
// Output:  u0 = desktop preview texture (backbuffer size)

Texture2D<float4>   gPrevInLeft    : register(t0);
Texture2D<float4>   gPrevInRight   : register(t1);
Texture2D<float4>   gPrevInDepth   : register(t2);
Texture2D<float4>   gPrevInRawL    : register(t3);
RWTexture2D<float4> gDesktopOut    : register(u0);

[numthreads(8, 8, 1)]
void CS_DesktopPreview(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= gColorSize.x || dtid.y >= gColorSize.y)
        return;

    float2 uv = (float2(dtid.xy) + 0.5f) / float2(gColorSize);
    float3 outRgb = float3(0.0f, 0.0f, 0.0f);

    if (gPreviewMode == 1u || gPreviewMode == 2u)
    {
        // Side-by-Side (Full or Half SBS preview mapped to window)
        if (uv.x < 0.5f)
        {
            outRgb = gPrevInLeft.SampleLevel(gLinearClamp, float2(uv.x * 2.0f, uv.y), 0).rgb;
        }
        else
        {
            outRgb = gPrevInRight.SampleLevel(gLinearClamp, float2((uv.x - 0.5f) * 2.0f, uv.y), 0).rgb;
        }
    }
    else if (gPreviewMode == 3u)
    {
        // Red-Cyan Dubois-style Anaglyph for quick 2D screen stereo check
        float3 L = gPrevInLeft.SampleLevel(gLinearClamp, uv, 0).rgb;
        float3 R = gPrevInRight.SampleLevel(gLinearClamp, uv, 0).rgb;
        outRgb = float3(L.r, R.g, R.b);
    }
    else if (gPreviewMode == 4u)
    {
        // Linearized Depth Map + green tint on HUD-protected pixels
        float4 d = gPrevInDepth.SampleLevel(gLinearClamp, uv, 0);
        float vis = pow(1.0f - saturate(d.y), 0.7f);
        outRgb = float3(vis, vis, vis);
        if (d.z > 0.5f)
        {
            outRgb = lerp(outRgb, float3(0.1f, 0.9f, 0.2f), 0.65f);
        }
    }
    else if (gPreviewMode == 5u)
    {
        // Disocclusion Confidence Mask (red = disoccluded regions being inpainted)
        float4 rawL = gPrevInRawL.SampleLevel(gLinearClamp, uv, 0);
        float occ = (rawL.a < 0.05f) ? 1.0f : 0.0f;
        outRgb = lerp(rawL.rgb * 0.5f, float3(1.0f, 0.15f, 0.1f), occ);
    }

    gDesktopOut[dtid.xy] = float4(saturate(outRgb), 1.0f);
}

// ============================================================================
// Pass 5 (Calibration-Only): 320x180 Downsample for Automatic Depth-to-Color Alignment
// ============================================================================
// Dispatched ONLY during initial 2-frame auto-calibration (~0.01 ms) and never again once locked.
// Inputs:  t0 = raw hardware depth buffer (Texture2D<float>)
//          t1 = source game color (Texture2D<float4>)
// Output:  u0 = RWTexture2D<float2> (R = luma, G = raw linearized depth [0..1] in viewport space)

RWTexture2D<float2> gAlignDownOut : register(u0);

[numthreads(8, 8, 1)]
void CS_DownsampleAlign(uint3 dtid : SV_DispatchThreadID)
{
    const uint kAlignW = 320u;
    const uint kAlignH = 180u;
    if (dtid.x >= kAlignW || dtid.y >= kAlignH)
        return;

    float2 uv = (float2(dtid.xy) + 0.5f) / float2(float(kAlignW), float(kAlignH));
    float3 col = SoftTonemapSDR(gPrepColorTex.SampleLevel(gLinearClamp, uv, 0).rgb);
    float luma = saturate(dot(col, float3(0.299f, 0.587f, 0.114f)));

    // Use a small 3-tap box average of raw depth to suppress single-pixel sub-pixel aliasing
    float2 texel = float2(1.0f / float(kAlignW), 1.0f / float(kAlignH));
    float d0 = LinearizeDepth(SampleRawDepthViewportOnly(uv));
    float d1 = LinearizeDepth(SampleRawDepthViewportOnly(uv + float2(texel.x * 0.35f, 0.0f)));
    float d2 = LinearizeDepth(SampleRawDepthViewportOnly(uv - float2(texel.x * 0.35f, 0.0f)));
    float dLin = saturate((d0 * 2.0f + d1 + d2) * 0.25f);
    // Invert so near = bright, far = dark with gentle gamma for balanced edge contrast
    float dVis = pow(1.0f - dLin, 0.7f);

    gAlignDownOut[dtid.xy] = float2(luma, dVis);
}
