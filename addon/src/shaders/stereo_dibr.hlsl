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
    uint   gPadFlags;

    float2 gDepthVpOrigin;
    float2 gDepthVpScale;

    float2 gDepthAlignScale;
    float2 gDepthAlignOffset;

    float  gDepthLensK1;
    float3 gPadAlign;
};

SamplerState gLinearClamp : register(s0);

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

static const float kDisparityDepthOffset = 0.08f;

float EncodeNormalizedDisparity(float linDepth01)
{
    const float invNear = 1.0f / kDisparityDepthOffset;
    const float invFar  = 1.0f / (1.0f + kDisparityDepthOffset);
    float d = saturate(linDepth01);
    return saturate((1.0f / (d + kDisparityDepthOffset) - invFar) / (invNear - invFar));
}

// CS_StereoSynthesize looks for the source of a pixel at most this many pixels to either side.
static const int kMaxSearchRadius = 480;
// What the search keeps free on top of the widest shift. The head shift stays below 1.5 pixels and
// a segment ends one pixel after it starts.
static const int kSearchMarginPx = 4;

// The widest shift of an eye, in pixels. The settings arrive inside their ranges (see `limits` in
// stereo_params.hpp), so the only bound added here is the reach of the search.
float MaxDisparityPx(float widthF)
{
    return min(gMaxDisparityPct * 0.01f * widthF, float(kMaxSearchRadius - kSearchMarginPx));
}

float ComputeDisparityPx(float linDepth01, float widthF)
{
    float d = clamp(linDepth01, 0.001f, 1.0f);

    float invD = 1.0f / (d + kDisparityDepthOffset);
    float invC = 1.0f / (gConvergence + kDisparityDepthOffset);
    float parallaxPx = (invC - invD) * 0.0055f * gSeparation * widthF;

    float maxPx = MaxDisparityPx(widthF);
    return clamp(parallaxPx, -maxPx * 0.60f, maxPx);
}

// The shift of the HUD, in pixels. As for the scene, a positive shift is behind the screen.
float HudDisparityPx(float widthF)
{
    return gHudParallaxOffset * 0.01f * widthF;
}

// The eye images hold colours from 0 to 1 and a float back buffer can hold more. A colour above 1
// is scaled by its largest channel, which keeps the hue that clamping each channel would shift.
float3 ClipToDisplayRange(float3 c)
{
    float peak = max(c.r, max(c.g, c.b));
    return saturate(c / max(peak, 1.0f));
}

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

Texture2D<float>    gRawDepthTex   : register(t0);
Texture2D<float4>   gPrepColorTex  : register(t1);
RWTexture2D<float4> gPrepDepthOut  : register(u0);

// `uv` runs over the game's viewport, which can be a part of the depth texture.
float SampleRawDepthViewportOnly(float2 uv)
{
    float2 inViewport = saturate(uv);
    if (gFlipDepthY != 0u)
    {
        inViewport.y = 1.0f - inViewport.y;
    }
    float2 depthSize = float2(gDepthSize);
    int2 firstTexel = int2(round(gDepthVpOrigin * depthSize));
    int2 lastTexel  = min(int2(round((gDepthVpOrigin + gDepthVpScale) * depthSize)), int2(gDepthSize)) - int2(1, 1);
    int2 coord = clamp(int2((gDepthVpOrigin + inViewport * gDepthVpScale) * depthSize), firstTexel, lastTexel);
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
    return ClipToDisplayRange(gPrepColorTex.SampleLevel(gLinearClamp, saturate(uv), 0).rgb);
}

