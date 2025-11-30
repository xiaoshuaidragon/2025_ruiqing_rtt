# toolchain.cmake

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)  # 目标处理器架构，ARM 64位

# 设置交叉编译器路径
# 假设你的交叉编译工具链路径为 /path/to/your/toolchain
set(TOOLCHAIN_DIR /home/fpga/rk3588_workspace/05_wfl/21_ruiqing/ruiching_3506_linux_1.4.0/buildroot/output/rockchip_rk3506_qt/host)

# 设置 C 和 C++ 编译器为交叉编译工具链
set(CMAKE_C_COMPILER ${TOOLCHAIN_DIR}/bin/arm-buildroot-linux-gnueabihf-gcc)
set(CMAKE_CXX_COMPILER ${TOOLCHAIN_DIR}/bin/arm-buildroot-linux-gnueabihf-g++)

# 设置目标系统的 sysroot
set(CMAKE_SYSROOT ${TOOLCHAIN_DIR}/arm-buildroot-linux-gnueabihf/sysroot)

# 设置目标系统的库目录
set(CMAKE_LIBRARY_PATH ${TOOLCHAIN_DIR}/arm-buildroot-linux-gnueabihf/sysroot/usr/lib)

# 设置目标系统的头文件目录
set(CMAKE_INCLUDE_PATH ${TOOLCHAIN_DIR}/arm-buildroot-linux-gnueabihf/sysroot/usr/include)

# 添加 Eigen3 头文件目录
include_directories(${TOOLCHAIN_DIR}/arm-buildroot-linux-gnueabihf/sysroot/usr/include/eigen3)

# 如果有需要，可以设置 CMake 编译选项
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -O2 -g")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -O2 -g")


