#version 450

layout(set = 0, binding = 0) uniform sampler2D uInterpTex;
layout(set = 0, binding = 1) uniform sampler2D uUiTex;

layout(push_constant) uniform UiOverlayParams {
    float uiWhiteScRgb; // UI paper white in scRGB (nits / 80.0)
    uint  hasUiOverlay;
    uint  outMode;      // 0=scRGB FP16, 1=HDR10 PQ BT.2020, 2=SDR
    uint  gamma22;
} pc;

layout(location = 0) in vec2 inUv;
layout(location = 0) out vec4 outColor;

vec3 decodeDisplay(vec3 v, bool g22)
{
    vec3 a = abs(v);
    vec3 lin = g22
        ? pow(a, vec3(2.2))
        : mix(a / 12.92, pow((a + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), a));
    return sign(v) * lin;
}

vec3 encodeDisplay(vec3 v, bool g22)
{
    vec3 a = abs(v);
    vec3 enc = g22
        ? pow(a, vec3(1.0 / 2.2))
        : mix(a * 12.92, 1.055 * pow(a, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), a));
    return sign(v) * enc;
}

vec3 pqToLinear(vec3 pq)
{
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    vec3 p = pow(clamp(pq, 0.0, 1.0), vec3(1.0 / m2));
    vec3 num = max(p - c1, vec3(0.0));
    vec3 den = max(c2 - c3 * p, vec3(1e-6));
    return pow(num / den, vec3(1.0 / m1));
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

vec3 rec2020ToRec709(vec3 c)
{
    return vec3(
        dot(c, vec3( 1.6604910, -0.5876411, -0.0728499)),
        dot(c, vec3(-0.1245505,  1.1328999, -0.0083494)),
        dot(c, vec3(-0.0181508, -0.1005789,  1.1187297))
    );
}

vec3 rec709ToRec2020(vec3 c)
{
    return vec3(
        dot(c, vec3(0.6274039, 0.3292830, 0.0433131)),
        dot(c, vec3(0.0690973, 0.9195404, 0.0113623)),
        dot(c, vec3(0.0163914, 0.0880133, 0.8955953))
    );
}

void main()
{
    vec4 interp = texture(uInterpTex, inUv);
    if (pc.hasUiOverlay == 0u)
    {
        outColor = vec4(interp.rgb, 1.0);
        return;
    }

    vec4 ui = texture(uUiTex, inUv);
    float a = clamp(ui.a, 0.0, 1.0);
    if (a <= 0.0 && max(ui.r, max(ui.g, ui.b)) <= 0.0)
    {
        outColor = vec4(interp.rgb, 1.0);
        return;
    }

    if (pc.outMode == 2u)
    {
        outColor = vec4(clamp(ui.rgb + interp.rgb * (1.0 - a), 0.0, 1.0), 1.0);
        return;
    }

    bool g22 = (pc.gamma22 != 0u);
    float uiWhite = max(pc.uiWhiteScRgb, 0.25);

    vec3 sceneScRgb = (pc.outMode == 1u)
        ? rec2020ToRec709(pqToLinear(interp.rgb) * 125.0)
        : interp.rgb;

    vec3 sceneEnc = encodeDisplay(sceneScRgb / uiWhite, g22);
    vec3 blendedLin = decodeDisplay(ui.rgb + sceneEnc * (1.0 - a), g22) * uiWhite;

    if (pc.outMode == 1u)
    {
        vec3 rec2020 = max(rec709ToRec2020(blendedLin), vec3(0.0));
        outColor = vec4(linearToPq(rec2020 / 125.0), 1.0);
    }
    else
    {
        outColor = vec4(blendedLin, 1.0);
    }
}