// A HUD is drawn at the near plane, so its depth says nothing about the scene.
bool IsHudDepth(float rawZ)
{
    if (gHudProtection == 0u)
    {
        return false;
    }
    return (gReversedZ != 0u) ? (rawZ >= 1.0f - gHudDepthThreshold) : (rawZ <= gHudDepthThreshold);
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
        gPrepDepthOut[dtid.xy] = float4(0.0f, gConvergence, 1.0f, 0.0f);
        return;
    }

    float2 invSize = float2(1.0f / max(float(gOutSize.x), 1.0f), 1.0f / max(float(gOutSize.y), 1.0f));
    float2 uv = (float2(dtid.xy) + 0.5f) * invSize;
    float rawCenter = SampleRawDepthUV(uv);
    float linCenter = LinearizeDepth(rawCenter);

    float hudMask = IsHudDepth(rawCenter) ? 1.0f : 0.0f;

    float minLinDepth = linCenter;
    float maxLinDepth = linCenter;
    float minSceneLinDepth = linCenter;
    int radius = gEdgeDilationPx;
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
            float nRaw = SampleRawDepthUV(nUv);
            float nLin = LinearizeDepth(nRaw);
            minLinDepth = min(minLinDepth, nLin);
            maxLinDepth = max(maxLinDepth, nLin);
            if (!IsHudDepth(nRaw))
            {
                minSceneLinDepth = min(minSceneLinDepth, nLin);
            }
        }
    }

    float edgeSpan = maxLinDepth - minLinDepth;
    float effectiveLin = linCenter;
    bool snapped = false;

    if (hudMask < 0.5f && edgeSpan > gDepthEdgeThreshold && (linCenter - minSceneLinDepth) > 0.04f)
    {
        effectiveLin = minSceneLinDepth;
        snapped = true;
    }

    if (!snapped && hudMask < 0.5f && gEdgeDilationPx > 0)
    {
        int2 bestOff = int2(0, 0);
        float nearFgLin = linCenter;
        bool foundNearCliff = false;

        [unroll]
        for (int i = 0; i < 10; ++i)
        {
            int2 off = kFgCliffProbes[i];
            float pRaw = SampleRawDepthUV(uv + float2(off) * invSize);
            float pLin = LinearizeDepth(pRaw);
            if (!IsHudDepth(pRaw) && (linCenter - pLin) > gDepthEdgeThreshold)
            {
                bestOff = off;
                nearFgLin = pLin;
                foundNearCliff = true;
                break;
            }
        }

        if (foundNearCliff)
        {
            float2 dirToFg = normalize(float2(bestOff));
            float2 fgUv    = uv + (float2(bestOff) + dirToFg * 2.5f) * invSize;
            float2 midUv   = uv + (float2(bestOff) * 0.5f) * invSize;
            float2 bgUv1   = uv - dirToFg * 14.0f * invSize;
            float2 bgUv2   = uv - dirToFg * 18.0f * invSize;

            float fgCheckLin = LinearizeDepth(SampleRawDepthUV(fgUv));
            float bgLin1     = LinearizeDepth(SampleRawDepthUV(bgUv1));
            float bgLin2     = LinearizeDepth(SampleRawDepthUV(bgUv2));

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
        ? HudDisparityPx(float(gOutSize.x))
        : ComputeDisparityPx(effectiveLin, float(gOutSize.x));

    // The shift fades to nothing at the side edges, so no eye needs picture from outside the frame.
    // The fade is 1.6 times as wide as the shift at least. Any narrower and its steepest part would
    // move a column past its neighbour and fold the picture over itself.
    float edgeMargin = min(uv.x, 1.0f - uv.x);
    float fadeWidth = max(0.032f, 1.6f * abs(dispPx) * invSize.x);
    dispPx *= smoothstep(0.0f, fadeWidth, edgeMargin);

    gPrepDepthOut[dtid.xy] = float4(dispPx, effectiveLin, hudMask, saturate(edgeSpan * 4.0f));
}

Texture2D<float4>   gSourceColorTex : register(t0);
Texture2D<float4>   gPrepDepthTex   : register(t1);

RWTexture2D<float4> gRawLeftOut     : register(u0);
RWTexture2D<float4> gRawRightOut    : register(u1);

// One thread group of 64 pixels and the reach of the search on both sides.
groupshared float4 sPrepTile[64 + 2 * kMaxSearchRadius];

// What the alpha of a raw eye pixel tells CS_TemporalInpaint. Below 0.05 the pixel is a hole. A
// scene pixel carries its depth, from 0.10 for the nearest to 1 for the farthest. A HUD pixel
// carries kHudAlpha, which lies between the two, and everything from kSceneAlpha up is scene.
static const float kHudAlpha   = 0.075f;
static const float kSceneAlpha = 0.09f;

void UpdateEyeHit(
    float targetX,
    int xs,
    float prevP,
    float nextP,
    float prevDepth,
    float nextDepth,
    bool depthCont,
    float maxContSpan,
    bool prevCloser,
    inout bool foundHit,
    inout float bestDepth,
    inout float bestSrcX)
{
    float span = nextP - prevP;
    if (depthCont && span > 0.0f && span <= maxContSpan)
    {
        if (targetX >= prevP - 0.002f && targetX <= nextP + 0.002f)
        {
            float t = (span > 1e-4f) ? saturate((targetX - prevP) / span) : 0.5f;
            float segDepth = lerp(prevDepth, nextDepth, t);
            if (!foundHit || segDepth < bestDepth)
            {
                foundHit  = true;
                bestDepth = segDepth;
                bestSrcX  = float(xs) + t;
            }
        }
    }
    else if (!depthCont || span > maxContSpan || span <= 0.0f)
    {
        if (prevCloser)
        {
            if (abs(prevP - targetX) <= 0.55f && (!foundHit || prevDepth < bestDepth))
            {
                foundHit  = true;
                bestDepth = prevDepth;
                bestSrcX  = float(xs);
            }
        }
        else
        {
            if (abs(nextP - targetX) <= 0.55f && (!foundHit || nextDepth < bestDepth))
            {
                foundHit  = true;
                bestDepth = nextDepth;
                bestSrcX  = float(xs + 1);
            }
        }
    }
}

float4 SampleWarpedEye(
    bool foundHit,
    float bestDepth,
    float bestSrcX,
    float bgSrcX,
    int y,
    float heightF,
    float invW,
    float invH,
    float uvY,
    float headShiftY)
{
    if (foundHit)
    {
        float bestSrcY = clamp(float(y) + headShiftY * (1.0f - bestDepth) * 0.15f, 0.0f, heightF - 1.0f);
        float2 eyeUv = float2((bestSrcX + 0.5f) * invW, (bestSrcY + 0.5f) * invH);
        float3 col = ClipToDisplayRange(gSourceColorTex.SampleLevel(gLinearClamp, eyeUv, 0).rgb);
        return float4(col, 0.10f + 0.90f * saturate(bestDepth));
    }
    float2 bgUv = float2((bgSrcX + 0.5f) * invW, uvY);
    float3 bgCol = ClipToDisplayRange(gSourceColorTex.SampleLevel(gLinearClamp, bgUv, 0).rgb);
    return float4(bgCol, 0.0f);
}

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

    float widestShiftPx = max(MaxDisparityPx(widthF), abs(HudDisparityPx(widthF)));
    int searchRadius = min(int(ceil(widestShiftPx)) + kSearchMarginPx, kMaxSearchRadius);

    int groupBaseX  = int(gid.x) * 64;
    int tileOriginX = groupBaseX - searchRadius;
    int tileCount   = 64 + 2 * searchRadius;
    int safeY       = min(y, outH - 1);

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

    if (centerInfo.z > 0.5f || gHasValidDepth == 0u)
    {
        float hudUvL = saturate(uv.x + centerInfo.x * invW);
        float hudUvR = saturate(uv.x - centerInfo.x * invW);
        float3 colL  = ClipToDisplayRange(gSourceColorTex.SampleLevel(gLinearClamp, float2(hudUvL, uv.y), 0).rgb);
        float3 colR  = ClipToDisplayRange(gSourceColorTex.SampleLevel(gLinearClamp, float2(hudUvR, uv.y), 0).rgb);
        gRawLeftOut[outCoord]  = float4(colL, kHudAlpha);
        gRawRightOut[outCoord] = float4(colR, kHudAlpha);
        return;
    }

    float headShiftX = clamp(gHeadOffsetX, -0.15f, 0.15f) * gMicroParallaxStrength * 60.0f;
    float headShiftY = clamp(gHeadOffsetY, -0.10f, 0.10f) * gMicroParallaxStrength * 40.0f;

    int xMin = max(0, outCoord.x - searchRadius);
    int xMax = min(outW - 2, outCoord.x + searchRadius - 1);

    float targetX = float(outCoord.x);

    float bestDepthL = 10.0f;
    float bestSrcXL  = targetX;
    bool  foundHitL  = false;
    float bgScoreL   = 1e9f;
    float bgSrcXL    = targetX;
    bool  hasBgSeedL = false;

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

    [loop]
    for (int xs = xMin; xs <= xMax; ++xs)
    {
        ++localIdx;
        float4 nextInfo = sPrepTile[localIdx];
        float  nextHead = headShiftX * (1.0f - nextInfo.y) * 0.15f;
        float  nextPL   = float(xs + 1) - nextInfo.x + nextHead;
        float  nextPR   = float(xs + 1) + nextInfo.x + nextHead;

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

        float depthDiff = abs(nextInfo.y - prevInfo.y);
        bool depthCont = (depthDiff < gDepthEdgeThreshold);
        float maxContSpan = (depthDiff < 0.025f) ? 3.75f : 2.25f;
        bool prevCloser = (prevInfo.y <= nextInfo.y);

        UpdateEyeHit(targetX, xs, prevPL, nextPL, prevInfo.y, nextInfo.y,
                     depthCont, maxContSpan, prevCloser,
                     foundHitL, bestDepthL, bestSrcXL);
        UpdateEyeHit(targetX, xs, prevPR, nextPR, prevInfo.y, nextInfo.y,
                     depthCont, maxContSpan, prevCloser,
                     foundHitR, bestDepthR, bestSrcXR);

        prevInfo = nextInfo;
        prevPL   = nextPL;
        prevPR   = nextPR;
    }

    gRawLeftOut[outCoord]  = SampleWarpedEye(foundHitL, bestDepthL, bestSrcXL, bgSrcXL, y, heightF, invW, invH, uv.y, headShiftY);
    gRawRightOut[outCoord] = SampleWarpedEye(foundHitR, bestDepthR, bestSrcXR, bgSrcXR, y, heightF, invW, invH, uv.y, headShiftY);
}

