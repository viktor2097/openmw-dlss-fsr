#version 450

layout(set = 0, binding = 0) uniform sampler2D uSceneTex;
layout(set = 0, binding = 1) uniform sampler2D uUiTex;
layout(set = 0, binding = 2) uniform sampler2D uDepthTex;
layout(set = 0, binding = 3) uniform sampler2D uMvecTex;

layout(push_constant) uniform CompositeParams {
    float fallbackUiNits;
    float fallbackSdrNits;
    uint  flags;      // bit0=sceneIsLinearHdr, bit1=hasUiOverlay, bit2=embedUiInHudless
    uint  outMode;    // 0=scRGB FP16, 1=HDR10 PQ BT.2020, 2=SDR
    uint  debugView;  // 0=Off, 1=MV Dir, 2=MV Speed, 3=Depth, 4=UI Mask, 5=UI Only
    float scenePaperWhiteNits;
    float resX;
    float resY;
} pc;

layout(location = 0) in vec2 inUv;
layout(location = 0) out vec4 outFinalColor;
layout(location = 1) out vec4 outHudlessColor;

vec3 decodeDisplay(vec3 v, bool gamma22)
{
    vec3 a = abs(v);
    vec3 lin = gamma22
        ? pow(a, vec3(2.2))
        : mix(a / 12.92, pow((a + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), a));
    return sign(v) * lin;
}

vec3 encodeDisplay(vec3 v, bool gamma22)
{
    vec3 a = abs(v);
    vec3 enc = gamma22
        ? pow(a, vec3(1.0 / 2.2))
        : mix(a * 12.92, 1.055 * pow(a, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), a));
    return sign(v) * enc;
}

vec3 sanitizeScRgb(vec3 v)
{
    bvec3 isNan = greaterThan(floatBitsToUint(v) & uvec3(0x7FFFFFFFu), uvec3(0x7F800000u));
    return mix(clamp(v, -125.0, 125.0), vec3(0.0), isNan);
}

vec3 rec709ToRec2020(vec3 c)
{
    return vec3(
        dot(c, vec3(0.6274039, 0.3292830, 0.0433131)),
        dot(c, vec3(0.0690973, 0.9195404, 0.0113623)),
        dot(c, vec3(0.0163914, 0.0880133, 0.8955953))
    );
}

vec3 linearToPq(vec3 y)
{
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    vec3 ym1 = pow(clamp(y, 0.0, 1.0), vec3(m1));
    return pow((c1 + c2 * ym1) / (1.0 + c3 * ym1), vec3(m2));
}

vec3 sdrSoftRolloff(vec3 lin)
{
    vec3 c = max(lin, vec3(0.0));
    float peak = max(c.r, max(c.g, c.b));
    const float shoulder = 0.85;
    if (peak <= shoulder)
        return c;
    float excess = peak - shoulder;
    float compressed = shoulder + (1.0 - shoulder) * (excess / (excess + (1.0 - shoulder)));
    return c * (compressed / peak);
}

vec3 heatmapColor(float t)
{
    t = clamp(t, 0.0, 1.0);
    vec3 c0 = vec3(0.02, 0.04, 0.15);
    vec3 c1 = vec3(0.00, 0.35, 1.00);
    vec3 c2 = vec3(0.00, 0.90, 0.85);
    vec3 c3 = vec3(0.20, 0.95, 0.20);
    vec3 c4 = vec3(1.00, 0.90, 0.05);
    vec3 c5 = vec3(1.00, 0.10, 0.05);
    if (t < 0.2) return mix(c0, c1, t / 0.2);
    if (t < 0.4) return mix(c1, c2, (t - 0.2) / 0.2);
    if (t < 0.6) return mix(c2, c3, (t - 0.4) / 0.2);
    if (t < 0.8) return mix(c3, c4, (t - 0.6) / 0.2);
    return mix(c4, c5, (t - 0.8) / 0.2);
}

vec3 encodeSwapchain(vec3 lin, bool gamma22)
{
    if (pc.outMode == 1u)
    {
        vec3 rec2020 = max(rec709ToRec2020(lin), vec3(0.0));
        return linearToPq(rec2020 / 125.0);
    }
    if (pc.outMode == 2u)
        return encodeDisplay(clamp(lin, 0.0, 1.0), gamma22);
    return lin;
}

