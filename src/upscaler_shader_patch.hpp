#pragma once

#include <string>
#include <string_view>

namespace omwup
{
    // Markers embedded in shaders/omw_dlss_fsr.omwfx
    inline constexpr std::string_view kMarkerUpMeta   = "OPENMW_UPSCALER_META_PASS";
    inline constexpr std::string_view kMarkerUpColor  = "OPENMW_UPSCALER_COLOR_PASS";
    inline constexpr std::string_view kMarkerUpDepth  = "OPENMW_UPSCALER_DEPTH_PASS";
    inline constexpr std::string_view kMarkerUpMvec   = "OPENMW_UPSCALER_MVEC_PASS";
    inline constexpr std::string_view kMarkerUpOutput = "OPENMW_UPSCALER_OUTPUT_PASS";

    // Patches OpenMW 0.51.0's linked core vertex shader (resources/shaders/lib/core/vertex.glsl)
    // to apply sub-pixel Halton(2,3) projection jitter to all 3D scene geometry, and (when
    // enableObjMv is true) emit unjittered current & previous clip-space positions for real
    // per-object rigid & zero-copy CPU-skinned motion vectors.
    // Because shadowcasting.vert, gui.vert, and fullscreen_tri.vert do NOT link lib/core/vertex.glsl,
    // shadows, UI, and post-processing are automatically excluded with zero binary patching.
    inline bool PatchCoreVertexJitter(std::string_view src, std::string& outPatched, bool enableObjMv = false)
    {
        if (src.find("omwUpscaleJitter") != std::string_view::npos)
            return false;

        constexpr std::string_view kProjDecl = "uniform mat4 projectionMatrix;";
        constexpr std::string_view kModelRet = "return projectionMatrix * modelToView(pos);";
        constexpr std::string_view kViewRet  = "return projectionMatrix * pos;";

        const size_t pDecl = src.find(kProjDecl);
        const size_t pModel = src.find(kModelRet);
        const size_t pView  = src.find(kViewRet);
        if (pDecl == std::string_view::npos ||
            pModel == std::string_view::npos ||
            pView == std::string_view::npos)
            return false;

        outPatched.assign(src);

        auto replaceAll = [&](std::string_view needle, std::string_view repl) {
            size_t pos = 0;
            while ((pos = outPatched.find(needle, pos)) != std::string::npos)
            {
                outPatched.replace(pos, needle.size(), repl);
                pos += repl.size();
            }
        };

        if (enableObjMv)
        {
            replaceAll(
                kProjDecl,
                "uniform mat4 projectionMatrix;\n"
                "uniform vec2 omwUpscaleJitter;\n"
                "uniform mat4 osg_ViewMatrix;\n"
                "uniform mat4 osg_ViewMatrixInverse;\n"
                "uniform mat4 omwPrevMvp;\n"
                "uniform float omwMvMode;\n"
                "uniform float omwMvKeepView;\n"
                "attribute vec3 omwPrevPos;\n"
                "varying vec4 omwCurClipUnj;\n"
                "varying vec4 omwPrevClipUnj;");
            replaceAll(
                kModelRet,
                "vec4 omw_jc = projectionMatrix * modelToView(pos);\n"
                "    if (omwMvKeepView > 0.5) omw_jc += osg_ViewMatrix[0] + osg_ViewMatrixInverse[0];\n"
                "    omwCurClipUnj = omw_jc;\n"
                "    if (omwMvMode > 0.5)\n"
                "    {\n"
                "        vec4 omw_pl = (omwMvMode > 1.5) ? vec4(omwPrevPos, 1.0) : pos;\n"
                "        omwPrevClipUnj = omwPrevMvp * omw_pl;\n"
                "    }\n"
                "    else\n"
                "    {\n"
                "        omwPrevClipUnj = omw_jc;\n"
                "    }\n"
                "    omw_jc.xy += omwUpscaleJitter * omw_jc.w;\n"
                "    return omw_jc;");
            replaceAll(
                kViewRet,
                "vec4 omw_jv = projectionMatrix * pos;\n"
                "    if (omwMvKeepView > 0.5) omw_jv += osg_ViewMatrix[0] + osg_ViewMatrixInverse[0];\n"
                "    omwCurClipUnj = omw_jv;\n"
                "    omwPrevClipUnj = vec4(0.0, 0.0, 0.0, -1.0);\n"
                "    omw_jv.xy += omwUpscaleJitter * omw_jv.w;\n"
                "    return omw_jv;");
        }
        else
        {
            replaceAll(
                kProjDecl,
                "uniform mat4 projectionMatrix;\nuniform vec2 omwUpscaleJitter;");
            replaceAll(
                kModelRet,
                "vec4 omw_jc = projectionMatrix * modelToView(pos);\n"
                "    omw_jc.xy += omwUpscaleJitter * omw_jc.w;\n"
                "    return omw_jc;");
            replaceAll(
                kViewRet,
                "vec4 omw_jv = projectionMatrix * pos;\n"
                "    omw_jv.xy += omwUpscaleJitter * omw_jv.w;\n"
                "    return omw_jv;");
        }
        return true;
    }

