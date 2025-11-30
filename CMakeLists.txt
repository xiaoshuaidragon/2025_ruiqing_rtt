cmake_minimum_required(VERSION 3.10)
message(STATUS "CMake version: ${CMAKE_VERSION}")

# 设置工具链文件
set(CMAKE_TOOLCHAIN_FILE ${CMAKE_SOURCE_DIR}/toolchain.cmake CACHE PATH "Toolchain file")

project(main_track LANGUAGES C CXX)

# 交叉工具链与编译器
set(CMAKE_CXX_STANDARD 14)

# 设置构建类型
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Choose the type of build: Debug or Release" FORCE)
endif()

# 根据构建类型设置编译选项
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    # 调试模式：包含调试信息，关闭优化
    add_definitions(-g -O0 -ggdb -gdwarf -funwind-tables -rdynamic)
    message(STATUS "Building in Debug mode")
elseif(CMAKE_BUILD_TYPE STREQUAL "Release")
    # 发布模式：启用优化，去除调试信息
    add_definitions(-O3 -DNDEBUG)
    message(STATUS "Building in Release mode")
endif()

add_definitions(-Wno-write-strings -Wno-return-type)
set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,--allow-shlib-undefined")
# OpenCV
find_package(OpenCV REQUIRED)

# 添加子目录库
add_subdirectory(include/fdsst)

# ========== 可执行文件 1：跟踪程序 ==========
add_executable(main_track_app
    ./src/main_fdsst.cpp
)

target_include_directories(main_track_app PRIVATE
    ${OpenCV_INCLUDE_DIRS}
    ./include
)
target_link_libraries(main_track_app PRIVATE
    opencv_core 
    opencv_imgproc 
    opencv_highgui 
    opencv_videoio
    fdsst
)
# ========== 可执行文件 2：发送程序 ==========
add_executable(main_send_app
    ./src/main_send.c        
)
target_include_directories(main_send_app PRIVATE
    ${OpenCV_INCLUDE_DIRS}
    ./include
)
target_link_libraries(main_send_app PRIVATE
    opencv_core 
    opencv_imgproc 
    opencv_highgui 
    opencv_videoio  
)
# ========== 可执行文件 3：RTSP程序 ==========
add_executable(main_rtsp_app
    ./src/main_rtsp.cpp
)

target_include_directories(main_rtsp_app PRIVATE
    ${OpenCV_INCLUDE_DIRS}
    ./include
)

target_link_libraries(main_rtsp_app PRIVATE
    opencv_core
    opencv_imgproc
    opencv_highgui
    opencv_videoio
    rga
    avcodec
    avformat
    avutil
    avdevice
    avfilter
    swscale
    swresample
    x264
    pthread
    dl
    z
)

# ========== Install 配置 ==========
# 设置安装前缀到项目根目录下的install文件夹
if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    set(CMAKE_INSTALL_PREFIX ${CMAKE_SOURCE_DIR}/install CACHE PATH "Install directory" FORCE)
endif()

install(TARGETS main_track_app main_send_app  main_rtsp_app 
    RUNTIME DESTINATION bin
)
)