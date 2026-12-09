#pragma once

#include <windows.h>
#include <GL/gl.h>

#include <cstddef>

#include <opencv2/core.hpp>

#include "imgui.h"

namespace yj {

// 每路一个 GL 纹理槽。两条上传路径：
//
//   PBO 路径（首选）：CPU 写进 PBO，再让驱动从 PBO DMA 到纹理。
//     好处是上传不再要求 CPU 同步等驱动 —— 少了每帧一次的全屏拷贝停顿。
//   CPU 直传（回退）：PBO 扩展取不到时用 glTexSubImage2D 从内存直接传。
//
// 再往上一层的零拷贝（CUDA-OpenGL interop，推理结果直接留在显存给 GL 用）
// 要等第二期接 GPU 推理时再做，那时候帧根本不用回主机内存。
//
// 注意：必须在 GL 上下文当前的情况下调用 upload()。
class TextureSlot {
public:
    TextureSlot() = default;
    ~TextureSlot();

    TextureSlot(const TextureSlot&)            = delete;
    TextureSlot& operator=(const TextureSlot&) = delete;

    // 返回可直接给 ImGui::Image / AddImage 的纹理 id；数据为空时返回 0。
    ImTextureID upload(const cv::Mat& bgr);

    int  width()  const { return w_; }
    int  height() const { return h_; }
    bool valid()  const { return tex_ != 0; }

    // 当前走的是哪条路径（给界面显示"硬件加速是否生效"）
    static bool pboAvailable();
    bool        usingPbo() const { return usingPbo_; }

private:
    void release();

    GLuint tex_  = 0;
    GLuint pbo_  = 0;
    int    w_    = 0;
    int    h_    = 0;
    // 通道数也要记：纹理的**内部格式**由它决定（1 通道 LUMINANCE / 3 通道 RGB）。
    // 只比宽高的话，同一路先来三通道、后来变单通道（或反过来）而宽高不变时，
    // 纹理会留着上一次的内部格式，上传格式却变了 —— 轻则颜色不对，重则整片错乱。
    int    ch_   = 0;
    std::ptrdiff_t pboCap_ = 0;  // PBO 已分配的字节数（GLsizeiptr 在 GL1.1 头里没有）
    bool   usingPbo_ = false;
};

} // namespace yj
