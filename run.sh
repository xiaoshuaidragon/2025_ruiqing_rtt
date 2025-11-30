#!/bin/bash

# 获取脚本所在的根目录
ROOT_PWD=$( cd "$( dirname $0 )" && cd -P "$( dirname "$SOURCE" )" && pwd )

# 设置默认构建类型为 Debug
BUILD_TYPE="Debug"

# 解析命令行参数
if [ $# -gt 0 ]; then
    case "$1" in
        "Debug"|"debug"|"DEBUG")
            BUILD_TYPE="Debug"
            echo "选择构建模式: Debug"
            ;;
        "Release"|"release"|"RELEASE")
            BUILD_TYPE="Release"
            echo "选择构建模式: Release"
            ;;
        *)
            echo "错误: 无效的构建类型 '$1'"
            echo "用法: $0 [Debug|Release]"
            echo "  Debug   - 调试模式 (包含调试信息, 无优化)"
            echo "  Release - 发布模式 (优化编译, 无调试信息)"
            exit 1
            ;;
    esac
else
    echo "未指定构建类型，使用默认: Debug"
    echo "用法: $0 [Debug|Release]"
fi

BUILD_DIR=${ROOT_PWD}/build
INSTALL_DIR=${ROOT_PWD}/install

# 检查并删除已经存在的 build 目录
if [[ -d "${BUILD_DIR}" ]]; then
  echo "删除已存在的 build 目录..."
  rm -rf "${BUILD_DIR}"
fi

# 新建 build 目录
echo "创建 build 目录..."
mkdir -p "${BUILD_DIR}"

# 检查并删除已经存在的 install 目录
if [[ -d "${INSTALL_DIR}" ]]; then
  echo "删除已存在的 install 目录..."
  rm -rf "${INSTALL_DIR}"
fi

# 新建 install 目录
echo "创建 install 目录..."
mkdir -p "${INSTALL_DIR}"

# 进入 build 目录
cd ${BUILD_DIR} || exit 1

# 执行 cmake 与 make 指令
echo "开始执行 cmake 和 make..."
echo "构建类型: ${BUILD_TYPE}"
cmake -DCMAKE_BUILD_TYPE=${BUILD_TYPE} ..

make -j16
# 如果需要安装，取消注释下一行
make install

echo "构建完成！"
