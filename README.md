# 光学筛选机视觉筛选系统

**东莞市元井智能科技** · 玻璃转盘机筛选系统

本项目用于转盘式光学筛选设备。这套系统已在几十个光学筛选项目中实际应用。在物料经过各工位时，系统触发工业相机采图，使用 RF-DETR 做目标检测，将各工位结果按件号归总，再由运控板卡按配置执行分选。参考处理速度为 **每分钟 600 件以内**，实际速度取决于图像分辨率、显卡性能、相机路数和工位节拍。

## 功能与适配范围

- **检测与显卡**：使用 RF-DETR 和 NVIDIA TensorRT。推理引擎提供 CUDA 设备选择接口，当前应用固定使用 CUDA 逻辑设备 `0`。多卡机器可以运行，应用级的多卡并行分配待接入。
- **工业相机**：已接入海康机器人（MVS）、度申（DVP2）和迈德微视（MindVision）。具体机型、触发方式和像素格式以对应 SDK 和实机验证为准。大恒（Galaxy）后端待接入此 RF 工程。
- **运动控制**：对接摩升泰 3400 系列板卡的 MCF 网络接口。运控子进程负责相机触发、结果队列和吹气分选。界面可查看相机 FIFO 序号、归总号与板卡件号、通信统计和运行报警。
- **操作界面**：Windows 桌面界面使用 Dear ImGui（Win32 / OpenGL3），通过 ImPlot 展示结果统计。

## 构建依赖

使用 Windows x64、Visual Studio 2019 的 C++ 桌面开发工具、C++17 和 CMake 3.16 或以上版本。CUDA、TensorRT、OpenCV、相机和运控 SDK 由使用者从各厂商获取，依赖文件存放在本地。

| 依赖 | 参考版本或接口 | CMake 参数 |
| --- | --- | --- |
| Dear ImGui | `v1.92.9b-docking` | `YJ_THIRDPARTY` 下的 `imgui` |
| ImPlot | `v1.1`（生产工程使用 `1.1 WIP`） | `YJ_THIRDPARTY` 下的 `implot` |
| tinyxml2 | `9.0.0` | `YJ_THIRDPARTY` 下的 `tinyxml2` |
| OpenCV | `3.4.12`，Windows x64 `opencv_world3412.lib` 和 `opencv_world3412.dll` | `OPENCV_DIR` |
| 海康机器人 MVS | `4.5.1` SDK，运行库与头文件配套 | `HAIK_SDK_DIR`，含 `MvCameraControl.h` |
| 度申 DVP2 SDK | 参考 x64 运行库 `2.25.43.1383`，运行库与头文件配套 | `DS_SDK_DIR`，含 `DVPCamera.h` |
| 迈德微视 SDK | 可选，参考 x64 运行库 `2.1.10.157` | `MINDVISION_SDK_DIR`，含 `CameraApi.h` 和 `CameraDefine.H` |
| 摩升泰运动控制 SDK | MCF 网络筛选 SDK，参考 `2024-12-11` 的 `80800` 接口包 | `MOTION_SDK_DIR`，含 `MCDLL_NET.h` 和 `MCDLL_NET_SORTING.h` |
| NVIDIA CUDA Toolkit | `11.6`，生产运行环境配套 cuDNN `8.x` | `YJ_CUDA_DIR` |
| NVIDIA TensorRT | `8.6.1.6`，Windows x64 的 CUDA 11.8 分发包 | `YJ_TENSORRT_DIR` |

CUDA 和 TensorRT 这一行组合是本工程的构建基线。安装 NVIDIA 驱动，按 NVIDIA 的支持矩阵核对驱动、显卡和运行库，并使用同一套环境生成用于部署的 TensorRT 引擎。

## 编译与软件测试

在源码根目录的 PowerShell 中取依赖源码，默认根目录为 `.deps`。也可以把 `YJ_THIRDPARTY` 指向已有的同结构目录。

```powershell
git clone --depth 1 --branch v1.92.9b-docking https://github.com/ocornut/imgui.git .deps/imgui
git clone --depth 1 --branch v1.1 https://github.com/epezent/implot.git .deps/implot
git clone --depth 1 --branch 9.0.0 https://github.com/leethomason/tinyxml2.git .deps/tinyxml2
```

将下面的 `C:/SDK/...` 改为实际安装路径。选择了与示例不同的 VS 版本时，使用相应的 CMake 生成器。

```powershell
cmake -S . -B build -G "Visual Studio 16 2019" -A x64 `
  "-DOPENCV_DIR=C:/SDK/OpenCV-3.4.12" `
  "-DHAIK_SDK_DIR=C:/SDK/MVS/Includes" `
  "-DDS_SDK_DIR=C:/SDK/DVP2/include" `
  "-DMOTION_SDK_DIR=C:/SDK/MCF/include"
cmake --build build --config Release --parallel
Push-Location build
ctest -C Release --output-on-failure
Pop-Location
```

上述配置编译界面和软件测试，使用内置检测后端。启用 RF-DETR，在同一个构建目录追加以下配置后重新编译。使用迈德微视时，同时传入 `-DMINDVISION_SDK_DIR`。

```powershell
cmake -S . -B build -DYJ_ENABLE_RF=ON `
  "-DYJ_CUDA_DIR=C:/SDK/CUDA/v11.6" `
  "-DYJ_TENSORRT_DIR=C:/SDK/TensorRT-8.6.1.6"
cmake --build build --config Release --parallel
```

`build/bin/Release` 存放程序和测试。CTest 运行 FIFO、帧与结果归总、规则、配置读写等软件测试。`test_chain`、`test_hardware` 和 `test_motion` 属于现场验证工具，其中部分命令会访问相机、修改板卡状态或操作输出口。请在单独的测试设备上按源码中的参数说明运行。`tests/data/motion_control_archive.csv` 使用虚构测试数据。

## 运行与接机

- 主程序是 `build/bin/Release/imgui_rf.exe`。它调用元井现有的加密狗授权组件。运行界面前请联系项目维护方获取授权组件及加密狗。软件测试可独立运行。
- 安装相机厂商提供的 x64 运行时。迈德微视后端从程序目录读取 `MVCAMSDK_X64.dll`，其传输模块使用同版本组件。将与板卡 SDK 匹配的 `MCDLL_NET.dll` 放在程序同目录。
- 启用 RF-DETR 时，配置 NVIDIA 运行库的 DLL 搜索路径，或将相应 TensorRT、CUDA、cuDNN 运行库部署到程序目录。在算法页选择模型目录，目录内放置 `best.trt`（或 `best.engine`）和 `predefined_classes.txt`。模型与类别表由使用者准备，序列化引擎需匹配目标 GPU 和 TensorRT 环境。
- 接机时按实际接线配置板卡、轴参数、触发位置、输入输出口和分选口，验证急停、单工位触发与 OK/NG 分选后再上料。

## 后续开源计划

接下来计划开源尺寸测量功能，发布进展将在此更新。

## 许可

项目源码的开源许可证待权利方确认。Dear ImGui 和 ImPlot 采用 MIT，tinyxml2 采用 zlib 许可证，DSEG 数码管字体的 SIL Open Font License 1.1 随字体提供。厂商 SDK 适用各自的许可条款。
