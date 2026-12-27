#pragma once
// Shared Per-Object & CPU-Skinned Motion Vector Tracker for OpenMW 0.51.0+
// Platform-agnostic C++20 header shared between Windows Standalone (gl_standalone_proxy.cpp)
// and Linux LD_PRELOAD (linux/src/gl_preload.cpp).
//
// Design (verified on live OpenMW 0.51.0):
//  - Double-precision affine 3x4 GL_MODELVIEW matrix stack (zero glGet on hot path).
//  - OSG auto-uploaded osg_ViewMatrix / osg_ViewMatrixInverse / projectionMatrix capture.
//  - O(1) zero-sort, zero-hash, generation-stamped flat bucket arenas preserving submission
//    order so static architecture matches on iteration #1 with zero std::sqrt() calls.
//  - Zero-copy CPU-skinned RigGeometry motion vectors: OpenMW double-buffers RigGeometry VBOs
//    (gap=2), leaving frame N-1's local-space vec3 positions untouched in GPU VRAM during frame N;
//    we bind the partner VBO directly to attribute `omwPrevPos` via O(1) direct-indexed tables.
//  - Single-buffered fallback via GPU glCopyBufferSubData into a shadow VBO if a mod/config
//    updates the same VBO on consecutive frames (gap=1).
//  - MainScene MRT-3 attachment (GL_COLOR_ATTACHMENT2, GL_RG16F) with cached per-buffer blend
//    disable, scissor-scoped sentinel clear (~65000.0 in FP16), and MSAA resolve support.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

#if defined(_WIN32) && defined(APIENTRY)
#define OMWMV_APIENTRY APIENTRY
#else
#define OMWMV_APIENTRY
#endif

namespace omwmv
{
    // GL constants (prefixed to avoid collisions with system GL headers)
    inline constexpr GLenum kGlArrayBuffer             = 0x8892;
    inline constexpr GLenum kGlElementArrayBuffer      = 0x8893;
    inline constexpr GLenum kGlCopyReadBuffer          = 0x8F36;
    inline constexpr GLenum kGlCopyWriteBuffer         = 0x8F37;
    inline constexpr GLenum kGlCopyReadBufferBinding   = 0x8F36;
    inline constexpr GLenum kGlCopyWriteBufferBinding  = 0x8F37;
    inline constexpr GLenum kGlDynamicCopy             = 0x88EA;
    inline constexpr GLenum kGlColorAttachment0        = 0x8CE0;
    inline constexpr GLenum kGlColorAttachment1        = 0x8CE1;
    inline constexpr GLenum kGlColorAttachment2        = 0x8CE2;
    inline constexpr GLenum kGlRg                      = 0x8227;
    inline constexpr GLenum kGlRg16f                   = 0x822F;
    inline constexpr GLenum kGlHalfFloat               = 0x140B;
    inline constexpr GLenum kGlColor                   = 0x1800;
    inline constexpr GLenum kGlBlend                   = 0x0BE2;
    inline constexpr GLenum kGlScissorTest             = 0x0C11;
    inline constexpr GLenum kGlModelview               = 0x1700;
    inline constexpr GLenum kGlClampToEdge             = 0x812F;
    inline constexpr GLenum kGlTextureWrapS            = 0x2802;
    inline constexpr GLenum kGlTextureWrapT            = 0x2803;
    inline constexpr GLenum kGlDrawBuffer0             = 0x8825;
    inline constexpr GLenum kGlDrawBuffer1             = 0x8826;
    inline constexpr GLenum kGlDrawBuffer2             = 0x8827;

    // Sentinel written into GL_COLOR_ATTACHMENT2 (RG16F) for static/untracked pixels.
    // Must stay below FP16 max (65504) and far above any valid UV motion vector ([-2..+2]).
    inline constexpr float kSentinelMv = 65000.0f;

    struct Mat4d
    {
        double m[16]{};

        static Mat4d Identity() noexcept
        {
            Mat4d r{};
            r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.0;
            return r;
        }

        static Mat4d FromFloats(const float* f) noexcept
        {
            Mat4d r{};
            for (int i = 0; i < 16; ++i) r.m[i] = static_cast<double>(f[i]);
            return r;
        }
    };

    // Column-major 3x4 double-precision affine matrix (implicit bottom row [0, 0, 0, 1]).
    // Layout: col c (0..3), row r (0..2) -> m[c * 3 + r]; translation is m[9..11].
    struct Mat3x4d
    {
        double m[12]{};

        static Mat3x4d Identity() noexcept
        {
            Mat3x4d r{};
            r.m[0] = r.m[4] = r.m[8] = 1.0;
            return r;
        }

        static Mat3x4d FromFloats4x4(const float* f) noexcept
        {
            Mat3x4d r{};
            r.m[0]  = f[0];  r.m[1]  = f[1];  r.m[2]  = f[2];
            r.m[3]  = f[4];  r.m[4]  = f[5];  r.m[5]  = f[6];
            r.m[6]  = f[8];  r.m[7]  = f[9];  r.m[8]  = f[10];
            r.m[9]  = f[12]; r.m[10] = f[13]; r.m[11] = f[14];
            return r;
        }

        static Mat3x4d FromDoubles4x4(const double* d) noexcept
        {
            Mat3x4d r{};
            r.m[0]  = d[0];  r.m[1]  = d[1];  r.m[2]  = d[2];
            r.m[3]  = d[4];  r.m[4]  = d[5];  r.m[5]  = d[6];
            r.m[6]  = d[8];  r.m[7]  = d[9];  r.m[8]  = d[10];
            r.m[9]  = d[12]; r.m[10] = d[13]; r.m[11] = d[14];
            return r;
        }
    };

    inline Mat3x4d MulAffine(const Mat3x4d& a, const Mat3x4d& b) noexcept
    {
        Mat3x4d r{};
        for (int col = 0; col < 3; ++col)
        {
            const double b0 = b.m[col * 3 + 0];
            const double b1 = b.m[col * 3 + 1];
            const double b2 = b.m[col * 3 + 2];
            r.m[col * 3 + 0] = a.m[0] * b0 + a.m[3] * b1 + a.m[6] * b2;
            r.m[col * 3 + 1] = a.m[1] * b0 + a.m[4] * b1 + a.m[7] * b2;
            r.m[col * 3 + 2] = a.m[2] * b0 + a.m[5] * b1 + a.m[8] * b2;
        }
        const double t0 = b.m[9], t1 = b.m[10], t2 = b.m[11];
        r.m[9]  = a.m[0] * t0 + a.m[3] * t1 + a.m[6] * t2 + a.m[9];
        r.m[10] = a.m[1] * t0 + a.m[4] * t1 + a.m[7] * t2 + a.m[10];
        r.m[11] = a.m[2] * t0 + a.m[5] * t1 + a.m[8] * t2 + a.m[11];
        return r;
    }

    inline Mat4d MulProjAffine(const Mat4d& proj, const Mat3x4d& af) noexcept
    {
        Mat4d r{};
        for (int col = 0; col < 3; ++col)
        {
            const double b0 = af.m[col * 3 + 0];
            const double b1 = af.m[col * 3 + 1];
            const double b2 = af.m[col * 3 + 2];
            for (int row = 0; row < 4; ++row)
                r.m[col * 4 + row] = proj.m[0 + row] * b0 + proj.m[4 + row] * b1 + proj.m[8 + row] * b2;
        }
        const double t0 = af.m[9], t1 = af.m[10], t2 = af.m[11];
        for (int row = 0; row < 4; ++row)
            r.m[12 + row] = proj.m[0 + row] * t0 + proj.m[4 + row] * t1 + proj.m[8 + row] * t2 + proj.m[12 + row];
        return r;
    }

    inline void MulProjAffineToFloats(const Mat4d& vp, const Mat3x4d& model, float* out) noexcept
    {
        for (int col = 0; col < 3; ++col)
        {
            const double b0 = model.m[col * 3 + 0];
            const double b1 = model.m[col * 3 + 1];
            const double b2 = model.m[col * 3 + 2];
            for (int row = 0; row < 4; ++row)
                out[col * 4 + row] = static_cast<float>(vp.m[0 + row] * b0 + vp.m[4 + row] * b1 + vp.m[8 + row] * b2);
        }
        const double t0 = model.m[9], t1 = model.m[10], t2 = model.m[11];
        for (int row = 0; row < 4; ++row)
            out[12 + row] = static_cast<float>(vp.m[0 + row] * t0 + vp.m[4 + row] * t1 + vp.m[8 + row] * t2 + vp.m[12 + row]);
    }

    // Exact inverse for a rigid-body (orthonormal 3x3 + translation) camera view matrix.
    inline Mat3x4d InvertRigid(const Mat3x4d& v) noexcept
    {
        Mat3x4d inv{};
        inv.m[0] = v.m[0]; inv.m[1] = v.m[3]; inv.m[2] = v.m[6];
        inv.m[3] = v.m[1]; inv.m[4] = v.m[4]; inv.m[5] = v.m[7];
        inv.m[6] = v.m[2]; inv.m[7] = v.m[5]; inv.m[8] = v.m[8];
        const double tx = v.m[9], ty = v.m[10], tz = v.m[11];
        inv.m[9]  = -(inv.m[0] * tx + inv.m[3] * ty + inv.m[6] * tz);
        inv.m[10] = -(inv.m[1] * tx + inv.m[4] * ty + inv.m[7] * tz);
        inv.m[11] = -(inv.m[2] * tx + inv.m[5] * ty + inv.m[8] * tz);
        return inv;
    }

