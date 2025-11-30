cmake_minimum_required(VERSION 3.10)
project(fdsst)

# 查找 OpenCV（会继承父项目的 OpenCV_DIR 配置）
find_package(OpenCV REQUIRED)

# 收集所有源文件
file(GLOB_RECURSE FDSST_SOURCES 
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cc"
)

# 生成 fdsst 静态库
add_library(${PROJECT_NAME} STATIC ${FDSST_SOURCES})

# 为 fdsst 设置特殊的编译选项
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    target_compile_options(${PROJECT_NAME} PRIVATE ${COMMON_DEBUG_FLAGS})
elseif(CMAKE_BUILD_TYPE STREQUAL "Release")
    # fdsst 在 Release 模式下仍使用 O0 优化
    target_compile_options(${PROJECT_NAME} PRIVATE ${FDSST_RELEASE_FLAGS})
    message(STATUS "fdsst: Using O0 optimization in Release mode")
endif()

# 头文件路径
target_include_directories(${PROJECT_NAME} PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${OpenCV_INCLUDE_DIRS}
)

# 链接 OpenCV 库
target_link_libraries(${PROJECT_NAME} PUBLIC
    opencv_core 
    opencv_imgproc 
    opencv_highgui 
    opencv_videoio
)