void main()
{
    vec4 rawScene = texture(uSceneTex, inUv);
    bool isHdrScene = (pc.flags & 1u) != 0u;
    bool hasUi = (pc.flags & 2u) != 0u;
    bool embedUiInHudless = (pc.flags & 4u) != 0u;

    // Pure SDR passthrough fast path (vanilla OpenMW SDR -> exact 1:1 colors)
    if (!isHdrScene && pc.outMode == 2u && pc.debugView == 0u)
    {
        vec3 sceneSdr = clamp(rawScene.rgb, 0.0, 1.0);
        vec3 finalSdr = sceneSdr;
        if (hasUi)
        {
            vec4 u = texture(uUiTex, inUv);
            finalSdr = clamp(u.rgb + sceneSdr * (1.0 - clamp(u.a, 0.0, 1.0)), 0.0, 1.0);
        }
        outFinalColor = vec4(finalSdr, 1.0);
        outHudlessColor = vec4(embedUiInHudless ? finalSdr : sceneSdr, 1.0);
        return;
    }

    vec3 scene;
    float uiWhite = pc.fallbackUiNits / 80.0;
    bool gamma22 = true;

    if (isHdrScene)
    {
        scene = sanitizeScRgb(rawScene.rgb);
        float uiNits = abs(rawScene.a);
        if (uiNits >= 10.0 && uiNits <= 2000.0)
        {
            uiWhite = uiNits / 80.0;
            gamma22 = rawScene.a >= 0.0;
        }
        if (pc.outMode == 2u)
            scene = sdrSoftRolloff(scene / (pc.scenePaperWhiteNits / 80.0));
    }
    else
    {
        scene = decodeDisplay(clamp(rawScene.rgb, 0.0, 1.0), gamma22);
        if (pc.outMode != 2u)
            scene *= pc.fallbackSdrNits / 80.0;
    }
    if (pc.outMode == 2u)
        uiWhite = 1.0;

    vec3 hudlessLin = scene;
    vec3 finalLin = scene;
    float alphaOut = 0.0;
    vec4 uiSample = vec4(0.0);

    if (hasUi)
    {
        uiSample = texture(uUiTex, inUv);
        alphaOut = clamp(uiSample.a, 0.0, 1.0);
        if (alphaOut > 0.0 || max(uiSample.r, max(uiSample.g, uiSample.b)) > 0.0)
        {
            vec3 sceneEnc = encodeDisplay(scene / uiWhite, gamma22);
            vec3 blended = uiSample.rgb + sceneEnc * (1.0 - alphaOut);
            finalLin = decodeDisplay(blended, gamma22) * uiWhite;
        }
    }

    if (pc.debugView != 0u)
    {
        float sceneLuma = clamp(dot(hudlessLin, vec3(0.2126, 0.7152, 0.0722)) / max(uiWhite, 0.1), 0.0, 1.0);
        vec3 dbgSrgb = vec3(0.0);
        bool overlayUi = true;

        if (pc.debugView == 1u)
        {
            vec2 mv = texture(uMvecTex, inUv).rg;
            bool bad = !(mv.x >= -1e5 && mv.x <= 1e5 && mv.y >= -1e5 && mv.y <= 1e5);
            if (bad)
                dbgSrgb = vec3(1.0, 0.0, 1.0);
            else
            {
                vec2 px = mv * vec2(pc.resX, pc.resY);
                vec2 v = clamp(px / 16.0, -1.0, 1.0);
                vec3 dirCol = vec3(0.05, 0.05, 0.06) + vec3(sceneLuma * 0.14);
                dirCol += max(v.x, 0.0) * vec3(1.0, 0.15, 0.05);
                dirCol += max(-v.x, 0.0) * vec3(0.05, 0.85, 1.0);
                dirCol += max(v.y, 0.0) * vec3(0.10, 1.0, 0.20);
                dirCol += max(-v.y, 0.0) * vec3(0.95, 0.10, 0.90);
                dbgSrgb = clamp(dirCol, 0.0, 1.0);
            }
        }
        else if (pc.debugView == 2u)
        {
            vec2 mv = texture(uMvecTex, inUv).rg;
            bool bad = !(mv.x >= -1e5 && mv.x <= 1e5 && mv.y >= -1e5 && mv.y <= 1e5);
            if (bad)
                dbgSrgb = vec3(1.0, 0.0, 1.0);
            else
            {
                float speedPx = length(mv * vec2(pc.resX, pc.resY));
                float t = log2(1.0 + speedPx) / log2(1.0 + 64.0);
                dbgSrgb = heatmapColor(t);
            }
        }
        else if (pc.debugView == 3u)
        {
            float d = texture(uDepthTex, inUv).r;
            if (!(d >= 0.0 && d <= 1.0))
                dbgSrgb = vec3(1.0, 0.0, 1.0);
            else if (d <= 1e-7)
                dbgSrgb = vec3(0.02, 0.12, 0.35);
            else
                dbgSrgb = vec3(pow(clamp(d, 0.0, 1.0), 0.15));
        }
        else if (pc.debugView == 4u)
        {
            dbgSrgb = mix(vec3(0.0, 0.06, 0.12) + vec3(sceneLuma * 0.12), vec3(1.0), alphaOut);
            overlayUi = false;
        }
        else if (pc.debugView == 5u)
        {
            vec3 uiEnc = clamp(uiSample.rgb, 0.0, 1.0);
            finalLin = decodeDisplay(uiEnc, gamma22) * uiWhite;
            overlayUi = false;
        }

        if (pc.debugView != 5u)
        {
            vec3 dbgLin = decodeDisplay(dbgSrgb, gamma22) * uiWhite;
            if (overlayUi && hasUi)
            {
                vec3 dbgEnc = encodeDisplay(dbgLin / uiWhite, gamma22);
                finalLin = decodeDisplay(uiSample.rgb + dbgEnc * (1.0 - alphaOut), gamma22) * uiWhite;
            }
            else
            {
                finalLin = dbgLin;
            }
        }
    }

    outFinalColor = vec4(encodeSwapchain(finalLin, gamma22), 1.0);
    outHudlessColor = vec4(encodeSwapchain(embedUiInHudless ? finalLin : hudlessLin, gamma22), 1.0);
}
