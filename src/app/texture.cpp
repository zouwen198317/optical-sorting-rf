#include "app/texture.h"

#include "app/gl_ext.h"

namespace yj {

TextureSlot::~TextureSlot()
{
    release();
}

void TextureSlot::release()
{
    if (pbo_ != 0 && glx::ext().ok)
    {
        glx::ext().DeleteBuffers(1, &pbo_);
    }
    pbo_ = 0;
    pboCap_ = 0;

    if (tex_ != 0)
    {
        glDeleteTextures(1, &tex_);
        tex_ = 0;
    }
    w_ = h_ = 0;
}

bool TextureSlot::pboAvailable()
{
    return glx::ext().ok;
}

ImTextureID TextureSlot::upload(const cv::Mat& bgr)
{
    // ★★ 单通道（Mono8）也要收！
    //
    //   现场的海康相机输出的是 **Mono8**（黑白传感器，2448x2048 CV_8UC1），
    //   而这里原来写的是 `type() != CV_8UC3 → return 0` —— 于是**每一帧都被拒绝**，
    //   画面永远是黑的（只有网格）。2026-09-12 用户报的"ccd1 画布全黑"就是这个：
    //   相机开着、帧也收到并进了流水线，就是**卡在纹理上传这一步**。
    //
    //   母工程那边 Mono8 是**原样保留 CV_8UC1**（haik_huay_cam.cpp 的 Mono8 分支），
    //   由 Qt 的显示层认灰度图。我们这里对等地让 GL 用 LUMINANCE 上传，
    //   同样保持原始格式、不额外做一次 cvtColor（那是每帧一次全图拷贝）。
    if (bgr.empty())
        return 0;
    const int ch = bgr.channels();
    if (ch != 1 && ch != 3)
        return 0;

    // 单通道走 LUMINANCE（渲染出来就是灰度），三通道走 BGR
    const GLint  intFmt = (ch == 1) ? GL_LUMINANCE : GL_RGB;
    const GLenum extFmt = (ch == 1) ? GL_LUMINANCE : GL_BGR_EXT;

    const glx::GlExt& g = glx::ext();
    usingPbo_ = g.ok;

    if (tex_ == 0)
    {
        glGenTextures(1, &tex_);
        glBindTexture(GL_TEXTURE_2D, tex_);

        // ★★ 保真：放大用 NEAREST，**不做插值**。
        //
        //   用户 2026-09-12（工业视觉的硬要求）：「要保证图像保真，不能做任何优化」。
        //   原来放大/缩小都是 GL_LINEAR —— 放大时 GPU 会在像素之间**插值**，
        //   放大倍数是整数时也一样（只要不是精确 1:1 就会采到子像素位置）。
        //   对测量/找缺陷来说，屏幕上看到的就不是传感器的原始像素值了：
        //   一条 1 像素宽的划痕会被插值摊成灰蒙蒙的 2~3 像素。
        //   改成 NEAREST：一个图像像素对应屏幕上的一块**纯色方块**，
        //   看到的颜色就是原始灰度值本身。
        //
        //   ⚠ 缩小时仍用 LINEAR，这是**故意**的、不是漏改：
        //     缩小用 NEAREST 等于"隔几个像素挑一个丢掉"，细划痕/针孔会**整条消失**
        //     或随平移闪烁 —— 那对检测是更危险的事（漏检）。
        //     LINEAR 至少在缩小时把落在同一屏幕像素上的原始像素平均了一下，
        //     内容是"变淡"而不是"没了"。要改成 NEAREST 说一声，一行的事。
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        // ★ 用 CLAMP_TO_EDGE，不用老的 GL_CLAMP。
        //   老的 GL_CLAMP 在坐标超出 [0,1] 时，有些驱动会去混"边框色"
        //   （我们没设边框，默认是透明黑）—— 边缘会发暗、发脏。
        //   CLAMP_TO_EDGE 就是老老实实夹到边缘像素，行为确定。
        //   （调用方现在也不会再喂超出 [0,1] 的 UV 了，见 run_page.cpp 的画布绘制；
        //     这里是第二道保险。）
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    }
    else
    {
        glBindTexture(GL_TEXTURE_2D, tex_);
    }

    const bool sizeChanged = (bgr.cols != w_ || bgr.rows != h_ || ch != ch_);
    if (sizeChanged)
    {
        w_ = bgr.cols;
        h_ = bgr.rows;
        ch_ = ch;
        // 尺寸变了只分配显存，不传数据（数据下面统一走上传路径）
        glTexImage2D(GL_TEXTURE_2D, 0, intFmt, w_, h_, 0, extFmt, GL_UNSIGNED_BYTE, nullptr);
    }

    const std::ptrdiff_t bytes = static_cast<std::ptrdiff_t>(bgr.total() * bgr.elemSize());

    // ★ 保真：非连续内存（ROI 视图 / 带步长）不能当"整块连续"喂。
    //   PBO 那条路是 memcpy 一整块，喂进去会**整体错行**；
    //   CPU 直传那条路 GL 默认也按连续读。两种都**不报错、只是图不对**。
    //   这里把"每行真实跨度"显式告诉 GL（GL_UNPACK_ROW_LENGTH，GL1.1 就有），
    //   结果与连续内存完全等价。
    //   现在喂进来的都是 clone() 出来的连续图，这条是保险 ——
    //   将来算法把结果画回图里、或传 ROI 视图时，不会静默出错图。
    const bool  cont  = bgr.isContinuous();
    const GLint rowPx = static_cast<GLint>(bgr.step / bgr.elemSize());
    if (!cont)
    {
        glPixelStorei(GL_UNPACK_ROW_LENGTH, rowPx);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    }

    if (g.ok && cont)
    {
        if (pbo_ == 0)
            g.GenBuffers(1, &pbo_);

        g.BindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo_);

        // 每帧「孤儿化」：重新分配同样大小的存储。
        // 这样驱动不会去等上一帧那次还没做完的 DMA —— 否则就成了隐式同步，
        // PBO 的意义（不阻塞 CPU）也就没了。
        g.BufferData(GL_PIXEL_UNPACK_BUFFER, bytes, nullptr, GL_STREAM_DRAW);
        pboCap_ = bytes;

        g.BufferSubData(GL_PIXEL_UNPACK_BUFFER, 0, bytes, bgr.data);

        glBindTexture(GL_TEXTURE_2D, tex_);
        // 最后一个参数是 PBO 内偏移：0 表示"从当前绑定的 PBO 里传"
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w_, h_, extFmt, GL_UNSIGNED_BYTE,
                        reinterpret_cast<const void*>(0));

        g.BindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    }
    else
    {
        // 回退：CPU 直传
        glBindTexture(GL_TEXTURE_2D, tex_);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w_, h_, extFmt, GL_UNSIGNED_BYTE,
                        bgr.data);
    }

    // 恢复默认，免得这一段影响后续别的上传（GL 的像素存储状态是全局的）
    if (!cont)
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);

    return static_cast<ImTextureID>(tex_);
}

} // namespace yj
