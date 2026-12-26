#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <GL/gl.h>
#include <cstdint>
#include <cstddef>

using GLchar = char;
using GLsizeiptr = std::ptrdiff_t;
using GLuint64 = std::uint64_t;

#ifndef GL_VIEWPORT
#define GL_VIEWPORT                       0x0BA2
#endif
#ifndef GL_LIST_INDEX
#define GL_LIST_INDEX                     0x0B33
#endif

#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER                    0x8D40
#define GL_READ_FRAMEBUFFER               0x8CA8
#define GL_DRAW_FRAMEBUFFER               0x8CA9
#define GL_FRAMEBUFFER_BINDING            0x8CA6
#define GL_DRAW_FRAMEBUFFER_BINDING       0x8CA6
#define GL_READ_FRAMEBUFFER_BINDING       0x8CAA
#define GL_RENDERBUFFER                   0x8D41
#define GL_RENDERBUFFER_BINDING           0x8CA7
#define GL_RENDERBUFFER_WIDTH             0x8D42
#define GL_RENDERBUFFER_HEIGHT            0x8D43
#define GL_RENDERBUFFER_SAMPLES           0x8CAB
#define GL_COLOR_ATTACHMENT0              0x8CE0
#define GL_COLOR_ATTACHMENT1              0x8CE1
#define GL_DEPTH_ATTACHMENT               0x8D00
#define GL_CURRENT_PROGRAM                0x8B8D
#define GL_DEPTH_STENCIL_ATTACHMENT       0x821A
#define GL_DEPTH24_STENCIL8               0x88F0
#define GL_FRAMEBUFFER_COMPLETE           0x8CD5
#define GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE 0x8CD0
#define GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME 0x8CD1
#define GL_TEXTURE_2D_MULTISAMPLE         0x9100
#define GL_TEXTURE_BINDING_2D_MULTISAMPLE 0x9104
#define GL_TEXTURE_WIDTH                  0x1000
#define GL_TEXTURE_HEIGHT                 0x1001
#define GL_TEXTURE_SAMPLES                0x9106
#endif

#ifndef GL_RGBA16F
#define GL_RGBA16F                        0x881A
#define GL_RGB16F                         0x881B
#define GL_R32F                           0x822E
#define GL_RG16F                          0x822F
#define GL_RGBA32F                        0x8814
#define GL_HALF_FLOAT                     0x140B
#define GL_CLAMP_TO_EDGE                  0x812F
#define GL_SRGB8_ALPHA8                   0x8C43
#define GL_TEXTURE0                       0x84C0
#define GL_ACTIVE_TEXTURE                 0x84E0
#define GL_TEXTURE_BINDING_2D             0x8069
#endif

#ifndef GL_PIXEL_PACK_BUFFER
#define GL_PIXEL_PACK_BUFFER              0x88EB
#define GL_PIXEL_PACK_BUFFER_BINDING      0x88ED
#define GL_STREAM_READ                    0x88E1
#define GL_MAP_READ_BIT                   0x0001
#endif

#ifndef GL_BLEND_SRC_RGB
#define GL_BLEND_SRC_RGB                  0x80C9
#define GL_BLEND_DST_RGB                  0x80C8
#define GL_BLEND_SRC_ALPHA                0x80CB
#define GL_BLEND_DST_ALPHA                0x80CA
#endif

#ifndef GL_DEVICE_LUID_EXT
#define GL_DEVICE_LUID_EXT                0x9599
#define GL_LUID_SIZE_EXT                  8
#define GL_HANDLE_TYPE_D3D12_RESOURCE_EXT 0x958A
#define GL_HANDLE_TYPE_D3D11_IMAGE_EXT    0x958B
#define GL_DEDICATED_MEMORY_OBJECT_EXT    0x9581
#define GL_TILING_TYPES_EXT               0x9583
#define GL_OPTIMAL_TILING_EXT             0x9584
#define GL_TEXTURE_TILING_EXT             0x9580
#endif

#ifndef GL_HANDLE_TYPE_D3D12_FENCE_EXT
#define GL_HANDLE_TYPE_D3D12_FENCE_EXT    0x9594
#define GL_D3D12_FENCE_VALUE_EXT          0x9595
#define GL_LAYOUT_GENERAL_EXT             0x958D
#endif

#ifndef GL_TEXTURE_INTERNAL_FORMAT
#define GL_TEXTURE_INTERNAL_FORMAT        0x1003
#endif
#ifndef GL_DEPTH_COMPONENT
#define GL_DEPTH_COMPONENT                0x1902
#endif
#ifndef GL_DEPTH_STENCIL
#define GL_DEPTH_STENCIL                  0x84F9
#endif
#ifndef GL_UNSIGNED_INT_24_8
#define GL_UNSIGNED_INT_24_8              0x84FA
#endif
#ifndef GL_DEPTH_COMPONENT32F
#define GL_DEPTH_COMPONENT32F             0x8CAC
#endif
#ifndef GL_DEPTH32F_STENCIL8
#define GL_DEPTH32F_STENCIL8              0x8CAD
#endif
#ifndef GL_FLOAT_32_UNSIGNED_INT_24_8_REV
#define GL_FLOAT_32_UNSIGNED_INT_24_8_REV 0x8DAD
#endif