Texture2D<float4>   gInRawLeft     : register(t0);
Texture2D<float4>   gInRawRight    : register(t1);
Texture2D<float4>   gPrevLeft      : register(t3);
Texture2D<float4>   gPrevRight     : register(t4);

RWTexture2D<float4> gFinalLeftOut  : register(u0);
RWTexture2D<float4> gFinalRightOut : register(u1);

static const int kHoleNearProbes[5] = { 1, 3, 6, 10, 14 };
static const int kPatchDx[3]        = { 0, 3, 7 };

int FindStepByAlphaThreshold(
    Texture2D<float4> rawEye,
    int2 coord,
    int dir,
    int2 maxCoord,
    int coarseStart,
    int coarseEnd,
    int refineFloor,
    float minAlpha)
{
    int coarseHit = 0;
    [loop]
    for (int s = coarseStart; s <= coarseEnd; s += 4)
    {
        int2 pc = clamp(coord + int2(s * dir, 0), int2(0, 0), maxCoord);
        if (rawEye.Load(int3(pc, 0)).a >= minAlpha)
        {
            coarseHit = s;
            break;
        }
    }
    if (coarseHit == 0)
    {
        return 0;
    }

    int refined = coarseHit;
    int refineStart = max(refineFloor, coarseHit - 3);
    [loop]
    for (int s = refineStart; s <= coarseHit; ++s)
    {
        int2 pc = clamp(coord + int2(s * dir, 0), int2(0, 0), maxCoord);
        if (rawEye.Load(int3(pc, 0)).a >= minAlpha)
        {
            refined = s;
            break;
        }
    }
    return refined;
}