    inline double PosDistSq(const Mat3x4d& a, const Mat3x4d& b) noexcept
    {
        const double dx = a.m[9]  - b.m[9];
        const double dy = a.m[10] - b.m[10];
        const double dz = a.m[11] - b.m[11];
        return dx * dx + dy * dy + dz * dz;
    }

    inline double RotDiffSq(const Mat3x4d& a, const Mat3x4d& b) noexcept
    {
        double s = 0.0;
        for (int i = 0; i < 9; ++i)
        {
            const double d = a.m[i] - b.m[i];
            s += d * d;
        }
        return s;
    }

    struct DrawKey
    {
        uint32_t kind = 0; // 0 = static VBO, 1 = display list, 2 = dynamic RigGeometry VBO
        GLuint idA = 0;    // listId (kind=1), vbo (kind=0), ebo (kind=2)
        GLuint idB = 0;    // 0 (kind=1), ebo (kind=0), mode (kind=2)
        uint32_t count = 0;
        uint32_t extra = 0; // totalSize for dynamic VBO, vpOffset^idxOff for static VBO

        bool operator==(const DrawKey& o) const noexcept
        {
            return kind == o.kind && idA == o.idA && idB == o.idB &&
                   count == o.count && extra == o.extra;
        }
    };

    struct DrawKeyHash
    {
        size_t operator()(const DrawKey& k) const noexcept
        {
            uint64_t h = 14695981039346656037ull;
            auto mix = [&](uint64_t v) { h ^= v; h *= 1099511628211ull; };
            mix(k.kind); mix(k.idA); mix(k.idB); mix(k.count); mix(k.extra);
            return static_cast<size_t>(h);
        }
    };

    struct TrackedDraw
    {
        DrawKey key{};
        GLuint actualVbo = 0;
        Mat3x4d model{};
        int32_t nextInBucket = -1;
        uint8_t used = 0;
    };

    struct BucketSlot
    {
        uint32_t gen = 0;
        int32_t head = -1;
        int32_t tail = -1;
    };

    struct VboDrawSlot
    {
        uint32_t gen = 0;
        uint32_t drawIdx = 0;
    };

    struct DynBufferInfo
    {
        bool active = false;
        size_t totalSize = 0;
        size_t posSliceSize = 0;
        uint64_t updatesCount = 0;
        uint64_t lastUpdateFrame = 0;
        uint64_t lastDrawnFrame = 0;
        GLuint partnerVbo = 0;
        // Single-buffered fallback shadow VBO (unused on OpenMW 0.51.0's double-buffered rigs!)
        GLuint shadowVbo = 0;
        size_t shadowSize = 0;
        uint64_t shadowValidFrame = 0;
    };

    struct GlApi
    {
        void(OMWMV_APIENTRY* glGenTextures)(GLsizei, GLuint*) = nullptr;
        void(OMWMV_APIENTRY* glDeleteTextures)(GLsizei, const GLuint*) = nullptr;
        void(OMWMV_APIENTRY* glBindTexture)(GLenum, GLuint) = nullptr;
        void(OMWMV_APIENTRY* glTexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*) = nullptr;
        void(OMWMV_APIENTRY* glTexParameteri)(GLenum, GLenum, GLint) = nullptr;
        void(OMWMV_APIENTRY* glGenRenderbuffers)(GLsizei, GLuint*) = nullptr;
        void(OMWMV_APIENTRY* glDeleteRenderbuffers)(GLsizei, const GLuint*) = nullptr;
        void(OMWMV_APIENTRY* glBindRenderbuffer)(GLenum, GLuint) = nullptr;
        void(OMWMV_APIENTRY* glRenderbufferStorageMultisample)(GLenum, GLsizei, GLenum, GLsizei, GLsizei) = nullptr;
        void(OMWMV_APIENTRY* glGenFramebuffers)(GLsizei, GLuint*) = nullptr;
        void(OMWMV_APIENTRY* glDeleteFramebuffers)(GLsizei, const GLuint*) = nullptr;
        void(OMWMV_APIENTRY* glBindFramebuffer)(GLenum, GLuint) = nullptr;
        void(OMWMV_APIENTRY* glFramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint) = nullptr;
        void(OMWMV_APIENTRY* glFramebufferRenderbuffer)(GLenum, GLenum, GLenum, GLuint) = nullptr;
        GLenum(OMWMV_APIENTRY* glCheckFramebufferStatus)(GLenum) = nullptr;
        void(OMWMV_APIENTRY* glBlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum) = nullptr;
        void(OMWMV_APIENTRY* glDrawBuffers)(GLsizei, const GLenum*) = nullptr;
        void(OMWMV_APIENTRY* glClearBufferfv)(GLenum, GLint, const GLfloat*) = nullptr;
        void(OMWMV_APIENTRY* glDisablei)(GLenum, GLuint) = nullptr;
        void(OMWMV_APIENTRY* glColorMaski)(GLuint, GLboolean, GLboolean, GLboolean, GLboolean) = nullptr;
        void(OMWMV_APIENTRY* glGenBuffers)(GLsizei, GLuint*) = nullptr;
        void(OMWMV_APIENTRY* glDeleteBuffers)(GLsizei, const GLuint*) = nullptr;
        void(OMWMV_APIENTRY* glBindBuffer)(GLenum, GLuint) = nullptr;
        void(OMWMV_APIENTRY* glBufferData)(GLenum, GLsizeiptr, const void*, GLenum) = nullptr;
        void(OMWMV_APIENTRY* glCopyBufferSubData)(GLenum, GLenum, GLsizeiptr, GLsizeiptr, GLsizeiptr) = nullptr;
        void(OMWMV_APIENTRY* glVertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void*) = nullptr;
        void(OMWMV_APIENTRY* glEnableVertexAttribArray)(GLuint) = nullptr;
        void(OMWMV_APIENTRY* glDisableVertexAttribArray)(GLuint) = nullptr;
        void(OMWMV_APIENTRY* glUniform1f)(GLint, GLfloat) = nullptr;
        void(OMWMV_APIENTRY* glUniformMatrix4fv)(GLint, GLsizei, GLboolean, const GLfloat*) = nullptr;
        void(OMWMV_APIENTRY* glGetIntegerv)(GLenum, GLint*) = nullptr;
        GLboolean(OMWMV_APIENTRY* glIsEnabled)(GLenum) = nullptr;
        void(OMWMV_APIENTRY* glDisable)(GLenum) = nullptr;
        void(OMWMV_APIENTRY* glEnable)(GLenum) = nullptr;
        void(OMWMV_APIENTRY* glScissor)(GLint, GLint, GLsizei, GLsizei) = nullptr;

        bool IsReadyForObjMv() const noexcept
        {
            return glGenTextures && glDeleteTextures && glBindTexture && glTexImage2D && glTexParameteri &&
                   glFramebufferTexture2D && glCheckFramebufferStatus && glDrawBuffers && glClearBufferfv &&
                   glDisablei && glColorMaski && glBindBuffer && glVertexAttribPointer &&
                   glEnableVertexAttribArray && glDisableVertexAttribArray && glUniform1f &&
                   glUniformMatrix4fv && glGetIntegerv && glIsEnabled && glDisable && glEnable;
        }
    };

    struct DrawPrepResult
    {
        bool boundPrevPosAttrib = false;
        GLint prevPosAttrLoc = -1;
    };

    class ObjMvTracker
    {
    public:
        static constexpr int kMaxMatrixStack = 64;
        static constexpr uint32_t kFlatIdCap = 8192u;
        static constexpr double kMaxMatchDistSq = 200.0 * 200.0;
        static constexpr double kStaticRotThreshSq = 0.001 * 0.001;

        ObjMvTracker()
        {
            mvStack_[0] = Mat3x4d::Identity();
            for (auto& a : arena_)
                a.draws.reserve(2048);
        }

        // ---- Fixed-function GL_MODELVIEW matrix stack tracking (zero glGet!) ----
        void OnMatrixMode(GLenum mode) noexcept { matrixMode_ = mode; }

        void OnLoadIdentity() noexcept
        {
            if (matrixMode_ != kGlModelview) return;
            mvStack_[mvDepth_] = Mat3x4d::Identity();
            curModelValid_ = false;
        }

        void OnLoadMatrixf(const GLfloat* m) noexcept
        {
            if (matrixMode_ != kGlModelview || !m) return;
            mvStack_[mvDepth_] = Mat3x4d::FromFloats4x4(m);
            curModelValid_ = false;
        }

        void OnLoadMatrixd(const GLdouble* m) noexcept
        {
            if (matrixMode_ != kGlModelview || !m) return;
            mvStack_[mvDepth_] = Mat3x4d::FromDoubles4x4(m);
            curModelValid_ = false;
        }

        void OnMultMatrixf(const GLfloat* m) noexcept
        {
            if (matrixMode_ != kGlModelview || !m) return;
            mvStack_[mvDepth_] = MulAffine(mvStack_[mvDepth_], Mat3x4d::FromFloats4x4(m));
            curModelValid_ = false;
        }

        void OnMultMatrixd(const GLdouble* m) noexcept
        {
            if (matrixMode_ != kGlModelview || !m) return;
            mvStack_[mvDepth_] = MulAffine(mvStack_[mvDepth_], Mat3x4d::FromDoubles4x4(m));
            curModelValid_ = false;
        }