using PFNGLACTIVETEXTUREPROC = void(APIENTRY*)(GLenum texture);
using PFNGLGENFRAMEBUFFERSPROC = void(APIENTRY*)(GLsizei n, GLuint* framebuffers);
using PFNGLDELETEFRAMEBUFFERSPROC = void(APIENTRY*)(GLsizei n, const GLuint* framebuffers);
using PFNGLBINDFRAMEBUFFERPROC = void(APIENTRY*)(GLenum target, GLuint framebuffer);
using PFNGLFRAMEBUFFERTEXTURE2DPROC = void(APIENTRY*)(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level);
using PFNGLFRAMEBUFFERRENDERBUFFERPROC = void(APIENTRY*)(GLenum target, GLenum attachment, GLenum renderbuffertarget, GLuint renderbuffer);
using PFNGLCHECKFRAMEBUFFERSTATUSPROC = GLenum(APIENTRY*)(GLenum target);
using PFNGLGETFRAMEBUFFERATTACHMENTPARAMETERIVPROC = void(APIENTRY*)(GLenum target, GLenum attachment, GLenum pname, GLint* params);
using PFNGLDRAWBUFFERSPROC = void(APIENTRY*)(GLsizei n, const GLenum* bufs);
using PFNGLBLITFRAMEBUFFERPROC = void(APIENTRY*)(GLint srcX0, GLint srcY0, GLint srcX1, GLint srcY1, GLint dstX0, GLint dstY0, GLint dstX1, GLint dstY1, GLbitfield mask, GLenum filter);

using PFNGLGENRENDERBUFFERSPROC = void(APIENTRY*)(GLsizei n, GLuint* renderbuffers);
using PFNGLDELETERENDERBUFFERSPROC = void(APIENTRY*)(GLsizei n, const GLuint* renderbuffers);
using PFNGLBINDRENDERBUFFERPROC = void(APIENTRY*)(GLenum target, GLuint renderbuffer);
using PFNGLRENDERBUFFERSTORAGEPROC = void(APIENTRY*)(GLenum target, GLenum internalformat, GLsizei width, GLsizei height);
using PFNGLGETRENDERBUFFERPARAMETERIVPROC = void(APIENTRY*)(GLenum target, GLenum pname, GLint* params);

using PFNGLGENBUFFERSPROC = void(APIENTRY*)(GLsizei n, GLuint* buffers);
using PFNGLDELETEBUFFERSPROC = void(APIENTRY*)(GLsizei n, const GLuint* buffers);
using PFNGLBINDBUFFERPROC = void(APIENTRY*)(GLenum target, GLuint buffer);
using PFNGLBUFFERDATAPROC = void(APIENTRY*)(GLenum target, GLsizeiptr size, const void* data, GLenum usage);
using PFNGLMAPBUFFERRANGEPROC = void*(APIENTRY*)(GLenum target, GLsizeiptr offset, GLsizeiptr length, GLbitfield access);
using PFNGLUNMAPBUFFERPROC = GLboolean(APIENTRY*)(GLenum target);

using PFNGLBLENDFUNCSEPARATEPROC = void(APIENTRY*)(GLenum sfactorRGB, GLenum dfactorRGB, GLenum sfactorAlpha, GLenum dfactorAlpha);
using PFNGLGETUNIFORMLOCATIONPROC = GLint(APIENTRY*)(GLuint program, const GLchar* name);
using PFNGLGETUNIFORMIVPROC = void(APIENTRY*)(GLuint program, GLint location, GLint* params);
using PFNGLUNIFORM1FPROC = void(APIENTRY*)(GLint location, GLfloat v0);
using PFNGLUNIFORM2FPROC = void(APIENTRY*)(GLint location, GLfloat v0, GLfloat v1);

using PFNGLGETUNSIGNEDBYTEVEXTPROC = void(APIENTRY*)(GLenum pname, GLubyte* data);
using PFNGLCREATEMEMORYOBJECTSEXTPROC = void(APIENTRY*)(GLsizei n, GLuint* memoryObjects);
using PFNGLDELETEMEMORYOBJECTSEXTPROC = void(APIENTRY*)(GLsizei n, const GLuint* memoryObjects);
using PFNGLIMPORTMEMORYWIN32HANDLEEXTPROC = void(APIENTRY*)(GLuint memory, GLuint64 size, GLenum handleType, void* handle);
using PFNGLTEXSTORAGEMEM2DEXTPROC = void(APIENTRY*)(GLuint target, GLsizei levels, GLenum internalFormat, GLsizei width, GLsizei height, GLuint memory, GLuint64 offset);
using PFNGLMEMORYOBJECTPARAMETERIVEXTPROC = void(APIENTRY*)(GLuint memoryObject, GLenum pname, const GLint* params);

using PFNGLGENSEMAPHORESEXTPROC = void(APIENTRY*)(GLsizei n, GLuint* semaphores);
using PFNGLDELETESEMAPHORESEXTPROC = void(APIENTRY*)(GLsizei n, const GLuint* semaphores);
using PFNGLIMPORTSEMAPHOREWIN32HANDLEEXTPROC = void(APIENTRY*)(GLuint semaphore, GLenum handleType, HANDLE handle);
using PFNGLSEMAPHOREPARAMETERUI64VEXTPROC = void(APIENTRY*)(GLuint semaphore, GLenum pname, const GLuint64* params);
using PFNGLSIGNALSEMAPHOREEXTPROC = void(APIENTRY*)(GLuint semaphore, GLuint numBufferBarriers, const GLuint* buffers, GLuint numTextureBarriers, const GLuint* textures, const GLenum* dstLayouts);
using PFNGLWAITSEMAPHOREEXTPROC = void(APIENTRY*)(GLuint semaphore, GLuint numBufferBarriers, const GLuint* buffers, GLuint numTextureBarriers, const GLuint* textures, const GLenum* srcLayouts);