float3 DecontaminateEdgeFringe(
    Texture2D<float4> rawEye,
    int2 coord,
    float4 center,
    int bgDir,
    int2 maxCoord)
{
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

    int fgStep = FindStepByAlphaThreshold(
        rawEye, coord, -bgDir, maxCoord,
        distToHole + 1, distToHole + 112, distToHole + 1, 0.05f);
    if (fgStep == 0)
    {
        return center.rgb;
    }

    int holeWidth = fgStep - distToHole;
    float4 fgEdgePx = rawEye.Load(int3(clamp(coord - int2(fgStep * bgDir, 0), int2(0, 0), maxCoord), 0));
    float4 fgInner  = rawEye.Load(int3(clamp(coord - int2((fgStep + 2) * bgDir, 0), int2(0, 0), maxCoord), 0));
    float4 fgNear = (fgInner.a >= 0.05f && fgInner.a <= fgEdgePx.a + 0.04f) ? fgInner : fgEdgePx;
    float4 fgDeep = rawEye.Load(int3(clamp(coord - int2((fgStep + 5) * bgDir, 0), int2(0, 0), maxCoord), 0));

    if (holeWidth < 3 || fgNear.a < 0.05f || center.a <= fgNear.a + 0.04f)
    {
        return center.rgb;
    }

    int bgRefBase = max(16 - distToHole, 4);
    float bgDepthFloor = max(kSceneAlpha, center.a - 0.06f);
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

    float contam = ComputeAlphaContamination(center.rgb, fgNear.rgb, cleanBg);
    if (fgDeep.a >= 0.05f && fgDeep.a < center.a - 0.04f)
    {
        contam = max(contam, ComputeAlphaContamination(center.rgb, fgDeep.rgb, cleanBg));
    }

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

    if (distToHole <= 4)
    {
        float distBg = length(center.rgb - replaceBg);
        float seamFade = (5.0f - float(distToHole)) * 0.20f;
        cleanMix = max(cleanMix, seamFade * smoothstep(0.03f, 0.12f, distBg));
    }

    if (cleanMix <= 0.005f)
    {
        return center.rgb;
    }

    float effStrength = saturate(gInpaintStrength / 0.95f);
    return lerp(center.rgb, replaceBg, saturate(cleanMix * effStrength));
}

