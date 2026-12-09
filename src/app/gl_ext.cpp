#include "app/gl_ext.h"

namespace yj {
namespace glx {

namespace {

template <typename Fn>
bool loadOne(Fn& fn, const char* name)
{
    fn = reinterpret_cast<Fn>(wglGetProcAddress(name));
    return fn != nullptr;
}

} // namespace

GlExt& ext()
{
    static GlExt e = [] {
        GlExt x;
        bool ok = true;
        ok &= loadOne(x.GenBuffers,    "glGenBuffers");
        ok &= loadOne(x.DeleteBuffers, "glDeleteBuffers");
        ok &= loadOne(x.BindBuffer,    "glBindBuffer");
        ok &= loadOne(x.BufferData,    "glBufferData");
        ok &= loadOne(x.BufferSubData, "glBufferSubData");
        x.ok = ok;
        return x;
    }();
    return e;
}

} // namespace glx
} // namespace yj
