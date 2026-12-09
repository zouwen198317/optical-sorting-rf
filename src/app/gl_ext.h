#pragma once

#include <windows.h>
#include <GL/gl.h>

#include <cstddef>

namespace yj {
namespace glx {

// <GL/gl.h> 只到 OpenGL 1.1，PBO 要 1.5。这里用 wglGetProcAddress 把需要的
// 几个函数取回来，避免为了 PBO 拖进 GLEW/GLAD 一整套。
//
// 取不到也没关系：调用方会退回「CPU 直传」路径，只是少了 DMA 的收益，功能不受影响。

#ifndef GL_ARRAY_BUFFER
#define GL_ARRAY_BUFFER 0x8892
#endif
#ifndef GL_PIXEL_UNPACK_BUFFER
#define GL_PIXEL_UNPACK_BUFFER 0x88EC
#endif
#ifndef GL_STREAM_DRAW
#define GL_STREAM_DRAW 0x88E0
#endif
#ifndef GL_BGR_EXT
#define GL_BGR_EXT 0x80E0
#endif
// OpenGL 1.2。比 GL_CLAMP 好在：坐标超出 [0,1] 时**夹到边缘像素**，
// 而 GL_CLAMP 在有些驱动上会去混边框色（默认透明黑），边缘会发暗。
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#ifndef GL_LUMINANCE
#define GL_LUMINANCE 0x1909
#endif

struct GlExt {
    bool ok = false;

    void(APIENTRY *GenBuffers)(GLsizei, GLuint*)                              = nullptr;
    void(APIENTRY *DeleteBuffers)(GLsizei, const GLuint*)                     = nullptr;
    void(APIENTRY *BindBuffer)(GLenum, GLuint)                                = nullptr;
    void(APIENTRY *BufferData)(GLenum, std::ptrdiff_t, const void*, GLenum)   = nullptr;
    void(APIENTRY *BufferSubData)(GLenum, std::ptrdiff_t, std::ptrdiff_t, const void*) = nullptr;
};

// 需要在 GL 上下文已 current 之后调用（首次调用会自动加载）
GlExt& ext();

} // namespace glx
} // namespace yj