        void OnPushMatrix() noexcept
        {
            if (matrixMode_ != kGlModelview) return;
            if (mvDepth_ + 1 < kMaxMatrixStack)
            {
                mvStack_[mvDepth_ + 1] = mvStack_[mvDepth_];
                ++mvDepth_;
            }
        }

        void OnPopMatrix() noexcept
        {
            if (matrixMode_ != kGlModelview) return;
            if (mvDepth_ > 0)
            {
                --mvDepth_;
                curModelValid_ = false;
            }
        }

        // ---- Vertex array & buffer tracking ----
        void OnBindBuffer(GLenum target, GLuint buf) noexcept
        {
            if (target == kGlArrayBuffer) boundArrayBuf_ = buf;
            else if (target == kGlElementArrayBuffer) boundElemBuf_ = buf;
        }

        void OnVertexPointer(GLint size, GLenum type, GLsizei stride, const void* ptr) noexcept
        {
            vpSize_ = size;
            vpType_ = type;
            vpStride_ = stride;
            vpOffset_ = reinterpret_cast<uintptr_t>(ptr);
            vpVbo_ = boundArrayBuf_;
        }

        void OnBufferData(GLenum target, GLsizeiptr size)
        {
            if (target != kGlArrayBuffer || boundArrayBuf_ == 0 || size <= 0) return;
            DynBufferInfo& info = EnsureDynBuf(boundArrayBuf_);
            info.totalSize = static_cast<size_t>(size);
            info.lastUpdateFrame = frameIdx_;
            ++info.updatesCount;
        }

        // Called BEFORE real glBufferSubData so single-buffered fallback can GPU-copy previous frame positions.
        void OnPreBufferSubData(GLenum target, GLsizeiptr offset, GLsizeiptr size, const GlApi& gl)
        {
            if (target != kGlArrayBuffer || boundArrayBuf_ == 0 || size <= 0) return;
            const GLuint id = boundArrayBuf_;
            DynBufferInfo& info = EnsureDynBuf(id);
            const size_t uOff = (offset > 0) ? static_cast<size_t>(offset) : 0u;
            const size_t uSz = static_cast<size_t>(size);
            if (uOff == 0 && uSz >= 36)
                info.posSliceSize = uSz;

            // Single-buffered fallback (gap == 1): ONLY triggers if this exact VBO was drawn on frame N-1
            // and is now being overwritten at offset 0 on frame N! On stock OpenMW 0.51.0 (double-buffered,
            // gap == 2), lastDrawnFrame + 1 != frameIdx_, so this never allocates or copies.
            if (uOff == 0 && uSz >= 36 && info.lastDrawnFrame > 0 && info.lastDrawnFrame + 1 == frameIdx_ &&
                gl.glGenBuffers && gl.glBindBuffer && gl.glBufferData && gl.glCopyBufferSubData && gl.glGetIntegerv)
            {
                GLint prevCopyRead = 0, prevCopyWrite = 0;
                gl.glGetIntegerv(kGlCopyReadBufferBinding, &prevCopyRead);
                gl.glGetIntegerv(kGlCopyWriteBufferBinding, &prevCopyWrite);

                if (info.shadowVbo == 0)
                    gl.glGenBuffers(1, &info.shadowVbo);
                gl.glBindBuffer(kGlCopyWriteBuffer, info.shadowVbo);
                if (info.shadowSize != uSz)
                {
                    gl.glBufferData(kGlCopyWriteBuffer, static_cast<GLsizeiptr>(uSz), nullptr, kGlDynamicCopy);
                    info.shadowSize = uSz;
                }
                gl.glBindBuffer(kGlCopyReadBuffer, id);
                gl.glCopyBufferSubData(kGlCopyReadBuffer, kGlCopyWriteBuffer, 0, 0, static_cast<GLsizeiptr>(uSz));
                gl.glBindBuffer(kGlCopyReadBuffer, static_cast<GLuint>(prevCopyRead));
                gl.glBindBuffer(kGlCopyWriteBuffer, static_cast<GLuint>(prevCopyWrite));
                info.shadowValidFrame = frameIdx_;
            }

            if (info.lastUpdateFrame != frameIdx_)
            {
                info.lastUpdateFrame = frameIdx_;
                ++info.updatesCount;
            }
        }

        void OnDeleteBuffers(GLsizei n, const GLuint* bufs, const GlApi& gl)
        {
            if (!bufs || n <= 0) return;
            for (GLsizei i = 0; i < n; ++i)
            {
                const GLuint id = bufs[i];
                if (id == 0) continue;
                if (id == boundArrayBuf_) boundArrayBuf_ = 0;
                if (id == boundElemBuf_) boundElemBuf_ = 0;
                if (id == vpVbo_) vpVbo_ = 0;
                if (DynBufferInfo* info = FindDynBuf(id))
                {
                    if (info->partnerVbo != 0)
                    {
                        if (DynBufferInfo* pinfo = FindDynBuf(info->partnerVbo); pinfo && pinfo->partnerVbo == id)
                            pinfo->partnerVbo = 0;
                    }
                    if (info->shadowVbo != 0 && gl.glDeleteBuffers)
                    {
                        GLuint s = info->shadowVbo;
                        gl.glDeleteBuffers(1, &s);
                    }
                    if (id < kFlatIdCap)
                        *info = DynBufferInfo{};
                    else
                        dynBufsOverflow_.erase(id);
                }
            }
        }

        // ---- Render state tracking ----
        void OnEnableDisable(GLenum cap, bool enabled, const GlApi& gl) noexcept
        {
            if (cap == kGlBlend)
            {
                blendEnabled_ = enabled;
                blend2Enabled_ = enabled;
                // Re-disable blending on COLOR_ATTACHMENT2 immediately whenever app enables global GL_BLEND!
                if (enabled && c2AttachedOnBoundFbo_ && gl.glDisablei)
                {
                    gl.glDisablei(kGlBlend, 2);
                    blend2Enabled_ = false;
                }
            }
            else if (cap == kGlScissorTest)
            {
                scissorEnabled_ = enabled;
            }
        }

        void OnScissor(GLint x, GLint y, GLsizei w, GLsizei h) noexcept
        {
            appScissor_[0] = x;
            appScissor_[1] = y;
            appScissor_[2] = w;
            appScissor_[3] = h;
            appScissorValid_ = true;
        }

        void OnDepthMask(GLboolean flag) noexcept
        {
            depthWriteEnabled_ = (flag != GL_FALSE);
        }

        void OnColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) noexcept
        {
            appColorMaskAny_ = (r != GL_FALSE || g != GL_FALSE || b != GL_FALSE || a != GL_FALSE);
            color2MaskKnown_ = false;
        }

        // ---- Camera uniform capture (MainScene & First-Person) ----
        void OnUniformProj(const GLfloat* val) noexcept
        {
            if (!val) return;
            curProj_ = Mat4d::FromFloats(val);
            haveCurProj_ = true;
        }

        void OnUniformFpProj(const GLfloat* val) noexcept
        {
            if (!val) return;
            curFpProj_ = Mat4d::FromFloats(val);
            haveCurFpProj_ = true;
        }

        void OnUniformView(const GLfloat* val) noexcept
        {
            if (!val) return;
            curView_ = Mat3x4d::FromFloats4x4(val);
            haveCurView_ = true;
            if (!haveCurInvView_)
            {
                curInvView_ = InvertRigid(curView_);
                UpdateCurPosEpsSq();
                haveCurInvView_ = true;
                curModelValid_ = false;
            }
        }

        void OnUniformInvView(const GLfloat* val) noexcept
        {
            if (!val) return;
            curInvView_ = Mat3x4d::FromFloats4x4(val);
            UpdateCurPosEpsSq();
            haveCurInvView_ = true;
            curModelValid_ = false;
            if (!haveCurView_)
            {
                curView_ = InvertRigid(curInvView_);
                haveCurView_ = true;
            }
        }

