cmake_minimum_required(VERSION 3.16)
project(imgui_rf LANGUAGES CXX)

if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Build with Visual Studio/MSVC for Windows x64.")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
add_compile_options(/utf-8 /wd4819 /wd4828 /wd4996 /wd4244 /wd4267 /wd4251 /wd4305 /wd4018)
add_compile_definitions(NOMINMAX _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_DEPRECATE WIN32_LEAN_AND_MEAN)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/bin/$<CONFIG>")

set(SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src")
set(YJ_THIRDPARTY "${CMAKE_CURRENT_SOURCE_DIR}/.deps" CACHE PATH "Directory containing imgui, implot and tinyxml2")
set(OPENCV_DIR "" CACHE PATH "OpenCV 3.4.12 root")
set(HAIK_SDK_DIR "" CACHE PATH "Hikrobot MVS SDK include directory")
set(DS_SDK_DIR "" CACHE PATH "Do3think DVP2 SDK include directory")
set(MOTION_SDK_DIR "" CACHE PATH "MCF motion SDK include directory")
set(MINDVISION_SDK_DIR "" CACHE PATH "Optional MindVision SDK include directory")
set(YJ_CUDA_DIR "" CACHE PATH "CUDA Toolkit root")
set(YJ_TENSORRT_DIR "" CACHE PATH "TensorRT SDK root")
option(YJ_ENABLE_RF "Build the RF-DETR TensorRT backend" OFF)

function(require_header variable header)
    if(NOT ${variable} OR NOT EXISTS "${${variable}}/${header}")
        message(FATAL_ERROR "Set -D${variable}=<directory containing ${header}>.")
    endif()
endfunction()

require_header(HAIK_SDK_DIR MvCameraControl.h)
require_header(DS_SDK_DIR DVPCamera.h)
require_header(MOTION_SDK_DIR MCDLL_NET.h)
require_header(MOTION_SDK_DIR MCDLL_NET_SORTING.h)

find_path(OPENCV_INCLUDE_DIR NAMES opencv2/opencv.hpp PATHS "${OPENCV_DIR}/include" NO_DEFAULT_PATH)
find_library(OPENCV_LIBRARY NAMES opencv_world3412
    PATHS "${OPENCV_DIR}/lib" "${OPENCV_DIR}/x64/vc16/lib" "${OPENCV_DIR}/vc16/x64/vc16/lib" NO_DEFAULT_PATH)
find_file(OPENCV_DLL NAMES opencv_world3412.dll
    PATHS "${OPENCV_DIR}/bin" "${OPENCV_DIR}/x64/vc16/bin" "${OPENCV_DIR}/vc16/x64/vc16/bin" NO_DEFAULT_PATH)
if(NOT OPENCV_INCLUDE_DIR OR NOT OPENCV_LIBRARY OR NOT OPENCV_DLL)
    message(FATAL_ERROR "Set -DOPENCV_DIR=<OpenCV 3.4.12 root with headers, opencv_world3412.lib and opencv_world3412.dll>.")
endif()

set(IMGUI_DIR "${YJ_THIRDPARTY}/imgui")
set(IMPLOT_DIR "${YJ_THIRDPARTY}/implot")
set(TINYXML2_DIR "${YJ_THIRDPARTY}/tinyxml2")
foreach(source IN ITEMS imgui/imgui.cpp implot/implot.cpp tinyxml2/tinyxml2.cpp)
    if(NOT EXISTS "${YJ_THIRDPARTY}/${source}")
        message(FATAL_ERROR "Missing ${source}. Install the sources listed in README under YJ_THIRDPARTY.")
    endif()
endforeach()

add_library(yj_imgui STATIC
    "${IMGUI_DIR}/imgui.cpp"
    "${IMGUI_DIR}/imgui_draw.cpp"
    "${IMGUI_DIR}/imgui_tables.cpp"
    "${IMGUI_DIR}/imgui_widgets.cpp"
    "${IMGUI_DIR}/backends/imgui_impl_win32.cpp"
    "${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp")
target_include_directories(yj_imgui PUBLIC "${IMGUI_DIR}" "${IMGUI_DIR}/backends")
target_compile_definitions(yj_imgui PUBLIC IMGUI_IMPL_WIN32_DISABLE_GAMEPAD)

add_library(yj_implot STATIC "${IMPLOT_DIR}/implot.cpp" "${IMPLOT_DIR}/implot_items.cpp")
target_include_directories(yj_implot PUBLIC "${IMPLOT_DIR}")
target_link_libraries(yj_implot PUBLIC yj_imgui)

file(READ "${DS_SDK_DIR}/DVPCamera.h" DS_HEADER)
set(DS_HAS_PROP_API 0)
if(DS_HEADER MATCHES "dvpGetFloatValue")
    set(DS_HAS_PROP_API 1)
endif()

file(GLOB_RECURSE YJ_CORE_SOURCES CONFIGURE_DEPENDS "${SRC_DIR}/core/*.cpp" "${SRC_DIR}/motion/*.cpp")
set(YJ_RF_SOURCES
    "${SRC_DIR}/core/infer/rfdetr/rfdetr_inference_engine.cpp"
    "${SRC_DIR}/core/infer/rfdetr_detector.cpp")
list(REMOVE_ITEM YJ_CORE_SOURCES ${YJ_RF_SOURCES})
add_library(yj_core STATIC ${YJ_CORE_SOURCES} "${TINYXML2_DIR}/tinyxml2.cpp")
target_include_directories(yj_core PUBLIC "${SRC_DIR}" "${TINYXML2_DIR}" "${OPENCV_INCLUDE_DIR}" "${HAIK_SDK_DIR}" "${DS_SDK_DIR}"
    PRIVATE "${MOTION_SDK_DIR}")
target_link_libraries(yj_core PUBLIC "${OPENCV_LIBRARY}" ws2_32 winmm)
set(YJ_MIND_HAS_SDK 0)
if(MINDVISION_SDK_DIR)
    require_header(MINDVISION_SDK_DIR CameraApi.h)
    require_header(MINDVISION_SDK_DIR CameraDefine.H)
    target_include_directories(yj_core PRIVATE "${MINDVISION_SDK_DIR}")
    set(YJ_MIND_HAS_SDK 1)
endif()
target_compile_definitions(yj_core PUBLIC DS_HAS_PROP_API=${DS_HAS_PROP_API}
    YJ_MIND_HAS_SDK=${YJ_MIND_HAS_SDK} YJ_MIND_ENUM_WRITE=0)

file(GLOB_RECURSE YJ_APP_SOURCES CONFIGURE_DEPENDS "${SRC_DIR}/app/*.cpp" "${SRC_DIR}/ui/*.cpp")
add_executable(imgui_rf WIN32 "${SRC_DIR}/main.cpp" ${YJ_APP_SOURCES})
target_link_libraries(imgui_rf PRIVATE yj_core yj_imgui yj_implot opengl32 gdi32 user32 shell32 ole32 comdlg32)
target_compile_definitions(imgui_rf PRIVATE YJ_ENABLE_RF=$<BOOL:${YJ_ENABLE_RF}>)

if(YJ_ENABLE_RF)
    require_header(YJ_CUDA_DIR include/cuda_runtime_api.h)
    require_header(YJ_TENSORRT_DIR include/NvInfer.h)
    set(YJ_RF_LIBS
        "${YJ_CUDA_DIR}/lib/x64/cuda.lib"
        "${YJ_CUDA_DIR}/lib/x64/cudart.lib"
        "${YJ_CUDA_DIR}/lib/x64/cublas.lib"
        "${YJ_TENSORRT_DIR}/lib/nvinfer.lib"
        "${YJ_TENSORRT_DIR}/lib/nvinfer_plugin.lib"
        "${YJ_TENSORRT_DIR}/lib/nvonnxparser.lib")
    foreach(library IN LISTS YJ_RF_LIBS)
        if(NOT EXISTS "${library}")
            message(FATAL_ERROR "Missing RF-DETR import library ${library}.")
        endif()
    endforeach()
    add_library(yj_rf OBJECT ${YJ_RF_SOURCES})
    target_include_directories(yj_rf PRIVATE "${YJ_CUDA_DIR}/include" "${YJ_TENSORRT_DIR}/include")
    target_link_libraries(yj_rf PUBLIC yj_core ${YJ_RF_LIBS})
    target_link_libraries(imgui_rf PRIVATE yj_rf)
endif()

include(CTest)
if(BUILD_TESTING)
    file(GLOB YJ_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp")
    foreach(test_src IN LISTS YJ_TEST_SOURCES)
        get_filename_component(test_name "${test_src}" NAME_WE)
        add_executable(${test_name} "${test_src}")
        target_link_libraries(${test_name} PRIVATE yj_core)
        if(test_name STREQUAL "test_chain" AND YJ_ENABLE_RF)
            target_link_libraries(${test_name} PRIVATE yj_rf)
        endif()
        if(test_name MATCHES "^test_(archive|core|fifo_identity|motion_persist|rules|sequence_monitor)$")
            set(test_dir "${CMAKE_CURRENT_BINARY_DIR}/test-work/${test_name}")
            file(MAKE_DIRECTORY "${test_dir}")
            add_test(NAME ${test_name} COMMAND ${test_name} WORKING_DIRECTORY "${test_dir}")
        endif()
    endforeach()
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test-work/test_archive/tests/data")
    configure_file(tests/data/motion_control_archive.csv
        test-work/test_archive/tests/data/motion_control_archive.csv COPYONLY)
endif()

# All targets share the configuration-specific CMake output directory.
add_custom_target(yj_opencv_runtime
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${OPENCV_DLL}" "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
    VERBATIM)
add_dependencies(imgui_rf yj_opencv_runtime)
if(BUILD_TESTING)
    foreach(test_src IN LISTS YJ_TEST_SOURCES)
        get_filename_component(test_name "${test_src}" NAME_WE)
        add_dependencies(${test_name} yj_opencv_runtime)
    endforeach()
endif()
add_custom_command(TARGET imgui_rf POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/fonts"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/res/fonts/lcd.ttf"
        "${CMAKE_CURRENT_SOURCE_DIR}/res/fonts/LICENSE-DSEG.txt"
        "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/fonts/"
    VERBATIM)