    namespace detail
    {
        // Finds the closing '}' of `void main(...) { ... }` ignoring comments.
        inline size_t FindMainClosingBrace(std::string_view src) noexcept
        {
            const size_t n = src.size();
            size_t pos = 0;
            while ((pos = src.find("main", pos)) != std::string_view::npos)
            {
                const bool leftOk = (pos == 0) || !((src[pos - 1] >= 'a' && src[pos - 1] <= 'z') ||
                                                    (src[pos - 1] >= 'A' && src[pos - 1] <= 'Z') ||
                                                    (src[pos - 1] >= '0' && src[pos - 1] <= '9') ||
                                                    src[pos - 1] == '_');
                size_t p = pos + 4;
                if (!leftOk) { pos = p; continue; }
                // Require preceding "void" token so comments mentioning "main()" are never matched
                size_t l = pos;
                while (l > 0 && (src[l - 1] == ' ' || src[l - 1] == '\t' || src[l - 1] == '\r' || src[l - 1] == '\n')) --l;
                if (l < 4 || src.substr(l - 4, 4) != "void") { pos = p; continue; }
                if (l > 4 && ((src[l - 5] >= 'a' && src[l - 5] <= 'z') || (src[l - 5] >= 'A' && src[l - 5] <= 'Z') ||
                              (src[l - 5] >= '0' && src[l - 5] <= '9') || src[l - 5] == '_')) { pos = p; continue; }
                while (p < n && (src[p] == ' ' || src[p] == '\t' || src[p] == '\r' || src[p] == '\n')) ++p;
                if (p >= n || src[p] != '(') { pos = p; continue; }
                const size_t closeParen = src.find(')', p + 1);
                if (closeParen == std::string_view::npos) return std::string_view::npos;
                p = closeParen + 1;
                while (p < n && (src[p] == ' ' || src[p] == '\t' || src[p] == '\r' || src[p] == '\n')) ++p;
                if (p >= n || src[p] != '{') { pos = p; continue; }

                int depth = 1;
                ++p;
                while (p < n && depth > 0)
                {
                    if (src[p] == '/' && p + 1 < n && src[p + 1] == '/')
                    {
                        p += 2;
                        while (p < n && src[p] != '\n') ++p;
                    }
                    else if (src[p] == '/' && p + 1 < n && src[p + 1] == '*')
                    {
                        p += 2;
                        while (p + 1 < n && !(src[p] == '*' && src[p + 1] == '/')) ++p;
                        p = (p + 1 < n) ? (p + 2) : n;
                    }
                    else
                    {
                        if (src[p] == '{') ++depth;
                        else if (src[p] == '}')
                        {
                            --depth;
                            if (depth == 0) return p;
                        }
                        ++p;
                    }
                }
                return std::string_view::npos;
            }
            return std::string_view::npos;
        }
    }