        // ---- Velocity MRT-3 attachment lifecycle ----
        bool EnsureVelocityTargets(const GlApi& gl, int width, int height, int samples)
        {
            if (!gl.IsReadyForObjMv() || width <= 0 || height <= 0)
                return false;
            const int effSamples = (samples > 1) ? samples : 1;
            if (velTex_ != 0 && velW_ == width && velH_ == height &&
                velSamples_ == effSamples && (effSamples <= 1 || velMsaaRbo_ != 0))
            {
                return true;
            }

            DestroyVelocityTargets(gl);

            GLint prevTex = 0, prevRb = 0;
            gl.glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
            if (gl.glBindRenderbuffer)
                gl.glGetIntegerv(GL_RENDERBUFFER_BINDING, &prevRb);

            gl.glGenTextures(1, &velTex_);
            gl.glBindTexture(GL_TEXTURE_2D, velTex_);
            gl.glTexImage2D(GL_TEXTURE_2D, 0, kGlRg16f, width, height, 0, kGlRg, kGlHalfFloat, nullptr);
            gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            gl.glTexParameteri(GL_TEXTURE_2D, kGlTextureWrapS, kGlClampToEdge);
            gl.glTexParameteri(GL_TEXTURE_2D, kGlTextureWrapT, kGlClampToEdge);
            gl.glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));

            if (effSamples > 1 && gl.glGenRenderbuffers && gl.glBindRenderbuffer &&
                gl.glRenderbufferStorageMultisample && gl.glGenFramebuffers)
            {
                gl.glGenRenderbuffers(1, &velMsaaRbo_);
                gl.glBindRenderbuffer(GL_RENDERBUFFER, velMsaaRbo_);
                gl.glRenderbufferStorageMultisample(GL_RENDERBUFFER, effSamples, kGlRg16f, width, height);
                gl.glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(prevRb));

                gl.glGenFramebuffers(1, &velResolveSrcFbo_);
                gl.glGenFramebuffers(1, &velResolveDstFbo_);
            }

            velW_ = width;
            velH_ = height;
            velSamples_ = effSamples;
            return velTex_ != 0;
        }

        bool IsAttachedMainFbo(GLuint fbo, int effSamples) const noexcept
        {
            if (fbo == 0) return false;
            for (int i = 0; i < kMaxAttachedMainFbos; ++i)
            {
                if (attachedMainFbos_[i] == fbo && attachedMainSamples_[i] == effSamples)
                    return true;
            }
            return false;
        }

        void RecordAttachedMainFbo(GLuint fbo, int effSamples) noexcept
        {
            if (fbo == 0) return;
            for (int i = 0; i < kMaxAttachedMainFbos; ++i)
            {
                if (attachedMainFbos_[i] == fbo)
                {
                    attachedMainSamples_[i] = effSamples;
                    return;
                }
            }
            for (int i = 0; i < kMaxAttachedMainFbos; ++i)
            {
                if (attachedMainFbos_[i] == 0)
                {
                    attachedMainFbos_[i] = fbo;
                    attachedMainSamples_[i] = effSamples;
                    return;
                }
            }
            attachedMainFbos_[attachedMainFboCursor_] = fbo;
            attachedMainSamples_[attachedMainFboCursor_] = effSamples;
            attachedMainFboCursor_ = (attachedMainFboCursor_ + 1) % kMaxAttachedMainFbos;
        }

        // Fast re-entry on glBindFramebuffer for FBOs that ALREADY received a real scene draw call.
        // Never attaches COLOR_ATTACHMENT2 to unknown FBOs (e.g. OpenMW 0.52.0's opaqueFbo blit target
        // or MSAA resolve FBOs), preventing glBlitFramebuffer(GL_COLOR_BUFFER_BIT) from overwriting velTex_.
        bool ReenterIfAttachedFbo(const GlApi& gl, GLuint fbo, int width, int height, int samples, int clearW = 0, int clearH = 0, bool isFirstPerson = false) noexcept
        {
            const int wantSamples = (samples > 1) ? samples : 1;
            const bool targetsMatch = (velTex_ != 0 && velW_ == width && velH_ == height &&
                                       velSamples_ == wantSamples && (wantSamples <= 1 || velMsaaRbo_ != 0));
            const bool matched = (fbo != 0 && targetsMatch) &&
                (isFirstPerson
                    ? (attachedFpFbo_ == fbo && attachedFpSamples_ == wantSamples)
                    : IsAttachedMainFbo(fbo, wantSamples));
            if (!matched)
            {
                OnLeaveMainSceneFbo(gl);
                return false;
            }

            clearW_ = (clearW > 0 && clearW < velW_) ? clearW : velW_;
            clearH_ = (clearH > 0 && clearH < velH_) ? clearH : velH_;
            boundFboIsFirstPerson_ = isFirstPerson;
            boundAttachedFbo_ = fbo;
            c2AttachedOnBoundFbo_ = true;
            drawBuffersHasC2_ = true;

            if (blend2Enabled_)
            {
                gl.glDisablei(kGlBlend, 2);
                blend2Enabled_ = false;
            }
            if (!color2MaskKnown_ || !color2Mask_)
            {
                gl.glColorMaski(2, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                color2Mask_ = true;
                color2MaskKnown_ = true;
            }
            return true;
        }

        void AttachToBoundMainSceneFbo(const GlApi& gl, GLuint fbo, int width, int height, int samples, int clearW = 0, int clearH = 0, bool isFirstPerson = false)
        {
            c2AttachedOnBoundFbo_ = false;
            drawBuffersHasC2_ = false;
            boundAttachedFbo_ = 0;
            boundFboIsFirstPerson_ = isFirstPerson;
            if (fbo == 0 || fbo == failedAttachFbo_)
                return;
            // Never destroy an active frame's velocity targets mid-frame if a secondary FBO has a mismatched sample count.
            const int wantSamples = (samples > 1) ? samples : 1;
            if (velTex_ != 0 && wroteAnyObjMvThisFrame_ && velSamples_ != wantSamples)
                return;
            if (!EnsureVelocityTargets(gl, width, height, samples))
                return;

            const bool useMsaa = (samples > 1 && velMsaaRbo_ != 0 && gl.glFramebufferRenderbuffer != nullptr);
            const int effSamples = useMsaa ? samples : 1;
            const bool alreadyAttached = isFirstPerson
                ? (attachedFpFbo_ == fbo && attachedFpSamples_ == effSamples)
                : IsAttachedMainFbo(fbo, effSamples);

            bool hasC2DrawBuffer = alreadyAttached;
            if (!alreadyAttached)
            {
                if (useMsaa)
                    gl.glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, kGlColorAttachment2, GL_RENDERBUFFER, velMsaaRbo_);
                else
                    gl.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, kGlColorAttachment2, GL_TEXTURE_2D, velTex_, 0);

                if (gl.glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
                {
                    if (useMsaa)
                        gl.glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, kGlColorAttachment2, GL_RENDERBUFFER, 0);
                    else
                        gl.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, kGlColorAttachment2, GL_TEXTURE_2D, 0, 0);
                    OnFboModified(fbo);
                    failedAttachFbo_ = fbo;
                    return;
                }
                if (isFirstPerson)
                {
                    attachedFpFbo_ = fbo;
                    attachedFpSamples_ = effSamples;
                }
                else
                {
                    RecordAttachedMainFbo(fbo, effSamples);
                }

                // Ensure COLOR_ATTACHMENT2 is enabled in this FBO's draw-buffer list (since we attach
                // lazily on the first scene draw, the app's glDrawBuffers call has already run).
                if (gl.glDrawBuffers)
                {
                    GLint b0 = GL_NONE, b1 = GL_NONE, b2 = GL_NONE;
                    gl.glGetIntegerv(kGlDrawBuffer0, &b0);
                    gl.glGetIntegerv(kGlDrawBuffer1, &b1);
                    gl.glGetIntegerv(kGlDrawBuffer2, &b2);
                    if (b2 == static_cast<GLint>(kGlColorAttachment2))
                    {
                        hasC2DrawBuffer = true;
                    }
                    else if (b0 == static_cast<GLint>(kGlColorAttachment0))
                    {
                        const GLenum upgraded[3]{
                            static_cast<GLenum>(b0),
                            static_cast<GLenum>(b1),
                            kGlColorAttachment2
                        };
                        gl.glDrawBuffers(3, upgraded);
                        hasC2DrawBuffer = true;
                    }
                }
            }
            drawBuffersHasC2_ = hasC2DrawBuffer;

            clearW_ = (clearW > 0 && clearW < velW_) ? clearW : velW_;
            clearH_ = (clearH > 0 && clearH < velH_) ? clearH : velH_;
            boundAttachedFbo_ = fbo;
            c2AttachedOnBoundFbo_ = true;

            if (blend2Enabled_)
            {
                gl.glDisablei(kGlBlend, 2);
                blend2Enabled_ = false;
            }
            if (!color2MaskKnown_ || !color2Mask_)
            {
                gl.glColorMaski(2, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                color2Mask_ = true;
                color2MaskKnown_ = true;
            }
        }

        struct ColorBlitGuardState
        {
            bool active = false;
            GLenum saved[3]{ GL_NONE, GL_NONE, GL_NONE };
        };

        // Defense-in-depth for glBlitFramebuffer(GL_COLOR_BUFFER_BIT): per the OpenGL spec,
        // color blits copy GL_READ_BUFFER to ALL enabled glDrawBuffers (ignoring glColorMaski).
        // Temporarily remove GL_COLOR_ATTACHMENT2 from glDrawBuffers during any color blit.
        ColorBlitGuardState BeginColorBlitGuard(const GlApi& gl) noexcept
        {
            ColorBlitGuardState st{};
            if (velTex_ == 0 || !gl.glDrawBuffers || !gl.glGetIntegerv)
                return st;
            GLint b0 = GL_NONE, b1 = GL_NONE, b2 = GL_NONE;
            gl.glGetIntegerv(kGlDrawBuffer0, &b0);
            gl.glGetIntegerv(kGlDrawBuffer1, &b1);
            gl.glGetIntegerv(kGlDrawBuffer2, &b2);
            if (b2 != static_cast<GLint>(kGlColorAttachment2))
                return st;
            st.active = true;
            st.saved[0] = static_cast<GLenum>(b0);
            st.saved[1] = static_cast<GLenum>(b1);
            st.saved[2] = static_cast<GLenum>(b2);
            if (st.saved[1] == GL_NONE)
                gl.glDrawBuffers(1, st.saved);
            else
                gl.glDrawBuffers(2, st.saved);
            return st;
        }

        void EndColorBlitGuard(const GlApi& gl, const ColorBlitGuardState& st) noexcept
        {
            if (st.active && gl.glDrawBuffers)
                gl.glDrawBuffers(3, st.saved);
        }

        void OnLeaveMainSceneFbo(const GlApi& gl) noexcept
        {
            if (!c2AttachedOnBoundFbo_) return;
            if ((!color2MaskKnown_ || !color2Mask_) && gl.glColorMaski)
            {
                gl.glColorMaski(2, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                color2Mask_ = true;
                color2MaskKnown_ = true;
            }
            c2AttachedOnBoundFbo_ = false;
            drawBuffersHasC2_ = false;
            boundAttachedFbo_ = 0;
            boundFboIsFirstPerson_ = false;
        }

        // Called from hooked glDrawBuffers on MainScene FBO. Returns true if upgraded & issued internally.
        bool MaybeUpgradeDrawBuffers(const GlApi& gl, GLsizei n, const GLenum* bufs) noexcept
        {
            if (!c2AttachedOnBoundFbo_ || !bufs || n <= 0 || !gl.glDrawBuffers)
                return false;
            bool hasC0 = false, hasC2 = false;
            for (GLsizei i = 0; i < n; ++i)
            {
                if (bufs[i] == kGlColorAttachment0) hasC0 = true;
                if (bufs[i] == kGlColorAttachment2) hasC2 = true;
            }
            if (hasC2)
            {
                drawBuffersHasC2_ = true;
                return false;
            }
            if (!hasC0 || n >= 3)
                return false;
            GLenum upgraded[3]{ kGlColorAttachment0, kGlColorAttachment1, kGlColorAttachment2 };
            if (n == 1)
            {
                upgraded[0] = bufs[0];
                upgraded[1] = GL_NONE;
                upgraded[2] = kGlColorAttachment2;
            }
            else
            {
                upgraded[0] = bufs[0];
                upgraded[1] = bufs[1];
                upgraded[2] = kGlColorAttachment2;
            }
            gl.glDrawBuffers(3, upgraded);
            drawBuffersHasC2_ = true;
            return true;
        }

        void OnPostMainSceneClear(const GlApi& gl, GLbitfield mask) noexcept
        {
            if (!c2AttachedOnBoundFbo_ || boundFboIsFirstPerson_ || !drawBuffersHasC2_ || (mask & GL_COLOR_BUFFER_BIT) == 0)
                return;
            ClearColor2Sentinel(gl);
            clearedThisFrame_ = true;
        }

        // Resolve MSAA RG16F velocity renderbuffer to velTex_ using GL_NEAREST (never GL_LINEAR!).
        void ResolveIfMsaa(const GlApi& gl, int copyW, int copyH)
        {
            if (velSamples_ <= 1 || velMsaaRbo_ == 0 || velTex_ == 0 ||
                velResolveSrcFbo_ == 0 || velResolveDstFbo_ == 0 || !gl.glBlitFramebuffer ||
                !gl.glBindFramebuffer || !gl.glFramebufferRenderbuffer || !gl.glFramebufferTexture2D)
                return;

            GLint prevRead = 0, prevDraw = 0;
            gl.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevRead);
            gl.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDraw);
            if (scissorEnabled_) gl.glDisable(kGlScissorTest);

            gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, velResolveSrcFbo_);
            gl.glFramebufferRenderbuffer(GL_READ_FRAMEBUFFER, kGlColorAttachment0, GL_RENDERBUFFER, velMsaaRbo_);
            gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, velResolveDstFbo_);
            gl.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, kGlColorAttachment0, GL_TEXTURE_2D, velTex_, 0);

            if (gl.glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE &&
                gl.glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
            {
                const int w = (copyW > 0 && copyW <= velW_) ? copyW : velW_;
                const int h = (copyH > 0 && copyH <= velH_) ? copyH : velH_;
                gl.glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            }

            gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevRead));
            gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDraw));
            if (scissorEnabled_) gl.glEnable(kGlScissorTest);
        }

        // ---- Per-draw preparation on MainScene & First-Person ----
        DrawPrepResult PrepareMainSceneDraw(
            const GlApi& gl,
            bool isDisplayList,
            GLuint listId,
            bool isNonIndexed,
            GLenum mode,
            GLsizei count,
            const void* indices,
            bool progWritesObjMv,
            GLint mvModeLoc,
            GLint prevMvpLoc,
            GLint prevPosAttrLoc,
            float& cachedProgMvMode,
            bool isFirstPerson = false)
        {
            DrawPrepResult res{};
            if (!c2AttachedOnBoundFbo_)
                return res;

            // Mask off COLOR2 for shaders that don't write gl_FragData[2] (e.g. sky.frag)
            // and for transparent non-depth-writing draws (water surface, particles, magic glows)
            // so opaque NPC motion vectors behind them are preserved cleanly.
            const bool wantWriteC2 = appColorMaskAny_ && progWritesObjMv && !(blendEnabled_ && !depthWriteEnabled_);
            if (!color2MaskKnown_ || color2Mask_ != wantWriteC2)
            {
                const GLboolean b = wantWriteC2 ? GL_TRUE : GL_FALSE;
                gl.glColorMaski(2, b, b, b, b);
                color2Mask_ = wantWriteC2;
                color2MaskKnown_ = true;
            }
            if (!wantWriteC2)
                return res;

            // Lazy single sentinel clear if app did not issue glClear(GL_COLOR_BUFFER_BIT) after glDrawBuffers
            if (!clearedThisFrame_) [[unlikely]]
            {
                ClearColor2Sentinel(gl);
                clearedThisFrame_ = true;
            }

            auto setMode = [&](float m) noexcept {
                if (mvModeLoc >= 0 && cachedProgMvMode != m)
                {
                    gl.glUniform1f(mvModeLoc, m);
                    cachedProgMvMode = m;
                }
            };

            // First-person viewmodels live directly in camera/view space (MV), so
            // prevClip = prevFpProj * prevMV * prevPos gives exact on-screen weapon-swing
            // & hand-animation velocity independent of camera pan/strafe.
            Mat3x4d fpModel{};
            if (isFirstPerson)
            {
                fpModel = mvStack_[mvDepth_];
            }
            else
            {
                // Wait until current-frame invView is captured on MainScene
                if (!haveCurInvView_) [[unlikely]]
                {
                    setMode(0.0f);
                    return res;
                }
                if (!curModelValid_)
                {
                    curModel_ = MulAffine(curInvView_, mvStack_[mvDepth_]);
                    curModelValid_ = true;
                }
            }
            const Mat3x4d& curModel = isFirstPerson ? fpModel : curModel_;
            const double posEpsSq = isFirstPerson ? (1e-3 * 1e-3) : curPosEpsSq_;
            const double rotEpsSq = isFirstPerson ? 1e-7 : kStaticRotThreshSq;
            const Mat4d& prevMatForMvp = isFirstPerson ? prevFpProj_ : prevViewProj_;
            const bool havePrevMat = isFirstPerson ? havePrevFpProj_ : havePrevCamera_;

            // Classify draw key (display list vs dynamic RigGeometry VBO vs static VBO).
            // Isolate first-person draws via bit 0x80 so a 1st-person weapon never collides with an NPC's identical mesh.
            DrawKey key{};
            GLuint actualVbo = 0;
            bool isDynVbo = false;
            DynBufferInfo* curBufInfo = nullptr;

            if (isDisplayList)
            {
                key.kind = isFirstPerson ? 0x81u : 1u;
                key.idA = listId;
            }
            else
            {
                actualVbo = vpVbo_;
                if (actualVbo != 0)
                {
                    DynBufferInfo* info = FindDynBuf(actualVbo);
                    if (info && info->updatesCount >= 2 &&
                        (frameIdx_ - info->lastUpdateFrame) <= 2 &&
                        vpType_ == GL_FLOAT && vpSize_ == 3 && vpStride_ == 0 && vpOffset_ == 0)
                    {
                        isDynVbo = true;
                        curBufInfo = info;
                        curBufInfo->lastDrawnFrame = frameIdx_;
                    }
                }
                if (isDynVbo)
                {
                    key.kind = isFirstPerson ? 0x82u : 2u;
                    key.idA = isNonIndexed ? 0u : boundElemBuf_;
                    key.idB = mode;
                    key.count = static_cast<uint32_t>(count > 0 ? count : 0);
                    key.extra = static_cast<uint32_t>(curBufInfo->totalSize);
                }
                else
                {
                    key.kind = isFirstPerson ? 0x80u : 0u;
                    key.idA = actualVbo;
                    key.idB = isNonIndexed ? 0u : boundElemBuf_;
                    key.count = static_cast<uint32_t>(count > 0 ? count : 0);
                    const uintptr_t idxU = isNonIndexed ? 0u : reinterpret_cast<uintptr_t>(indices);
                    key.extra = static_cast<uint32_t>((vpOffset_ ^ (idxU * 2654435761u)) & 0xFFFFFFFFu);
                }
            }

            // Record for next frame directly into submission-order bucket arena (zero EndFrame sort!)
            FrameArena& curA = arena_[curArena_];
            const int32_t curDrawIdx = static_cast<int32_t>(curA.draws.size());
            TrackedDraw& curD = curA.draws.emplace_back();
            curD.key = key;
            curD.actualVbo = actualVbo;
            curD.model = curModel;
            curD.nextInBucket = -1;
            curD.used = 0;
            AppendToArenaBucket(curA, key, curDrawIdx);
            if (isDynVbo && actualVbo != 0)
                RecordDynVboDrawIdx(curA, actualVbo, static_cast<uint32_t>(curDrawIdx));
            wroteAnyObjMvThisFrame_ = true;

            FrameArena& prevA = arena_[curArena_ ^ 1];
            if (!havePrevMat || prevA.draws.empty()) [[unlikely]]
            {
                setMode(0.0f);
                return res;
            }

            // Match against previous frame
            int32_t matchedIdx = -1;
            double matchedPosSq = 0.0;
            double matchedRotSq = 0.0;

            // Fast O(1) permanent partner lookup for double-buffered RigGeometry VBOs!
            if (isDynVbo && curBufInfo->partnerVbo != 0)
            {
                uint32_t idx = 0;
                if (FindDynVboDrawIdx(prevA, curBufInfo->partnerVbo, idx) &&
                    idx < prevA.draws.size())
                {
                    TrackedDraw& pd = prevA.draws[idx];
                    if (!pd.used && pd.key == key)
                    {
                        const double pSq = PosDistSq(curModel, pd.model);
                        if (pSq <= kMaxMatchDistSq)
                        {
                            matchedIdx = static_cast<int32_t>(idx);
                            matchedPosSq = pSq;
                            matchedRotSq = RotDiffSq(curModel, pd.model);
                            pd.used = 1;
                        }
                    }
                }
            }

            // Submission-order direct-indexed bucket match with cursor advance & exact-static early-exit
            if (matchedIdx < 0)
            {
                BucketSlot* slot = FindArenaBucket(prevA, key);
                if (slot && slot->gen == prevA.gen)
                {
                    // Advance head past already-consumed front entries (O(1) amortized!)
                    while (slot->head >= 0 && prevA.draws[static_cast<size_t>(slot->head)].used)
                        slot->head = prevA.draws[static_cast<size_t>(slot->head)].nextInBucket;

                    const int32_t head = slot->head;
                    if (head >= 0)
                    {
                        const bool checkFullKey = ((key.kind & 0x7Fu) != 1u);
                        TrackedDraw& headDraw = prevA.draws[static_cast<size_t>(head)];
                        if (headDraw.nextInBucket < 0)
                        {
                            // Single-instance fast path (~80% of buckets): zero loop, zero sqrt!
                            if (!checkFullKey || headDraw.key == key)
                            {
                                const double pSq = PosDistSq(curModel, headDraw.model);
                                if (pSq <= kMaxMatchDistSq)
                                {
                                    const double rSq = RotDiffSq(curModel, headDraw.model);
                                    headDraw.used = 1;
                                    slot->head = -1;
                                    if (!isDynVbo && pSq < posEpsSq && rSq < rotEpsSq)
                                    {
                                        setMode(0.0f);
                                        return res;
                                    }
                                    matchedIdx = head;
                                    matchedPosSq = pSq;
                                    matchedRotSq = rSq;
                                }
                            }
                        }
                        else
                        {
                            // Multi-instance bucket: exact static match early-exits immediately on iteration #1!
                            double bestScore = 1e30;
                            int32_t bestI = -1;
                            double bestPSq = 0.0;
                            double bestRSq = 0.0;
                            for (int32_t i = head; i >= 0; )
                            {
                                TrackedDraw& pd = prevA.draws[static_cast<size_t>(i)];
                                const int32_t nxt = pd.nextInBucket;
                                if (!pd.used && (!checkFullKey || pd.key == key))
                                {
                                    const double pSq = PosDistSq(curModel, pd.model);
                                    if (pSq <= kMaxMatchDistSq)
                                    {
                                        const double rSq = RotDiffSq(curModel, pd.model);
                                        if (!isDynVbo && pSq < posEpsSq && rSq < rotEpsSq)
                                        {
                                            pd.used = 1;
                                            if (i == slot->head)
                                                slot->head = nxt;
                                            setMode(0.0f);
                                            return res;
                                        }
                                        const double score = std::sqrt(pSq) + std::sqrt(rSq) * 10.0;
                                        if (score < bestScore)
                                        {
                                            bestScore = score;
                                            bestI = i;
                                            bestPSq = pSq;
                                            bestRSq = rSq;
                                        }
                                    }
                                }
                                i = nxt;
                            }
                            if (bestI >= 0)
                            {
                                matchedIdx = bestI;
                                matchedPosSq = bestPSq;
                                matchedRotSq = bestRSq;
                                TrackedDraw& bd = prevA.draws[static_cast<size_t>(bestI)];
                                bd.used = 1;
                                if (bestI == slot->head)
                                    slot->head = bd.nextInBucket;
                            }
                        }
                    }
                }
            }

            if (matchedIdx < 0)
            {
                // Newly entered frustum / spawned object: clean 1-frame static fallback
                setMode(0.0f);
                return res;
            }

            const TrackedDraw& prevD = prevA.draws[static_cast<size_t>(matchedIdx)];

            if (!isDynVbo)
            {
                if (matchedPosSq < posEpsSq && matchedRotSq < rotEpsSq)
                {
                    setMode(0.0f);
                    return res;
                }

                // Rigid moving object (world: PrevProj*PrevView*PrevModel; 1st-person: PrevFpProj*PrevMV).
                if (prevMvpLoc >= 0)
                {
                    float mvpF[16];
                    MulProjAffineToFloats(prevMatForMvp, prevD.model, mvpF);
                    gl.glUniformMatrix4fv(prevMvpLoc, 1, GL_FALSE, mvpF);
                }
                setMode(1.0f);
                ++statsRigidMovingThisFrame_;
                return res;
            }

            // CPU-skinned RigGeometry draw!
            GLuint prevVboToBind = 0;
            if (prevD.actualVbo != 0 && prevD.actualVbo != actualVbo)
            {
                // Double-buffered zero-copy path (100% of stock OpenMW 0.51.0):
                // verify prevVbo was NOT overwritten on this frame.
                DynBufferInfo* pinfo = FindDynBuf(prevD.actualVbo);
                if (pinfo && pinfo->lastUpdateFrame != frameIdx_ &&
                    pinfo->totalSize == curBufInfo->totalSize)
                {
                    prevVboToBind = prevD.actualVbo;
                    // Cache permanent 1-to-1 double-buffer partner
                    curBufInfo->partnerVbo = prevD.actualVbo;
                    pinfo->partnerVbo = actualVbo;
                }
            }
            else if (prevD.actualVbo == actualVbo && curBufInfo->shadowVbo != 0 &&
                     curBufInfo->shadowValidFrame == frameIdx_)
            {
                // Single-buffered fallback via GPU shadow copy
                prevVboToBind = curBufInfo->shadowVbo;
            }

            if (prevMvpLoc >= 0)
            {
                float mvpF[16];
                MulProjAffineToFloats(prevMatForMvp, prevD.model, mvpF);
                gl.glUniformMatrix4fv(prevMvpLoc, 1, GL_FALSE, mvpF);
            }

            if (prevVboToBind != 0 && prevPosAttrLoc >= 0)
            {
                const GLuint savedArrayBuf = boundArrayBuf_;
                gl.glBindBuffer(kGlArrayBuffer, prevVboToBind);
                gl.glVertexAttribPointer(static_cast<GLuint>(prevPosAttrLoc), 3, GL_FLOAT, GL_FALSE, 0, nullptr);
                gl.glEnableVertexAttribArray(static_cast<GLuint>(prevPosAttrLoc));
                gl.glBindBuffer(kGlArrayBuffer, savedArrayBuf);
                setMode(2.0f);
                res.boundPrevPosAttrib = true;
                res.prevPosAttrLoc = prevPosAttrLoc;
                ++statsSkinnedMovingThisFrame_;
            }
            else
            {
                // Fallback to rigid actor-root motion if prev vertex buffer unavailable on frame 1
                setMode(1.0f);
                ++statsRigidMovingThisFrame_;
            }
            return res;
        }

        void FinishMainSceneDraw(const GlApi& gl, const DrawPrepResult& prep) noexcept
        {
            if (prep.boundPrevPosAttrib && prep.prevPosAttrLoc >= 0)
                gl.glDisableVertexAttribArray(static_cast<GLuint>(prep.prevPosAttrLoc));
        }

        // ---- End-of-frame book-keeping (O(1), zero sort, zero hash rebuild!) ----
        void EndFrame(bool metaValid, const float* metaView, const float* metaProj, const float* metaEyePos, bool isInterior)
        {
            // Fallback to up_meta matrices if OSG didn't upload uniforms this frame
            if (!haveCurView_ && metaValid && metaView)
            {
                curView_ = Mat3x4d::FromFloats4x4(metaView);
                haveCurView_ = true;
            }
            if (!haveCurProj_ && metaValid && metaProj)
            {
                curProj_ = Mat4d::FromFloats(metaProj);
                haveCurProj_ = true;
            }

            // Detect camera cut / teleport / cell transition -> clear prevDraws cleanly for 1 frame!
            bool cameraCut = false;
            if (havePrevCamera_ && metaValid && metaEyePos && havePrevEye_)
            {
                const double dx = static_cast<double>(metaEyePos[0]) - prevEye_[0];
                const double dy = static_cast<double>(metaEyePos[1]) - prevEye_[1];
                const double dz = static_cast<double>(metaEyePos[2]) - prevEye_[2];
                const double eyeDistSq = dx * dx + dy * dy + dz * dz;
                // Forward vector dot product (row 2 of view matrix = -forward)
                const double fwdDot =
                    curView_.m[2] * prevView_.m[2] +
                    curView_.m[5] * prevView_.m[5] +
                    curView_.m[8] * prevView_.m[8];
                if (eyeDistSq > 180.0 * 180.0 || fwdDot < 0.5 || isInterior != prevIsInterior_)
                    cameraCut = true;
            }

            if (haveCurView_ && haveCurProj_)
            {
                prevView_ = curView_;
                prevProj_ = curProj_;
                prevViewProj_ = MulProjAffine(prevProj_, prevView_);
                havePrevCamera_ = true;
            }
            else
            {
                havePrevCamera_ = false;
            }
            if (haveCurFpProj_)
            {
                prevFpProj_ = curFpProj_;
                havePrevFpProj_ = true;
            }
            else if (haveCurProj_ && !havePrevFpProj_)
            {
                prevFpProj_ = curProj_;
                havePrevFpProj_ = true;
            }

            if (cameraCut || !havePrevCamera_ || arena_[curArena_].draws.empty())
            {
                ClearArena(arena_[0]);
                ClearArena(arena_[1]);
            }
            else
            {
                // O(1) double-buffered arena flip: cur becomes prev, old prev is cleared via ++gen!
                curArena_ ^= 1;
                ClearArena(arena_[curArena_]);
            }

            if (metaValid && metaEyePos)
            {
                prevEye_[0] = metaEyePos[0];
                prevEye_[1] = metaEyePos[1];
                prevEye_[2] = metaEyePos[2];
                prevIsInterior_ = isInterior;
                havePrevEye_ = true;
            }

            lastFrameRigidMoving_ = statsRigidMovingThisFrame_;
            lastFrameSkinnedMoving_ = statsSkinnedMovingThisFrame_;
            statsRigidMovingThisFrame_ = 0;
            statsSkinnedMovingThisFrame_ = 0;

            haveCurView_ = false;
            haveCurInvView_ = false;
            haveCurProj_ = false;
            haveCurFpProj_ = false;
            curModelValid_ = false;
            clearedThisFrame_ = false;
            wroteAnyObjMvThisFrame_ = false;
            c2AttachedOnBoundFbo_ = false;
            drawBuffersHasC2_ = false;
            boundAttachedFbo_ = 0;
            failedAttachFbo_ = 0;
            boundFboIsFirstPerson_ = false;
            ++frameIdx_;
        }

        void OnFboDeleted(GLuint fbo) noexcept
        {
            if (fbo == 0) return;
            for (int i = 0; i < kMaxAttachedMainFbos; ++i)
            {
                if (attachedMainFbos_[i] == fbo)
                {
                    attachedMainFbos_[i] = 0;
                    attachedMainSamples_[i] = 0;
                }
            }
            if (fbo == attachedFpFbo_)
            {
                attachedFpFbo_ = 0;
                attachedFpSamples_ = 0;
            }
            if (fbo == boundAttachedFbo_)
            {
                boundAttachedFbo_ = 0;
                c2AttachedOnBoundFbo_ = false;
                drawBuffersHasC2_ = false;
                boundFboIsFirstPerson_ = false;
            }
            if (fbo == failedAttachFbo_)
                failedAttachFbo_ = 0;
        }

        void OnFboModified(GLuint fbo) noexcept
        {
            if (fbo == 0) return;
            for (int i = 0; i < kMaxAttachedMainFbos; ++i)
            {
                if (attachedMainFbos_[i] == fbo)
                {
                    attachedMainFbos_[i] = 0;
                    attachedMainSamples_[i] = 0;
                }
            }
            if (fbo == attachedFpFbo_)
            {
                attachedFpFbo_ = 0;
                attachedFpSamples_ = 0;
            }
            if (fbo == boundAttachedFbo_)
            {
                boundAttachedFbo_ = 0;
                c2AttachedOnBoundFbo_ = false;
                drawBuffersHasC2_ = false;
                boundFboIsFirstPerson_ = false;
            }
            if (fbo == failedAttachFbo_)
                failedAttachFbo_ = 0;
        }

        void DestroyVelocityTargets(const GlApi& gl)
        {
            if (velTex_ && gl.glDeleteTextures) { gl.glDeleteTextures(1, &velTex_); velTex_ = 0; }
            if (velMsaaRbo_ && gl.glDeleteRenderbuffers) { gl.glDeleteRenderbuffers(1, &velMsaaRbo_); velMsaaRbo_ = 0; }
            if (velResolveSrcFbo_ && gl.glDeleteFramebuffers) { gl.glDeleteFramebuffers(1, &velResolveSrcFbo_); velResolveSrcFbo_ = 0; }
            if (velResolveDstFbo_ && gl.glDeleteFramebuffers) { gl.glDeleteFramebuffers(1, &velResolveDstFbo_); velResolveDstFbo_ = 0; }
            velW_ = velH_ = velSamples_ = 0;
            for (int i = 0; i < kMaxAttachedMainFbos; ++i)
            {
                attachedMainFbos_[i] = 0;
                attachedMainSamples_[i] = 0;
            }
            attachedMainFboCursor_ = 0;
            attachedFpFbo_ = 0;
            attachedFpSamples_ = 0;
            boundAttachedFbo_ = 0;
            failedAttachFbo_ = 0;
            c2AttachedOnBoundFbo_ = false;
            drawBuffersHasC2_ = false;
            boundFboIsFirstPerson_ = false;
            clearedThisFrame_ = false;
            wroteAnyObjMvThisFrame_ = false;
        }

        void DestroyAllGlResources(const GlApi& gl)
        {
            DestroyVelocityTargets(gl);
            if (gl.glDeleteBuffers)
            {
                for (auto& info : dynBufsFlat_)
                {
                    if (info.active && info.shadowVbo != 0)
                    {
                        gl.glDeleteBuffers(1, &info.shadowVbo);
                        info.shadowVbo = 0;
                    }
                }
                for (auto& [id, info] : dynBufsOverflow_)
                {
                    if (info.shadowVbo != 0)
                    {
                        gl.glDeleteBuffers(1, &info.shadowVbo);
                        info.shadowVbo = 0;
                    }
                }
            }
            ResetHandlesWithoutGl();
        }

        void ResetHandlesWithoutGl()
        {
            velTex_ = velMsaaRbo_ = velResolveSrcFbo_ = velResolveDstFbo_ = 0;
            velW_ = velH_ = velSamples_ = 0;
            for (int i = 0; i < kMaxAttachedMainFbos; ++i)
            {
                attachedMainFbos_[i] = 0;
                attachedMainSamples_[i] = 0;
            }
            attachedMainFboCursor_ = 0;
            attachedFpFbo_ = 0;
            attachedFpSamples_ = 0;
            boundAttachedFbo_ = 0;
            failedAttachFbo_ = 0;
            c2AttachedOnBoundFbo_ = false;
            drawBuffersHasC2_ = false;
            boundFboIsFirstPerson_ = false;
            clearedThisFrame_ = false;
            wroteAnyObjMvThisFrame_ = false;
            dynBufsFlat_.clear();
            dynBufsOverflow_.clear();
            ClearArena(arena_[0]);
            ClearArena(arena_[1]);
            havePrevCamera_ = false;
            havePrevEye_ = false;
        }

        GLuint VelocityTex() const noexcept { return velTex_; }
        bool HasValidVelocityThisFrame() const noexcept { return velTex_ != 0 && wroteAnyObjMvThisFrame_; }
        bool IsAttachedOnBoundFbo() const noexcept { return c2AttachedOnBoundFbo_; }
        bool IsOwnFbo(GLuint fbo) const noexcept
        {
            return fbo != 0 && (fbo == velResolveSrcFbo_ || fbo == velResolveDstFbo_);
        }
        uint32_t LastFrameRigidMoving() const noexcept { return lastFrameRigidMoving_; }
        uint32_t LastFrameSkinnedMoving() const noexcept { return lastFrameSkinnedMoving_; }

    private:
        struct FrameArena
        {
            uint32_t gen = 1;
            std::vector<TrackedDraw> draws;
            std::vector<BucketSlot> dlBuckets;
            std::vector<BucketSlot> vboBuckets;
            std::vector<BucketSlot> dynEboBuckets;
            std::vector<VboDrawSlot> dynVboIdx;
            std::unordered_map<DrawKey, BucketSlot, DrawKeyHash> overflowBuckets;
            std::unordered_map<GLuint, uint32_t> dynVboIdxOverflow;
        };

        template <typename T>
        static inline void EnsureFlat(std::vector<T>& v, uint32_t id)
        {
            if (id >= v.size()) [[unlikely]]
            {
                size_t sz = v.empty() ? 1024u : v.size();
                while (sz <= id) sz <<= 1;
                if (sz > kFlatIdCap) sz = kFlatIdCap;
                v.resize(sz);
            }
        }

        static inline void ClearArena(FrameArena& a)
        {
            a.draws.clear();
            if (++a.gen == 0)
            {
                a.gen = 1;
                for (auto& s : a.dlBuckets) s.gen = 0;
                for (auto& s : a.vboBuckets) s.gen = 0;
                for (auto& s : a.dynEboBuckets) s.gen = 0;
                for (auto& s : a.dynVboIdx) s.gen = 0;
            }
            if (!a.overflowBuckets.empty()) a.overflowBuckets.clear();
            if (!a.dynVboIdxOverflow.empty()) a.dynVboIdxOverflow.clear();
        }

        static inline void LinkIntoSlot(BucketSlot& slot, uint32_t gen, int32_t drawIdx, std::vector<TrackedDraw>& draws) noexcept
        {
            if (slot.gen != gen)
            {
                slot.gen = gen;
                slot.head = drawIdx;
                slot.tail = drawIdx;
            }
            else
            {
                draws[static_cast<size_t>(slot.tail)].nextInBucket = drawIdx;
                slot.tail = drawIdx;
            }
        }

        static inline void AppendToArenaBucket(FrameArena& a, const DrawKey& key, int32_t drawIdx)
        {
            if (key.idA < kFlatIdCap)
            {
                if (key.kind == 1)
                {
                    EnsureFlat(a.dlBuckets, key.idA);
                    LinkIntoSlot(a.dlBuckets[key.idA], a.gen, drawIdx, a.draws);
                }
                else if (key.kind == 0)
                {
                    EnsureFlat(a.vboBuckets, key.idA);
                    LinkIntoSlot(a.vboBuckets[key.idA], a.gen, drawIdx, a.draws);
                }
                else
                {
                    EnsureFlat(a.dynEboBuckets, key.idA);
                    LinkIntoSlot(a.dynEboBuckets[key.idA], a.gen, drawIdx, a.draws);
                }
            }
            else
            {
                LinkIntoSlot(a.overflowBuckets[key], a.gen, drawIdx, a.draws);
            }
        }

        static inline BucketSlot* FindArenaBucket(FrameArena& a, const DrawKey& key) noexcept
        {
            if (key.idA < kFlatIdCap)
            {
                if (key.kind == 1)
                    return (key.idA < a.dlBuckets.size()) ? &a.dlBuckets[key.idA] : nullptr;
                if (key.kind == 0)
                    return (key.idA < a.vboBuckets.size()) ? &a.vboBuckets[key.idA] : nullptr;
                return (key.idA < a.dynEboBuckets.size()) ? &a.dynEboBuckets[key.idA] : nullptr;
            }
            if (a.overflowBuckets.empty()) return nullptr;
            auto it = a.overflowBuckets.find(key);
            return (it != a.overflowBuckets.end()) ? &it->second : nullptr;
        }

        static inline void RecordDynVboDrawIdx(FrameArena& a, GLuint vbo, uint32_t drawIdx)
        {
            if (vbo < kFlatIdCap)
            {
                EnsureFlat(a.dynVboIdx, vbo);
                a.dynVboIdx[vbo] = { a.gen, drawIdx };
            }
            else
            {
                a.dynVboIdxOverflow[vbo] = drawIdx;
            }
        }

        static inline bool FindDynVboDrawIdx(const FrameArena& a, GLuint vbo, uint32_t& outIdx) noexcept
        {
            if (vbo < kFlatIdCap)
            {
                if (vbo < a.dynVboIdx.size() && a.dynVboIdx[vbo].gen == a.gen)
                {
                    outIdx = a.dynVboIdx[vbo].drawIdx;
                    return true;
                }
                return false;
            }
            if (a.dynVboIdxOverflow.empty()) return false;
            auto it = a.dynVboIdxOverflow.find(vbo);
            if (it == a.dynVboIdxOverflow.end()) return false;
            outIdx = it->second;
            return true;
        }

        inline DynBufferInfo* FindDynBuf(GLuint id) noexcept
        {
            if (id == 0) return nullptr;
            if (id < kFlatIdCap)
                return (id < dynBufsFlat_.size() && dynBufsFlat_[id].active) ? &dynBufsFlat_[id] : nullptr;
            if (dynBufsOverflow_.empty()) return nullptr;
            auto it = dynBufsOverflow_.find(id);
            return (it != dynBufsOverflow_.end()) ? &it->second : nullptr;
        }

        inline DynBufferInfo& EnsureDynBuf(GLuint id)
        {
            if (id < kFlatIdCap)
            {
                EnsureFlat(dynBufsFlat_, id);
                dynBufsFlat_[id].active = true;
                return dynBufsFlat_[id];
            }
            DynBufferInfo& info = dynBufsOverflow_[id];
            info.active = true;
            return info;
        }

        inline void UpdateCurPosEpsSq() noexcept
        {
            const double maxCoord = std::max({
                std::fabs(curInvView_.m[9]),
                std::fabs(curInvView_.m[10]),
                std::fabs(curInvView_.m[11])
            });
            const double posEps = std::max(0.02, 4.0 * maxCoord * 1.1920929e-7);
            curPosEpsSq_ = posEps * posEps;
        }

        void ClearColor2Sentinel(const GlApi& gl) noexcept
        {
            if (!gl.glClearBufferfv) return;
            const bool needUnmask = !color2MaskKnown_ || !color2Mask_;
            if (needUnmask && gl.glColorMaski)
                gl.glColorMaski(2, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

            const GLfloat sentinel[4] = { kSentinelMv, 0.0f, 0.0f, 0.0f };
            const bool scissorSubrect = (clearW_ > 0 && clearH_ > 0 && (clearW_ < velW_ || clearH_ < velH_) && gl.glScissor != nullptr);
            if (scissorSubrect)
            {
                if (!scissorEnabled_) gl.glEnable(kGlScissorTest);
                gl.glScissor(0, 0, clearW_, clearH_);
                gl.glClearBufferfv(kGlColor, 2, sentinel);
                if (appScissorValid_)
                    gl.glScissor(appScissor_[0], appScissor_[1], appScissor_[2], appScissor_[3]);
                else
                    gl.glScissor(0, 0, velW_, velH_);
                if (!scissorEnabled_) gl.glDisable(kGlScissorTest);
            }
            else
            {
                if (scissorEnabled_) gl.glDisable(kGlScissorTest);
                gl.glClearBufferfv(kGlColor, 2, sentinel);
                if (scissorEnabled_) gl.glEnable(kGlScissorTest);
            }

            if (needUnmask && gl.glColorMaski)
            {
                const GLboolean b = color2Mask_ ? GL_TRUE : GL_FALSE;
                gl.glColorMaski(2, b, b, b, b);
            }
        }

        uint64_t frameIdx_ = 1;

        // GL_MODELVIEW affine matrix stack (inline, zero heap allocations)
        GLenum matrixMode_ = kGlModelview;
        Mat3x4d mvStack_[kMaxMatrixStack]{};
        int mvDepth_ = 0;

        // Buffer / vertex pointer / GL state
        GLuint boundArrayBuf_ = 0;
        GLuint boundElemBuf_ = 0;
        GLuint vpVbo_ = 0;
        GLint  vpSize_ = 0;
        GLenum vpType_ = 0;
        GLsizei vpStride_ = 0;
        uintptr_t vpOffset_ = 0;
        bool blendEnabled_ = false;
        bool blend2Enabled_ = true;
        bool scissorEnabled_ = false;
        bool appScissorValid_ = false;
        GLint appScissor_[4]{ 0, 0, 0, 0 };
        bool depthWriteEnabled_ = true;
        bool appColorMaskAny_ = true;
        bool color2Mask_ = true;
        bool color2MaskKnown_ = false;

        // Current & previous camera state
        bool haveCurView_ = false;
        bool haveCurInvView_ = false;
        bool haveCurProj_ = false;
        bool haveCurFpProj_ = false;
        bool curModelValid_ = false;
        Mat3x4d curView_ = Mat3x4d::Identity();
        Mat3x4d curInvView_ = Mat3x4d::Identity();
        Mat3x4d curModel_ = Mat3x4d::Identity();
        Mat4d curProj_ = Mat4d::Identity();
        Mat4d curFpProj_ = Mat4d::Identity();
        double curPosEpsSq_ = 0.02 * 0.02;

        bool havePrevCamera_ = false;
        bool havePrevFpProj_ = false;
        Mat3x4d prevView_ = Mat3x4d::Identity();
        Mat4d prevProj_ = Mat4d::Identity();
        Mat4d prevFpProj_ = Mat4d::Identity();
        Mat4d prevViewProj_ = Mat4d::Identity();
        bool havePrevEye_ = false;
        double prevEye_[3]{};
        bool prevIsInterior_ = false;

        // MRT-3 velocity target state
        GLuint velTex_ = 0;
        GLuint velMsaaRbo_ = 0;
        GLuint velResolveSrcFbo_ = 0;
        GLuint velResolveDstFbo_ = 0;
        int velW_ = 0;
        int velH_ = 0;
        int clearW_ = 0;
        int clearH_ = 0;
        int velSamples_ = 0;
        static constexpr int kMaxAttachedMainFbos = 4;
        GLuint attachedMainFbos_[kMaxAttachedMainFbos]{};
        int attachedMainSamples_[kMaxAttachedMainFbos]{};
        int attachedMainFboCursor_ = 0;
        GLuint attachedFpFbo_ = 0;
        int attachedFpSamples_ = 0;
        GLuint boundAttachedFbo_ = 0;
        GLuint failedAttachFbo_ = 0;
        bool c2AttachedOnBoundFbo_ = false;
        bool drawBuffersHasC2_ = false;
        bool boundFboIsFirstPerson_ = false;
        bool clearedThisFrame_ = false;
        bool wroteAnyObjMvThisFrame_ = false;

        // Flat direct-indexed dynamic VBO table & double-buffered submission-order arenas
        std::vector<DynBufferInfo> dynBufsFlat_;
        std::unordered_map<GLuint, DynBufferInfo> dynBufsOverflow_;
        FrameArena arena_[2];
        int curArena_ = 0;

        uint32_t statsRigidMovingThisFrame_ = 0;
        uint32_t statsSkinnedMovingThisFrame_ = 0;
        uint32_t lastFrameRigidMoving_ = 0;
        uint32_t lastFrameSkinnedMoving_ = 0;
    };
}
