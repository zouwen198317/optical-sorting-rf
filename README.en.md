# Vision Inspection System for Optical Sorting Machines

[简体中文](README.md) · [繁體中文](README.zh-TW.md) · **English**

Vision sorting system for glass turntable machines

This system has been used in dozens of optical sorting projects. As parts pass through the stations, the system triggers industrial cameras, runs RF-DETR object detection, and aggregates the results from each station by part ID. The motion controller then sorts each part according to the configured outputs. Reference throughput is **up to 600 parts per minute**, depending on image resolution, GPU performance, camera count, and station cycle time.

## Interface preview

**Six-camera inspection in operation**

[![Six camera views of a part from different angles, with the inspection result for each view](docs/images/run-page-inspection.png)](docs/images/run-page-inspection.png)

| Operation screen | Motion control screen |
| --- | --- |
| [![Operation screen showing five camera views and trigger counts](docs/images/run-page.png)](docs/images/run-page.png) | [![Motion control screen showing live controller status, controls, and axis parameters](docs/images/motion-page.png)](docs/images/motion-page.png) |

Click any screenshot to view it at full size. The two screenshots in the table were taken with the cameras and motion controller offline. The English names of controls in this document refer to the Chinese labels shown in the application.

## Features and supported hardware

- **Detection and GPUs** — Uses RF-DETR and NVIDIA TensorRT. The inference engine exposes a CUDA device selection interface, and the application currently uses CUDA logical device `0`. It runs on systems with multiple GPUs. Parallel workload distribution across GPUs is planned.
- **Industrial cameras** — Integrated backends include HIKROBOT (MVS), 度申 (DVP2), and MindVision. Check the vendor SDK and verify the specific model, trigger mode, and pixel format on the device. Daheng Imaging (Galaxy) integration is planned for this RF project.
- **Motion control** — Uses the networked MCF interface for the 摩升泰 3400 series. The motion control subprocess handles camera triggers, result queues, and air-jet sorting. The interface displays camera FIFO sequence numbers, aggregation and controller part IDs, communication statistics, and alarms. See [Motion control configuration and monitoring](#motion-control-configuration-and-monitoring).
- **Desktop interface** — Uses Dear ImGui on Windows (Win32 / OpenGL3) and ImPlot for results and statistics.

## Build dependencies

Use Windows x64, Visual Studio 2019 with Desktop development with C++, C++17, and CMake 3.16 or later. Obtain CUDA, TensorRT, OpenCV, and the camera and motion controller SDKs from their vendors and store them locally.

| Dependency | Reference version or interface | CMake setting |
| --- | --- | --- |
| Dear ImGui | `v1.92.9b-docking` | `imgui` under `YJ_THIRDPARTY` |
| ImPlot | `v1.1` (the production project uses `1.1 WIP`) | `implot` under `YJ_THIRDPARTY` |
| tinyxml2 | `9.0.0` | `tinyxml2` under `YJ_THIRDPARTY` |
| OpenCV | `3.4.12`, Windows x64 `opencv_world3412.lib` and `opencv_world3412.dll` | `OPENCV_DIR` |
| HIKROBOT MVS | `4.5.1` SDK with matching runtime and headers | `HAIK_SDK_DIR`, containing `MvCameraControl.h` |
| 度申 DVP2 SDK | Reference x64 runtime `2.25.43.1383` with matching headers | `DS_SDK_DIR`, containing `DVPCamera.h` |
| MindVision SDK | Optional, reference x64 runtime `2.1.10.157` | `MINDVISION_SDK_DIR`, containing `CameraApi.h` and `CameraDefine.H` |
| 摩升泰 motion control SDK | MCF network sorting SDK, reference package `80800` dated `2024-12-11` | `MOTION_SDK_DIR`, containing `MCDLL_NET.h` and `MCDLL_NET_SORTING.h` |
| NVIDIA CUDA Toolkit | `11.6`, with cuDNN `8.x` in the production runtime | `YJ_CUDA_DIR` |
| NVIDIA TensorRT | `8.6.1.6`, Windows x64 distribution for CUDA 11.8 | `YJ_TENSORRT_DIR` |

The listed CUDA and TensorRT versions are the project's build baseline. Install the NVIDIA driver, consult NVIDIA's support matrix for driver, GPU, and runtime compatibility, and build the deployment engine in the same environment.

## Building and running software tests

From the source root in PowerShell, clone the dependency sources into `.deps`. You can also point `YJ_THIRDPARTY` at an existing directory with the same structure.

```powershell
git clone --depth 1 --branch v1.92.9b-docking https://github.com/ocornut/imgui.git .deps/imgui
git clone --depth 1 --branch v1.1 https://github.com/epezent/implot.git .deps/implot
git clone --depth 1 --branch 9.0.0 https://github.com/leethomason/tinyxml2.git .deps/tinyxml2
```

Replace the `C:/SDK/...` paths below with your installation paths. If you use a different Visual Studio version, select its CMake generator.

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

This configuration builds the interface and software tests with the built-in detection backend. To enable RF-DETR, add the following settings to the same build directory and rebuild. For MindVision, also pass `-DMINDVISION_SDK_DIR`.

```powershell
cmake -S . -B build -DYJ_ENABLE_RF=ON `
  "-DYJ_CUDA_DIR=C:/SDK/CUDA/v11.6" `
  "-DYJ_TENSORRT_DIR=C:/SDK/TensorRT-8.6.1.6"
cmake --build build --config Release --parallel
```

Executables and tests are in `build/bin/Release`. CTest covers FIFO operations, frame and result aggregation, rules, and configuration read/write. `test_chain`, `test_hardware`, and `test_motion` are commissioning tools. Some of their commands access cameras, change controller state, or drive outputs. Run them on dedicated test equipment using the argument descriptions in the source. `tests/data/motion_control_archive.csv` contains synthetic test data.

## Running the application and connecting hardware

- The main application is `build/bin/Release/imgui_rf.exe`. It uses Yuanjing's existing dongle licensing component. Contact the maintainer for the licensing component and dongle before launching the UI. The software tests run independently.
- Install the camera vendors' x64 runtimes. The MindVision backend loads `MVCAMSDK_X64.dll` from the application directory and uses matching versions of the transport components. Put the `MCDLL_NET.dll` that matches your controller SDK in the same directory as the executable.
- For RF-DETR, configure the DLL search paths for the NVIDIA runtimes or deploy the matching TensorRT, CUDA, and cuDNN runtime libraries in the application directory. On the algorithm page, select the model directory containing `best.trt` (or `best.engine`) and `predefined_classes.txt`. Supply your own model and class list. The serialized engine must match the target GPU and TensorRT environment.

## Motion control configuration and monitoring

The motion control screen configures the 摩升泰 3400 series controller and monitors the path from fiber-optic sensing through camera triggers, vision result aggregation, and air-jet sorting. Set I/O addresses, pulse positions, speeds, and thresholds based on the machine wiring and commissioning results.

### Connecting the controller and saving settings

1. On the **Product Management** page, select a product and click **Switch to This Product** (「切换到它」). Its motion settings are saved in `motion.xml` in the product directory and load when you switch to that product.
2. Check the **Subprocess** and **Controller** status indicators at the top of the motion control screen. The subprocess communicates with the controller. If the subprocess is disconnected, use **Connect**, **Ping**, and **Reconnect** under **Motion Control Subprocess (IPC)** at the bottom of the page. Once connected, set **Controller Type** under **Controller (Open / Close)**, open the controller, and verify the type and station number shown in the status bar. Close and reopen the controller after changing its type. **Automatically Open Controller on Startup** is an application-wide setting.
3. **Save Parameters** writes the current values to the product's `motion.xml`. **Apply** sends the configuration to the controller and saves it for the active product. Check the configuration and save confirmations. Axis settings such as running speed and acceleration are used on startup. Air-jet mode changes take effect on the next start.

### Axis parameters, I/O, and controller resources

| Area | Parameters and setup |
| --- | --- |
| Axis parameters | Verify axis number, station number, and rotation direction. Set running speed (pulses/s), acceleration (pulses/s²), jerk (pulses/s³), initial and final speeds, stop profile, and position mode for your encoder and drive. The initialization and homing speed fields share a single stored value. |
| Part detection | Enter maximum and minimum part size and minimum spacing in pulses. Enter the minimum interval between parts and sensor filter time in milliseconds. For parts such as springs that may produce several signals from one part, set the hold length of the **Discontinuous Part Filter** (「不连续物料过滤脉冲」) to combine those signals. |
| Input addresses | Match the wiring for single-step, reset, emergency stop, part detection, start, and stop. Select active-high or active-low emergency stop to match the wiring, and verify whether the controller stops immediately or decelerates. |
| Output addresses | Match the wiring for discharge, red/yellow/green lights, infeed, vibratory bowl feeder, linear vibratory feeder, and conveyor discharge. Set the hard-trigger outputs for the cameras and the valve outputs in the camera trigger pulse table. |
| Controller information | **Controller Slot Count** sets the total slots for controller configuration. **Triggered Camera Count** and **Air-Jet Output Count** set the channels the controller uses. **Currently Enabled Cameras** counts the camera slots enabled in the trigger pulse table. **Apply** sends the channel counts before sending the station points. |

### Camera trigger pulse points, result delay, and sorting modes

The **Camera Trigger Pulse Points** table has 20 slots. Slots 1–8 are cameras 1–8, slots 9 and 10 are the OK and NG outputs, and slots 11–20 are air-jet outlets 3–12.

| Field | Meaning |
| --- | --- |
| Enable | Select the cameras and outlets used by the machine, then verify the controller configuration after applying it. |
| Position and motion direction | Set the encoder pulse position and effective direction for each station. **Fill with Current Encoder Position** inserts the last valid encoder position. Hover over the target position cell first to select the slot. |
| Output address and action | Select the wired output and set the output action and pulse width to match the camera trigger or sorting valve requirements. |
| Result delay (ms) | For cameras 1–8, sets the time from the controller's camera trigger to advancing the part ID. The range is `0–655 ms`. Set a common value from the control area or adjust each channel in the table. |
| Trigger count setting | Stored in the product configuration. The current controller configuration transfer skips this field. |
| Controller camera trigger count | Read-only per-channel count of the camera triggers issued by the controller. |

During commissioning, check the trigger position and both timing settings separately. **Position** sets the encoder point where the camera triggers. **Result Delay** should exceed that channel's measured trigger-to-result time and stay below the interval between successive parts. **Missing Result Wait (ms)** limits how long software aggregation waits for this part's FIFO results. Use the image-processing time reported by the controller and the measured part interval to tune these settings. Estimate the interval in milliseconds as `part spacing in pulses / speed in pulses per second × 1000`.

- **Air-Jet Mode A (Host Aggregation)** sends each camera's result to the controller to synchronize part IDs. The application aggregates the results by part and sends the final air-jet command. In **Camera Settings**, verify that exactly one camera is marked **With Output** (「带输出」). This camera starts aggregation and supplies the expected sequence number. **Aggregation ID Comparison** shows the aggregation sequence, matching controller part ID, their difference, and total mismatches. If the matching controller part ID is unavailable, the application records an anomaly and skips the air-jet command for that part.
- **Air-Jet Mode B (Controller Aggregation)** sends each camera's result separately. The controller combines them and sorts the part. Any NG produces an NG result, and the controller handles missing results as Miss. The host's final air-jet part ID comparison applies to Mode A.
- After a mode change, click **Stop**, wait for shutdown to finish, and start again. A normal stop uses **Stop Delay** to let in-flight parts clear the machine. The page shows the countdown until the axis stops. The control area also provides enable, disable, positive and negative jog, stop jog, clear alarms, and emergency stop.

### Camera FIFO and safety monitoring

The FIFO table under **Safety and Monitoring** shows one row per camera. An asterisk (`*`) marks the aggregation source. Each row includes the **FIFO sequence number actually consumed**, its difference from the aggregation sequence, the **remaining FIFO depth**, the result used for this group, and the front of the queue before selection. Start with the sequence and result actually consumed, then check the previous queue front and remaining depth. Cameras located one or more stations upstream can supply results for later parts in advance.

Aggregation takes the result with the expected sequence. Older entries are discarded and counted. Later entries stay in the FIFO for future parts. If a new result arrives while aggregation is waiting, the application clears the previous scan's diagnostic text and rescans the queues. The displayed message reflects the latest scan. Earlier discards remain traceable through logs and counters.

| Monitor | Setup and diagnostics |
| --- | --- |
| Normal stop on camera FIFO sequence anomalies | Enable as needed for missing, stale, or unexpectedly high sequence numbers. The page shows the first camera sequence anomaly of the run, the stop reason, and the final queue check after the run. |
| Normal stop on aggregation/controller ID mismatch | For Mode A, check the controller part ID and the difference, then review the first controller ID anomaly and the stop reason. |
| Inactivity alarm, disconnect protection, and no-part stop | Configure idle time in minutes, communication timeout in milliseconds, and time without parts in seconds. Disconnect protection depends on the controller timeout and related output settings. Verify it with the machine wiring. |
| Part arrivals without air-jet activity, and backlog limit | The first monitor times how long parts keep arriving without an increase in the air-jet count. The second compares the increases in part arrivals and air-jet counts against a threshold in parts. **Automatic Restart** can be enabled for either stop condition. Its timer starts once the stop is complete. |

### Communication statistics and commissioning checks

| Where to look | What to check |
| --- | --- |
| Live status | Confirm that the **Fiber-Optic Sensor Count** increases, then check **Controller Camera Trigger Count** for each channel in the pulse table. For channels with triggers, verify image capture, FIFO consumption, and aggregation. Use encoder position, commanded position, and actual speed to check the station positions and machine state. |
| Communication statistics (main process) | Compare **Results Sent**, **Handed to Motion Control**, **Queue Backlog**, and **Dropped Before Send**. If the backlog keeps growing or results are dropped, check the subprocess connection and result transmission. Use **Subprocess Received**, **Air-Jet Commands Applied**, **Dropped on Stop**, and **Protocol Errors** to isolate receive and execution issues. |
| Air-jet commands and controller sorting counts | **Air-Jet Triggers** counts subprocess calls to the air-jet interface. For actual sorting, check the controller's **Air-Jet OK**, **Air-Jet NG**, custom outlet, and actual parts ejected counts. After a stop, use totals accumulated across runs to reconcile **Sensor Detections − Camera Feedback** and **Camera Feedback − Total Air-Jet Sorts**. Compare the same time interval and account for the parts still on the turntable. |
| Clearing counters and queues | **Clear Counts** resets software statistics and FIFO state. **Clear Controller Counts** closes sorting, reapplies the configuration, and reopens sorting to reset controller counts. **Clear Encoder** resets the encoder position. **Clear Queue** discards results still waiting to be sent by the main application. Affected parts may lose their sorting commands. |

Under **External Output**, select a DOUT address and hold time to send one pulse for checking a camera's hardware trigger. Manual outputs in **Output / Input Test** remain active until you uncheck them or click **Release All**. The panel on the right shows live input levels read from the controller.

On the first hardware connection, verify the actual I/O levels, emergency stop, and axis stop. Run a small set of known OK and NG samples through each station. Trace part detection, each station's trigger and image capture, FIFO aggregation, the controller part ID (Mode A), and the physical outlet. Confirm the addresses, timing, part IDs, and outlets before increasing the speed.

## Open-source roadmap

Dimensional measurement features are planned for a future open-source release. Progress will be posted here.

## License

The project source is available under the [MIT License](LICENSE). Dear ImGui and ImPlot use MIT. tinyxml2 uses the zlib license. The DSEG font comes with the SIL Open Font License 1.1. Vendor SDKs are subject to their own license terms.

## Support the project

If this project has helped you, you can make a voluntary donation by scanning either QR code with WeChat Pay or Alipay. Your support helps maintain the project and prepare the dimensional measurement features for open-source release. Thank you!

| WeChat Pay | Alipay |
| --- | --- |
| <a href="docs/images/wechat-pay-donation.png"><img src="docs/images/wechat-pay-donation.png" alt="WeChat Pay QR code for voluntary donations" width="320"></a> | <a href="docs/images/alipay-donation.png"><img src="docs/images/alipay-donation.png" alt="Alipay QR code for voluntary donations" width="320"></a> |

## Contact

Technical contact: 18046991280

**Open to opportunities: Machine vision software development**