    // Patches OpenMW 0.51.0 3D scene fragment shaders (objects/terrain/groundcover/water/bs)
    // for:
    //  1. Sub-region viewport screen-UV scaling for full-texture RTTs (SkyRTT in fog.glsl,
    //     reflection/refraction RTTs in water.frag), while leaving opaqueDepthTex (which is
    //     already sub-region sized inside the full WxH depth target) untouched!
    //  2. Negative texture MIP LOD bias (uniform float omwUpscaleMipBias) on 3D material
    //     samplers (diffuseMap, normalMap, detailMap, darkMap, decalMap, emissiveMap,
    //     specularMap, glossMap, bumpMap) so textures remain sharp at sub-native scale.
    // Note: Compatible with GLSL 1.20 (no uniform initializers; zero defaults safely to 1.0/0.0).
    inline bool PatchSceneFragmentForUpscaler(std::string_view src, std::string& outPatched, bool enableObjMv = false)
    {
        if (src.find("omwUpscaleMipBias") != std::string_view::npos ||
            src.find("omwUpscaleExactMipBias") != std::string_view::npos)
            return false;

        // 0. OpenMW compatibility/depthclipped.frag (transparent-postpass depth pre-cutout):
        //    Declares no screenRes, so handle it directly using omwUpscaleExactMipBias to match
        //    alpha-tested objects.frag silhouettes identically at sub-native scale.
        //    Exclude shadowcasting.frag (which declares alphaTestShadows).
        if (src.find("varying float alphaPassthrough;") != std::string_view::npos &&
            src.find("uniform sampler2D diffuseMap;") != std::string_view::npos &&
            src.find("texture2D(diffuseMap, diffuseMapUV)") != std::string_view::npos &&
            src.find("alphaTestShadows") == std::string_view::npos)
        {
            std::string work(src);
            constexpr std::string_view kDiffDecl = "uniform sampler2D diffuseMap;";
            const size_t dp = work.find(kDiffDecl);
            if (dp == std::string::npos)
                return false;
            work.insert(dp + kDiffDecl.size(), "\nuniform float omwUpscaleExactMipBias;\n");
            size_t pos = 0;
            constexpr std::string_view kNeedle = "texture2D(diffuseMap, diffuseMapUV)";
            constexpr std::string_view kRepl   = "texture2D(diffuseMap, diffuseMapUV, omwUpscaleExactMipBias)";
            while ((pos = work.find(kNeedle, pos)) != std::string::npos)
            {
                work.replace(pos, kNeedle.size(), kRepl);
                pos += kRepl.size();
            }
            outPatched = std::move(work);
            return true;
        }

        // OpenMW 0.52.0+ compatibility/sky.frag declares "uniform vec2 screenRes;" directly
        // (required by its #include "fog.glsl") and renders sky/clouds/stars/sun/moons into both
        // SkyRTT and the main 3D scene FBO; sky geometry must remain camera-velocity-only without
        // negative MIP LOD bias or MRT-3 velocity writes.
        if (src.find("PASS_ATMOSPHERE") != std::string_view::npos)
            return false;

        // Every OpenMW 0.51.0 3D scene fragment shader declares "uniform vec2 screenRes;"
        // (or "uniform float2 screenRes;" in Enhanced PBR Lighting's water.frag).
        // Shadow, GUI, and post-processing shaders do NOT declare this.
        std::string_view screenResDecl = "uniform vec2 screenRes;";
        size_t declPos = src.find(screenResDecl);
        if (declPos == std::string_view::npos)
        {
            screenResDecl = "uniform float2 screenRes;";
            declPos = src.find(screenResDecl);
            if (declPos == std::string_view::npos)
                return false;
        }

        std::string work(src);
        bool changedUv = false;
        bool changedMip = false;

        auto replaceAll = [&](std::string_view needle, std::string_view repl) -> bool {
            bool any = false;
            size_t pos = 0;
            while ((pos = work.find(needle, pos)) != std::string::npos)
            {
                work.replace(pos, needle.size(), repl);
                pos += repl.size();
                any = true;
            }
            return any;
        };

        // 1a. Sky blending in fog.glsl (SkyRTT is a full [0,1] RTT, not sub-region)
        if (replaceAll(
                "sampleSkyColor(gl_FragCoord.xy / screenRes)",
                "sampleSkyColor(gl_FragCoord.xy / (screenRes * ((omwUpscaleUvScale.x > 0.0) ? omwUpscaleUvScale : vec2(1.0))))"))
        {
            changedUv = true;
        }

        // 1b. OpenMW 0.52.0+ Clustered Lighting (lib/core/lighting_fragment_impl.glsl):
        // cluster.comp builds the screen-space tile grid over full [0..screenRes], whereas
        // gl_FragCoord.xy is in [0..renderW, 0..renderH] during sub-native rendering.
        if (replaceAll(
                "getClusterTileIndex(screenRes,",
                "getClusterTileIndex(screenRes * ((omwUpscaleUvScale.x > 0.0) ? omwUpscaleUvScale : vec2(1.0)),"))
        {
            changedUv = true;
        }

        // 1c. Water reflection & refraction in water.frag (OpenMW 0.49-0.52+ and Enhanced PBR Lighting).
        // Match the actual water call expressions (not just "sampleReflectionMap", which fragment.h.glsl
        // declares in objects.frag / bs/nolighting.frag too, where screenCoords samples full-res opaqueDepthTex!).
        const bool isWaterFrag =
            (work.find("sampleReflectionMap(screenCoords") != std::string::npos) ||
            (work.find("sampleRefractionMap(screenCoords") != std::string::npos) ||
            (work.find("sampleRefractionDepthMap(screenCoords") != std::string::npos) ||
            (work.find("#define WATER 1") != std::string::npos);
        if (isWaterFrag)
        {
            // OpenMW 0.52.0+ unified water refraction onto opaqueColorTex / opaqueDepthTex (which are
            // already sub-region sized in [0..omwUpscaleUvScale]), while reflectionMap remains a full [0..1] RTT.
            // Match actual call sites (not the fragment.h.glsl prototype `vec4 sampleOpaqueDepthTex(vec2 uv);`
            // which is #include-expanded into 0.49-0.51 water.frag!).
            const bool usesOpaqueRefraction =
                (work.find("sampleOpaqueColorTex(refractionCoords") != std::string::npos) ||
                (work.find("sampleOpaqueDepthTex(screenCoords") != std::string::npos);
            if (usesOpaqueRefraction)
            {
                if (replaceAll(
                        "sampleReflectionMap(screenCoords",
                        "sampleReflectionMap(screenCoords / ((omwUpscaleUvScale.x > 0.0) ? omwUpscaleUvScale : vec2(1.0))"))
                {
                    changedUv = true;
                }
                if (replaceAll(
                        "refractionCoordsOffset = reflectionCoordsOffset;",
                        "refractionCoordsOffset = reflectionCoordsOffset * ((omwUpscaleUvScale.x > 0.0) ? omwUpscaleUvScale : vec2(1.0));"))
                {
                    changedUv = true;
                }
                if (replaceAll(
                        "sampleOpaqueDepthTex(screenCoords - refractionCoordsOffset)",
                        "sampleOpaqueDepthTex(clamp(screenCoords - refractionCoordsOffset, vec2(0.0), ((omwUpscaleUvScale.x > 0.0) ? omwUpscaleUvScale : vec2(1.0)) - vec2(1.5) / screenRes))"))
                {
                    changedUv = true;
                }
                if (replaceAll(
                        "vec2 refractionCoords = screenCoords - refractionCoordsOffset;",
                        "vec2 refractionCoords = clamp(screenCoords - refractionCoordsOffset, vec2(0.0), ((omwUpscaleUvScale.x > 0.0) ? omwUpscaleUvScale : vec2(1.0)) - vec2(1.5) / screenRes);"))
                {
                    changedUv = true;
                }
            }
            else
            {
                if (replaceAll(
                        "vec2 screenCoords = gl_FragCoord.xy / screenRes;",
                        "vec2 screenCoords = gl_FragCoord.xy / (screenRes * ((omwUpscaleUvScale.x > 0.0) ? omwUpscaleUvScale : vec2(1.0)));"))
                {
                    changedUv = true;
                }
                if (replaceAll(
                        "float2 screenCoords = gl_FragCoord.xy / screenRes;",
                        "float2 screenCoords = gl_FragCoord.xy / (screenRes * ((omwUpscaleUvScale.x > 0.0) ? omwUpscaleUvScale : vec2(1.0)));"))
                {
                    changedUv = true;
                }
            }
        }

        // 1d. DISTORTION pass in objects.frag / bs/default.frag:
        // FBO_Distortion is fractional-res (not viewport-scaled), but opaqueDepthTex only has
        // valid depth inside [0..omwUpscaleSceneUvScale]. OpenMW expands @distorionRTRatio to a
        // float literal (e.g. 0.500000) before glShaderSource; scan to the matching ')' safely.
        {
            constexpr std::string_view kDistPrefix = "sampleOpaqueDepthTex(screenCoords / ";
            size_t dPos = 0;
            while ((dPos = work.find(kDistPrefix, dPos)) != std::string::npos)
            {
                const size_t argStart = dPos + 21; // after "sampleOpaqueDepthTex("
                int depth = 0;
                size_t closeP = std::string::npos;
                for (size_t k = argStart; k < work.size(); ++k)
                {
                    if (work[k] == '(') ++depth;
                    else if (work[k] == ')')
                    {
                        if (depth == 0) { closeP = k; break; }
                        --depth;
                    }
                }
                if (closeP == std::string::npos) break;
                const std::string inner = work.substr(argStart, closeP - argStart);
                const std::string repl = "(" + inner + ") * ((omwUpscaleSceneUvScale.x > 0.0) ? omwUpscaleSceneUvScale : vec2(1.0))";
                work.replace(argStart, closeP - argStart, repl);
                dPos = argStart + repl.size();
                changedUv = true;
            }
        }
        if (replaceAll(
                "applyDistortion(gl_FragData[0], distortionStrength, gl_FragCoord.z, sampleOpaqueDepthTex(screenCoords).x)",
                "applyDistortion(gl_FragData[0], distortionStrength, gl_FragCoord.z, sampleOpaqueDepthTex(screenCoords * ((omwUpscaleSceneUvScale.x > 0.0) ? omwUpscaleSceneUvScale : vec2(1.0))).x)"))
        {
            changedUv = true;
        }
        if (replaceAll(
                "applyDistortion(gl_FragData[0], distortionStrength, gl_FragCoord.z, texture2D(opaqueDepthTex, screenCoords).x)",
                "applyDistortion(gl_FragData[0], distortionStrength, gl_FragCoord.z, texture2D(opaqueDepthTex, screenCoords * ((omwUpscaleSceneUvScale.x > 0.0) ? omwUpscaleSceneUvScale : vec2(1.0))).x)"))
        {
            changedUv = true;
        }

        // 2. Material texture MIP LOD bias (GLSL 1.20 overloaded helpers for 2-arg & 3-arg calls).
        //    - normalMap & groundcover diffuseMap use exact log2(scale) (omwUpscaleExactMipBias)
        //      to avoid micro-specular and alpha-cutout Nyquist shimmer.
        //    - Alpha-tested objects/bs diffuseMap (alphaRef > 0.01) uses omwUpscaleExactMipBias,
        //      while opaque diffuseMap keeps full omwUpscaleMipBias (log2(scale) + extraOffset).
        const bool hasAlphaRef   = (work.find("uniform float alphaRef;") != std::string::npos);
        const bool isGroundcover = (work.find("#define GROUNDCOVER") != std::string::npos);
        bool usedDiffuseAlphaHelper = false;
        bool usedExactMipHelper = false;

        static constexpr std::string_view kMaterialSamplers[] = {
            "diffuseMap",
            "normalMap",
            "detailMap",
            "darkMap",
            "decalMap",
            "emissiveMap",
            "specularMap",
            "glossMap",
            "bumpMap",
        };

        for (std::string_view samp : kMaterialSamplers)
        {
            // Skip MIP LOD bias on water.frag's animated wave normalMap to avoid distant water shimmer
            if (isWaterFrag && samp == "normalMap")
                continue;
            std::string needle = "texture2D(";
            needle.append(samp);
            needle.push_back(',');

            std::string repl;
            if (samp == "normalMap" || (isGroundcover && samp == "diffuseMap"))
            {
                repl = "omw_tex2D_exact_bias(";
                repl.append(samp);
                repl.push_back(',');
                if (replaceAll(needle, repl))
                {
                    changedMip = true;
                    usedExactMipHelper = true;
                }
            }
            else if (samp == "diffuseMap" && hasAlphaRef && !isGroundcover)
            {
                repl = "omw_tex2D_diffuse_bias(";
                repl.append(samp);
                repl.push_back(',');
                if (replaceAll(needle, repl))
                {
                    changedMip = true;
                    usedDiffuseAlphaHelper = true;
                }
            }
            else
            {
                repl = "omw_tex2D_bias(";
                repl.append(samp);
                repl.push_back(',');
                if (replaceAll(needle, repl))
                    changedMip = true;
            }
        }

        // 2b. Synchronize lib/material/alpha.glsl::mipmapLevel() with the actual biased MIP sampled
        //     by diffuseMap so coveragePreservingAlphaScale never bloats foliage alpha at sub-native res.
        {
            constexpr std::string_view kMipRet = "return max(0.0, 0.5 * log2(maxDUVSquared));";
            const size_t mipPos = work.find(kMipRet);
            const size_t alphaDeclPos = work.find("uniform float alphaRef;");
            const bool alphaBeforeMip = (alphaDeclPos != std::string::npos && mipPos != std::string::npos && alphaDeclPos < mipPos);
            const std::string_view mipRepl =
                isGroundcover
                    ? "return max(0.0, 0.5 * log2(maxDUVSquared) + omwUpscaleExactMipBias);"
                    : (alphaBeforeMip
                           ? "return max(0.0, 0.5 * log2(maxDUVSquared) + ((alphaRef > 0.01) ? omwUpscaleExactMipBias : omwUpscaleMipBias));"
                           : "return max(0.0, 0.5 * log2(maxDUVSquared) + omwUpscaleMipBias);");
            if (replaceAll(kMipRet, mipRepl))
                changedMip = true;
        }

        const bool wantObjMv =
            enableObjMv &&
            work.find("gl_FragData[0]") != std::string::npos &&
            work.find("gl_FragColor") == std::string::npos &&
            work.find("omwCurClipUnj") == std::string::npos &&
            detail::FindMainClosingBrace(work) != std::string_view::npos;

        if (!changedUv && !changedMip && !wantObjMv)
            return false;

        // Inject uniform declarations right after the EARLIER of screenRes and alphaRef so both
        // orderings (screenRes-first or modded alphaRef-first) compile with zero undeclared identifiers.
        constexpr std::string_view kAlphaRefDecl = "uniform float alphaRef;";
        const size_t screenPos = work.find(screenResDecl);
        if (screenPos == std::string::npos)
            return false;
        const size_t alphaPos0 = work.find(kAlphaRefDecl);
        const size_t baseInsertPos =
            (alphaPos0 != std::string::npos && alphaPos0 < screenPos)
                ? (alphaPos0 + kAlphaRefDecl.size())
                : (screenPos + screenResDecl.size());

        std::string inject =
            "\nuniform vec2 omwUpscaleUvScale;\n"
            "uniform vec2 omwUpscaleSceneUvScale;\n"
            "uniform float omwUpscaleMipBias;\n"
            "uniform float omwUpscaleExactMipBias;\n";
        if (wantObjMv)
        {
            inject +=
                "uniform float omwMvMode;\n"
                "varying vec4 omwCurClipUnj;\n"
                "varying vec4 omwPrevClipUnj;\n";
        }
        if (changedMip)
        {
            inject +=
                "vec4 omw_tex2D_bias(sampler2D s, vec2 c) { return texture2D(s, c, omwUpscaleMipBias); }\n"
                "vec4 omw_tex2D_bias(sampler2D s, vec2 c, float b) { return texture2D(s, c, b + omwUpscaleMipBias); }\n";
            if (usedExactMipHelper)
            {
                inject +=
                    "vec4 omw_tex2D_exact_bias(sampler2D s, vec2 c) { return texture2D(s, c, omwUpscaleExactMipBias); }\n"
                    "vec4 omw_tex2D_exact_bias(sampler2D s, vec2 c, float b) { return texture2D(s, c, b + omwUpscaleExactMipBias); }\n";
            }
        }
        work.insert(baseInsertPos, inject);

        if (usedDiffuseAlphaHelper)
        {
            // Insert omw_tex2D_diffuse_bias after the LATER of screenRes, alphaRef, and our uniform block.
            constexpr std::string_view kExactDecl = "uniform float omwUpscaleExactMipBias;";
            const size_t sp1 = work.find(screenResDecl);
            const size_t ap1 = work.find(kAlphaRefDecl);
            const size_t ep1 = work.find(kExactDecl);
            if (ap1 != std::string::npos && sp1 != std::string::npos)
            {
                size_t insertHelperAt = std::max(ap1 + kAlphaRefDecl.size(), sp1 + screenResDecl.size());
                if (ep1 != std::string::npos)
                    insertHelperAt = std::max(insertHelperAt, ep1 + kExactDecl.size());
                work.insert(insertHelperAt,
                    "\nvec4 omw_tex2D_diffuse_bias(sampler2D s, vec2 c) { return texture2D(s, c, (alphaRef > 0.01) ? omwUpscaleExactMipBias : omwUpscaleMipBias); }\n"
                    "vec4 omw_tex2D_diffuse_bias(sampler2D s, vec2 c, float b) { return texture2D(s, c, b + ((alphaRef > 0.01) ? omwUpscaleExactMipBias : omwUpscaleMipBias)); }\n");
            }
        }

        if (wantObjMv)
        {
            const size_t closeBrace = detail::FindMainClosingBrace(work);
            if (closeBrace != std::string_view::npos)
            {
                work.insert(closeBrace,
                    "\n    if (omwMvMode > 0.5 && omwPrevClipUnj.w > 0.0 && omwCurClipUnj.w > 0.0)\n"
                    "    {\n"
                    "        vec2 omw_mvg = (omwPrevClipUnj.xy / omwPrevClipUnj.w - omwCurClipUnj.xy / omwCurClipUnj.w) * 0.5;\n"
                    "        gl_FragData[2] = vec4(omw_mvg.x, -omw_mvg.y, 0.0, 1.0);\n"
                    "    }\n"
                    "    else\n"
                    "    {\n"
                    "        gl_FragData[2] = vec4(65000.0, 0.0, 0.0, 0.0);\n"
                    "    }\n");
            }
        }

        outPatched = std::move(work);
        return true;
    }

