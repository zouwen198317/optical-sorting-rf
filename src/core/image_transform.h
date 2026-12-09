#pragma once

#include <opencv2/core.hpp>

namespace yj {

// 相机的图像变换：旋转（顺时针 0/90/180/270 度）+ 左右/上下镜像。
//
// ★★ **顺序钉死：先镜像，再旋转。**
//   顺序不同结果不同 —— 90° 旋转下"先左右镜像"和"后左右镜像"差 180°。
//   所以全工程只能有这一个约定，并由 tests/test_core.cpp 钉住。
//
// ★ 为什么收成一个类型，而不是散在三个 int 里：
//   "输出多大""某个点变换后到哪儿"这两件事必须**只有一处定义**。
//   一旦显示、算法、ROI 三边各算各的，迟早对不上 ——
//   这个工程已经有坐标系来源的旧账（见 docs 里 gap12）。
//
// ★ 它做在**像素层**（CameraPipeline::onRawFrame 里、写显示槽之前），
//   这样显示槽与算法槽拿到的是**同一张**变换后的图。
//   只改显示（比如用 UV 翻转）会变成"画面转了、判定没转"。
struct ImageTransform {
    int  rotation = 0;      // 顺时针，只认 0 / 90 / 180 / 270
    bool mirrorH  = false;  // 左右镜像（绕竖轴翻）
    bool mirrorV  = false;  // 上下镜像（绕横轴翻）

    bool isIdentity() const { return rotation == 0 && !mirrorH && !mirrorV; }

    // 把 rotation 收进 {0,90,180,270}。**非法值一律当 0**，不静默乱转。
    void normalize();

    // 变换后的尺寸。90/270 时宽高互换。
    void outputSize(int w, int h, int* ow, int* oh) const;

    // 变换一帧到 dst。
    // ★ isIdentity() 时 dst 只是 src 的**浅引用**（共享像素、零拷贝）；
    //   调用方若需要独立内存请自己 clone。
    void apply(const cv::Mat& src, cv::Mat& dst) const;

    bool operator==(const ImageTransform& o) const
    {
        return rotation == o.rotation && mirrorH == o.mirrorH && mirrorV == o.mirrorV;
    }
    bool operator!=(const ImageTransform& o) const { return !(*this == o); }
};

} // namespace yj