float3 FillDisocclusionHole(
    Texture2D<float4> rawEye,
    Texture2D<float4> prevEye,
    int2 coord,
    float4 center,
    int bgDir,
    int2 maxCoord)
{
    int fgEdge = FindStepByAlphaThreshold(rawEye, coord, -bgDir, maxCoord, 2, 112, 1, 0.05f);
    float4 fgNear = float4(0.0f, 0.0f, 0.0f, 0.0f);
    float4 fgDeep = float4(0.0f, 0.0f, 0.0f, 0.0f);
    float  fgAlpha = 0.05f;
    bool   hasFgEdge = false;
    if (fgEdge > 0)
    {
        fgNear = rawEye.Load(int3(clamp(coord - int2((fgEdge + 2) * bgDir, 0), int2(0, 0), maxCoord), 0));
        fgDeep = rawEye.Load(int3(clamp(coord - int2((fgEdge + 5) * bgDir, 0), int2(0, 0), maxCoord), 0));
        if (fgNear.a >= 0.05f)
        {
            fgAlpha = fgNear.a;
            hasFgEdge = true;
        }
    }

    float minValidBgAlpha = (hasFgEdge && fgAlpha >= kSceneAlpha) ? (fgAlpha + 0.03f) : kSceneAlpha;
    float maxBgAlpha = 0.0f;
    int   bgRunCount = 0;
    int   stopStep   = 112;
    [loop]
    for (int step = 4; step <= 112; step += 4)
    {
        if (step > stopStep) break;
        int2 nCoord = clamp(coord + int2(step * bgDir, 0), int2(0, 0), maxCoord);
        float a = rawEye.Load(int3(nCoord, 0)).a;
        if (a >= kSceneAlpha)
        {
            maxBgAlpha = max(maxBgAlpha, a);
            if (a >= minValidBgAlpha)
            {
                bgRunCount += 1;
                if (bgRunCount == 2)
                {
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

    if (maxBgAlpha < kSceneAlpha)
    {
        return center.rgb;
    }

    float bgFloor = max(kSceneAlpha, maxBgAlpha - 0.10f);
    bool hasFg     = (hasFgEdge && fgNear.a < bgFloor - 0.03f);
    bool hasFgDeep = (hasFgEdge && fgDeep.a >= 0.05f && fgDeep.a < bgFloor - 0.03f);

    int edgeStep = FindStepByAlphaThreshold(rawEye, coord, bgDir, maxCoord, 4, 112, 1, bgFloor);
    if (edgeStep == 0)
    {
        return center.rgb;
    }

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

    float3 inpainted = spatialFill;
    if (gHasHistory != 0u && gTemporalBlend > 0.001f)
    {
        float3 hist = prevEye.Load(int3(coord, 0)).rgb;
        float lumaDiff = abs(dot(hist - spatialFill, float3(0.299f, 0.587f, 0.114f)));
        float stability = saturate(1.0f - lumaDiff * 6.0f);
        float tWeight = gTemporalBlend * stability;
        inpainted = lerp(spatialFill, hist, tWeight);
    }

    float effStrength = saturate(gInpaintStrength / 0.95f);
    return lerp(center.rgb, inpainted, effStrength);
}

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

    int  bgDir    = (eyeSign < 0.0f) ? -1 : 1;
    int2 maxCoord = int2(gOutSize) - int2(1, 1);

    if (center.a < 0.05f)
    {
        return FillDisocclusionHole(rawEye, prevEye, coord, center, bgDir, maxCoord);
    }
    if (center.a < kSceneAlpha)
    {
        return center.rgb;
    }
    return DecontaminateEdgeFringe(rawEye, coord, center, bgDir, maxCoord);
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
        float3 L = gPrevInLeft.SampleLevel(gLinearClamp, uv, 0).rgb;
        float3 R = gPrevInRight.SampleLevel(gLinearClamp, uv, 0).rgb;
        outRgb = float3(L.r, R.g, R.b);
    }
    else if (gPreviewMode == 4u)
    {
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
        float4 rawL = gPrevInRawL.SampleLevel(gLinearClamp, uv, 0);
        float occ = (rawL.a < 0.05f) ? 1.0f : 0.0f;
        outRgb = lerp(rawL.rgb * 0.5f, float3(1.0f, 0.15f, 0.1f), occ);
    }

    gDesktopOut[dtid.xy] = float4(saturate(outRgb), 1.0f);
}

RWTexture2D<float2> gAlignDownOut : register(u0);

[numthreads(8, 8, 1)]
void CS_DownsampleAlign(uint3 dtid : SV_DispatchThreadID)
{
    const uint kAlignW = 320u;
    const uint kAlignH = 180u;
    if (dtid.x >= kAlignW || dtid.y >= kAlignH)
        return;

    float2 uv = (float2(dtid.xy) + 0.5f) / float2(float(kAlignW), float(kAlignH));
    float3 col = ClipToDisplayRange(gPrepColorTex.SampleLevel(gLinearClamp, uv, 0).rgb);
    float luma = saturate(dot(col, float3(0.299f, 0.587f, 0.114f)));

    float2 texel = float2(1.0f / float(kAlignW), 1.0f / float(kAlignH));
    float d0 = LinearizeDepth(SampleRawDepthViewportOnly(uv));
    float d1 = LinearizeDepth(SampleRawDepthViewportOnly(uv + float2(texel.x * 0.35f, 0.0f)));
    float d2 = LinearizeDepth(SampleRawDepthViewportOnly(uv - float2(texel.x * 0.35f, 0.0f)));
    float dLin = saturate((d0 * 2.0f + d1 + d2) * 0.25f);

    gAlignDownOut[dtid.xy] = float2(luma, EncodeNormalizedDisparity(dLin));
}