    // Patches OpenMW's eye-adaptation luminance pass (compatibility/luminance/luminance.frag),
    // which runs BEFORE user post-processing, so shaders like Rafael's tonemap.omwfx meter only
    // the active [0..renderW, 0..renderH] subrect instead of unused black pixels.
    inline bool PatchLuminanceFragmentForUpscaler(std::string_view src, std::string& outPatched)
    {
        if (src.find("omwUpscaleUvScale") != std::string_view::npos)
            return false;

        constexpr std::string_view kSceneTexDecl = "uniform sampler2D sceneTex;";
        constexpr std::string_view kSampleExpr   = "texture2D(sceneTex, uv)";
        if (src.find(kSceneTexDecl) == std::string_view::npos ||
            src.find(kSampleExpr) == std::string_view::npos ||
            src.find("invLogLumRange") == std::string_view::npos)
            return false;

        outPatched.assign(src);
        const size_t declPos = outPatched.find(kSceneTexDecl);
        outPatched.insert(declPos + kSceneTexDecl.size(), "\nuniform vec2 omwUpscaleUvScale;");

        size_t pos = 0;
        const std::string_view repl =
            "texture2D(sceneTex, uv * ((omwUpscaleUvScale.x > 0.0) ? omwUpscaleUvScale : vec2(1.0)))";
        while ((pos = outPatched.find(kSampleExpr, pos)) != std::string::npos)
        {
            outPatched.replace(pos, kSampleExpr.size(), repl);
            pos += repl.size();
        }
        return true;
    }

