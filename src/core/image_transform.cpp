#include "core/image_transform.h"

namespace yj {

void ImageTransform::normalize()
{
    rotation %= 360;
    if (rotation < 0)
        rotation += 360;
    // 只认直角。非法值（比如 45）当 0 —— 宁可"不转"，也不要悄悄转一个别角度出来。
    if (rotation != 0 && rotation != 90 && rotation != 180 && rotation != 270)
        rotation = 0;
}

void ImageTransform::outputSize(int w, int h, int* ow, int* oh) const
{
    const bool swap = (rotation == 90 || rotation == 270);
    if (ow) *ow = swap ? h : w;
    if (oh) *oh = swap ? w : h;
}

void ImageTransform::apply(const cv::Mat& src, cv::Mat& dst) const
{
    if (src.empty())
    {
        dst.release();
        return;
    }

    // 恒等：浅引用，**一个像素都不碰**。这是"没开变换就不付任何代价"的那条路。
    if (isIdentity())
    {
        dst = src;
        return;
    }

    cv::Mat cur;   // 镜像后的中间结果（可能为空 = 还没镜像过）
    const cv::Mat* in = &src;

    // ---- 1) 先镜像 ----
    if (mirrorH || mirrorV)
    {
        // flip code：0 = 绕 x 轴（上下翻）、1 = 绕 y 轴（左右翻）、-1 = 两个都翻
        const int code = (mirrorH && mirrorV) ? -1 : (mirrorH ? 1 : 0);
        cv::flip(*in, cur, code);
        in = &cur;
    }

    // ---- 2) 再旋转 ----
    if (rotation == 0)
    {
        dst = cur;   // 只镜像了；cur 非空（上面刚判过 mirror 至少一个为真）
        return;
    }

    cv::Mat rot;
    switch (rotation)
    {
    case 90:  cv::rotate(*in, rot, cv::ROTATE_90_CLOCKWISE);        break;
    case 180: cv::rotate(*in, rot, cv::ROTATE_180);                 break;
    case 270: cv::rotate(*in, rot, cv::ROTATE_90_COUNTERCLOCKWISE); break;
    default:  rot = *in;                                            break;  // normalize 后到不了
    }
    dst = rot;
}

} // namespace yj
