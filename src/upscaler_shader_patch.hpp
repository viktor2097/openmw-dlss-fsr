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
    // to apply sub-pixel Halton(2,3) projection jitter to all 3D scene geometry.
    // Because shadowcasting.vert, gui.vert, and fullscreen_tri.vert do NOT link lib/core/vertex.glsl,
    // shadows, UI, and post-processing are automatically excluded with zero binary patching.
    inline bool PatchCoreVertexJitter(std::string_view src, std::string& outPatched)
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

        // Replace from back to front so earlier offsets stay valid.
        auto replaceAll = [&](std::string_view needle, std::string_view repl) {
            size_t pos = 0;
            while ((pos = outPatched.find(needle, pos)) != std::string::npos)
            {
                outPatched.replace(pos, needle.size(), repl);
                pos += repl.size();
            }
        };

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
        return true;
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
    inline bool PatchSceneFragmentForUpscaler(std::string_view src, std::string& outPatched)
    {
        if (src.find("omwUpscaleMipBias") != std::string_view::npos)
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
            const bool usesOpaqueRefraction =
                (work.find("sampleOpaqueColorTex(") != std::string::npos) ||
                (work.find("sampleOpaqueDepthTex(") != std::string::npos);
            if (usesOpaqueRefraction)
            {
                if (replaceAll(
                        "sampleReflectionMap(screenCoords",
                        "sampleReflectionMap(screenCoords / ((omwUpscaleUvScale.x > 0.0) ? omwUpscaleUvScale : vec2(1.0))"))
                {
                    changedUv = true;
                }
                if (replaceAll(
                        "vec2 refractionCoords = screenCoords - refractionCoordsOffset;",
                        "vec2 refractionCoords = screenCoords - refractionCoordsOffset * ((omwUpscaleUvScale.x > 0.0) ? omwUpscaleUvScale : vec2(1.0));"))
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

        // 2. Material texture MIP LOD bias (GLSL 1.20 overloaded helper supports both 2-arg & 3-arg calls)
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
            std::string repl = "omw_tex2D_bias(";
            repl.append(samp);
            repl.push_back(',');
            if (replaceAll(needle, repl))
                changedMip = true;
        }

        if (!changedUv && !changedMip)
            return false;

        // Inject uniform declarations right after screenRes declaration
        const size_t insertPos = work.find(screenResDecl);
        if (insertPos == std::string::npos)
            return false;

        std::string inject = "\nuniform vec2 omwUpscaleUvScale;\nuniform float omwUpscaleMipBias;\n";
        if (changedMip)
        {
            inject +=
                "vec4 omw_tex2D_bias(sampler2D s, vec2 c) { return texture2D(s, c, omwUpscaleMipBias); }\n"
                "vec4 omw_tex2D_bias(sampler2D s, vec2 c, float b) { return texture2D(s, c, b + omwUpscaleMipBias); }\n";
        }
        work.insert(insertPos + screenResDecl.size(), inject);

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
}