    namespace detail
    {
        inline bool IsIdentChar(char ch) noexcept
        {
            return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                   (ch >= '0' && ch <= '9') || ch == '_';
        }

        // Advances past whitespace and GLSL comments (// and /* */).
        inline size_t SkipWsAndComments(std::string_view s, size_t i) noexcept
        {
            const size_t n = s.size();
            while (i < n)
            {
                const char ch = s[i];
                if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n')
                {
                    ++i;
                }
                else if (ch == '/' && i + 1 < n && s[i + 1] == '/')
                {
                    i += 2;
                    while (i < n && s[i] != '\n') ++i;
                }
                else if (ch == '/' && i + 1 < n && s[i + 1] == '*')
                {
                    i += 2;
                    while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) ++i;
                    i = (i + 1 < n) ? (i + 2) : n;
                }
                else
                {
                    break;
                }
            }
            return i;
        }
    }

    // Comment-aware, whitespace-tolerant, nesting-safe rewriter that wraps the UV (2nd) argument of
    // built-in screen-buffer sampler calls (omw_Texture2D, texture2D, texture, textureLod,
    // textureOffset, textureGrad, texture2DLod, textureGather) in omw_preup_uv(...).
    inline bool WrapAllBuiltInSamplerCalls(std::string& work)
    {
        static constexpr std::string_view kCallFuncs[] = {
            "omw_Texture2D",
            "texture2D",
            "texture2DLod",
            "textureLod",
            "textureOffset",
            "textureGrad",
            "textureGather",
            "texture",
        };
        // Note: omw_SamplerDistortion is intentionally omitted because FBO_Distortion is
        // fractional-res and renders full [0..1] (never viewport-scaled).
        static constexpr std::string_view kBuiltInSamplers[] = {
            "omw_SamplerLastShader",
            "omw_SamplerLastPass",
            "omw_SamplerDepth",
            "omw_SamplerNormals",
        };

        bool changed = false;
        size_t i = 0;
        while (i < work.size())
        {
            // Skip line & block comments so commented-out calls never get patched or break parsing
            if (work[i] == '/' && i + 1 < work.size() && (work[i + 1] == '/' || work[i + 1] == '*'))
            {
                i = detail::SkipWsAndComments(work, i);
                continue;
            }
            if (!detail::IsIdentChar(work[i]) || (i > 0 && detail::IsIdentChar(work[i - 1])))
            {
                ++i;
                continue;
            }

            const size_t idStart = i;
            size_t idEnd = i;
            while (idEnd < work.size() && detail::IsIdentChar(work[idEnd])) ++idEnd;
            const std::string_view ident(work.data() + idStart, idEnd - idStart);

            bool matchedFunc = false;
            for (std::string_view fn : kCallFuncs)
            {
                if (ident == fn) { matchedFunc = true; break; }
            }
            if (!matchedFunc) { i = idEnd; continue; }

            size_t p = detail::SkipWsAndComments(work, idEnd);
            if (p >= work.size() || work[p] != '(') { i = idEnd; continue; }
            p = detail::SkipWsAndComments(work, p + 1);

            const size_t sampStart = p;
            while (p < work.size() && detail::IsIdentChar(work[p])) ++p;
            const std::string_view samp(work.data() + sampStart, p - sampStart);

            bool matchedSamp = false;
            for (std::string_view bs : kBuiltInSamplers)
            {
                if (samp == bs) { matchedSamp = true; break; }
            }
            if (!matchedSamp) { i = idEnd; continue; }

            p = detail::SkipWsAndComments(work, p);
            if (p >= work.size() || work[p] != ',') { i = idEnd; continue; }
            const size_t argStart = detail::SkipWsAndComments(work, p + 1);
            if (argStart >= work.size()) { i = idEnd; continue; }

            if (work.compare(argStart, 13, "omw_preup_uv(") == 0)
            {
                i = argStart + 13;
                continue;
            }

            // Scan UV argument expression to matching ',' or ')' at paren depth 0, skipping comments
            int depth = 0;
            size_t cur = argStart;
            size_t argEnd = argStart;
            while (cur < work.size())
            {
                if (work[cur] == '/' && cur + 1 < work.size() && (work[cur + 1] == '/' || work[cur + 1] == '*'))
                {
                    cur = detail::SkipWsAndComments(work, cur);
                    continue;
                }
                const char ch = work[cur];
                if (ch == '(') { ++depth; ++cur; }
                else if (ch == ')')
                {
                    if (depth == 0) { argEnd = cur; break; }
                    --depth;
                    ++cur;
                }
                else if (ch == ',' && depth == 0)
                {
                    argEnd = cur;
                    break;
                }
                else
                {
                    ++cur;
                }
            }
            if (cur >= work.size() || argEnd <= argStart)
            {
                i = idEnd;
                continue;
            }
            // Trim trailing whitespace before ')' / ','
            while (argEnd > argStart &&
                   (work[argEnd - 1] == ' ' || work[argEnd - 1] == '\t' ||
                    work[argEnd - 1] == '\r' || work[argEnd - 1] == '\n'))
            {
                --argEnd;
            }

            std::string wrapped = "omw_preup_uv(" + work.substr(argStart, argEnd - argStart) + ")";
            work.replace(argStart, argEnd - argStart, wrapped);
            changed = true;
            // Advance just past "omw_preup_uv(" so nested same-sampler calls inside the argument are also wrapped
            i = argStart + 13;
        }
        return changed;
    }

    // Patches third-party OpenMW .omwfx post-processing shaders (e.g. VAIO, HBAO, godrays,
    // wetworld, DIVE) so they can run BEFORE omw_dlss_fsr in sub-native jittered render space.
    // When running before omw_dlss_fsr, omwPreUpUvScale = renderRes / displayRes remaps all
    // built-in screen-buffer samplers (LastShader, LastPass, Depth, Normals, Distortion) to the
    // active [0..renderW, 0..renderH] sub-rect while keeping internal render_targets in [0..1].
    // When running after omw_dlss_fsr (or when upscaler is Off), omwPreUpUvScale = (1, 1) -> no-op.
    inline bool PatchPreUpscalerPostShader(std::string_view src, std::string& outPatched)
    {
        if (src.find("omwPreUpUvScale") != std::string_view::npos)
            return false;
        // Skip our own upscaler passes and all passes of stock true_hdr.omwfx
        if (src.find("OPENMW_UPSCALER_") != std::string_view::npos ||
            src.find("OPENMW_TRUE_HDR_OUTPUT_PASS") != std::string_view::npos ||
            (src.find("srgb_to_linear_extended") != std::string_view::npos &&
             src.find("uPaperWhiteNits") != std::string_view::npos))
            return false;

        constexpr std::string_view kAnchor = "vec4 omw_GetLastShader(vec2 uv)";
        const size_t anchorPos = src.find(kAnchor);
        if (anchorPos == std::string_view::npos)
            return false;

        std::string work(src);
        if (!WrapAllBuiltInSamplerCalls(work))
            return false;

        // Insert helper right before the earliest built-in wrapper function
        size_t insertPos = work.find("float omw_GetDepth(vec2 uv)");
        if (insertPos == std::string::npos)
            insertPos = work.find(kAnchor);
        if (insertPos == std::string::npos)
            return false;

        const std::string helper =
            "uniform vec2 omwPreUpUvScale;\n"
            "uniform vec2 omwPreUpJitterNdc;\n"
            "vec2 omw_preup_uv(vec2 uv)\n"
            "{\n"
            "    vec2 s = (omwPreUpUvScale.x > 0.0 && omwPreUpUvScale.y > 0.0) ? omwPreUpUvScale : vec2(1.0);\n"
            "    if (s.x >= 0.9999 && s.y >= 0.9999) return uv;\n"
            "    vec2 pad = 0.5 * omw.rcpResolution;\n"
            "    return clamp(uv * s, pad, s - pad);\n"
            "}\n";
        work.insert(insertPos, helper);

        // Unjitter OpenMW's built-in omw_GetWorldPosFromUV and Rafael-pack ReconstructViewPos
        // helpers so world/view-position reconstruction matches the Halton-jittered depth buffer
        // (prevents water/SSR height tests in wetworld_leapo & stock wetworld from flickering).
        auto replaceAll = [&](std::string_view needle, std::string_view repl) {
            size_t pos = 0;
            while ((pos = work.find(needle, pos)) != std::string::npos)
            {
                work.replace(pos, needle.size(), repl);
                pos += repl.size();
            }
        };
        replaceAll(
            "vec4 clip_space = vec4(uv * 2.0 - 1.0, flippedDepth, 1.0);",
            "vec4 clip_space = vec4((uv * 2.0 - 1.0) - omwPreUpJitterNdc, flippedDepth, 1.0);");
        replaceAll(
            "(uv * 2.0f - 1.0f) * depth * tanHalfFov",
            "((uv * 2.0f - 1.0f) - omwPreUpJitterNdc) * depth * tanHalfFov");
        replaceAll(
            "(tex * 2.0f - 1.0f) * depth * tanHalfFov",
            "((tex * 2.0f - 1.0f) - omwPreUpJitterNdc) * depth * tanHalfFov");
        replaceAll(
            "(uv * 2.0 - 1.0) * depth * tanHalfFov",
            "((uv * 2.0 - 1.0) - omwPreUpJitterNdc) * depth * tanHalfFov");

        outPatched = std::move(work);
        return true;
    }
}
