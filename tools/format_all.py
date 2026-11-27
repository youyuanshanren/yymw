#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""遍历仓库，对所有自有源码执行格式化：
- C/C++ 源码（.h/.hpp/.cpp/.cc/.c）: clang-format（根目录 .clang-format）
- CMake 文件（CMakeLists.txt、*.cmake）: cmake-format（tools/cmake-format.json）

用法:
    python3 tools/format_all.py              # 格式化整个仓库的自有源码
    python3 tools/format_all.py <dir|file>   # 只格式化指定目录或文件

说明:
    - clang-format / cmake-format 从 PATH 中查找（找不到时尝试 ~/.local/bin/），
      不随仓库分发可执行文件；安装方式:
        pip install clang-format cmake-format
    - C/C++ 格式配置使用仓库根目录的 .clang-format（clang-format 自动向上查找）；
      CMake 格式配置使用 tools/cmake-format.json。
    - 排除第三方库（3rdpart）与构建产物目录。
"""

import os
import shutil
import subprocess
import sys

# 不格式化的目录（第三方库、构建产物、工具/文档等）
EXCLUDED_DIRS = {
    ".git",
    "3rdpart",       # zenoh 集成树（第三方预编译/头文件）
    "build",
    "build-android",
    "build-qnx",
    "output",
    "tools",         # 本脚本所在目录
    "docs",
    "scripts",
    ".workbuddy",
}

CPP_EXTENSIONS = {".h", ".hpp", ".cpp", ".cc", ".c"}
CMAKE_EXTENSIONS = {".cmake"}
CMAKE_FILENAMES = {"CMakeLists.txt"}
FORMAT_EXTENSIONS = CPP_EXTENSIONS | CMAKE_EXTENSIONS | CMAKE_FILENAMES


def _find_tool(name: str) -> str:
    exe = shutil.which(name)
    if exe:
        return exe
    fallback = os.path.expanduser("~/.local/bin/" + name)
    if os.access(fallback, os.X_OK):
        return fallback
    return ""


def find_tools() -> dict:
    tools = {"clang-format": _find_tool("clang-format")}
    tools["cmake-format"] = _find_tool("cmake-format")
    if not tools["clang-format"]:
        sys.exit(
            "ERROR: 未找到 clang-format。请先安装:\n"
            "  pip install --user clang-format    # 或\n"
            "  sudo apt install clang-format"
        )
    if not tools["cmake-format"]:
        print("WARNING: 未找到 cmake-format，跳过 CMake 文件格式化。")
        print("         安装: pip install --user cmake-format")
    return tools


def is_cmake_file(path: str) -> bool:
    name = os.path.basename(path)
    return (os.path.splitext(path)[1] in CMAKE_EXTENSIONS
            or name in CMAKE_FILENAMES)


def collect_source_files(root: str) -> list:
    files = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = [d for d in dirnames if d not in EXCLUDED_DIRS]
        for name in filenames:
            if (os.path.splitext(name)[1] in CPP_EXTENSIONS
                    or name in CMAKE_FILENAMES
                    or os.path.splitext(name)[1] in CMAKE_EXTENSIONS):
                files.append(os.path.join(dirpath, name))
    return sorted(files)


def run_tool(exe: str, args: list, path: str) -> bool:
    result = subprocess.run(
        [exe] + args + [path],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    if result.returncode != 0:
        print("ERROR! {} [{}]: {}".format(
            os.path.basename(exe),
            path,
            result.stderr.decode(errors="replace").strip()))
        return False
    return True


def format_file(tools: dict, path: str, repo_root: str) -> bool:
    if is_cmake_file(path):
        if not tools.get("cmake-format"):
            return True  # cmake-format 缺失时已警告过，跳过
        config = os.path.join(repo_root, "tools", "cmake-format.json")
        args = ["-i", "--config", config]
        exe = tools["cmake-format"]
    else:
        args = ["-i", "--style=file"]
        exe = tools["clang-format"]
    return run_tool(exe, args, path)


def format_targets(tools: dict, targets: list, repo_root: str) -> int:
    ok = 0
    failed = 0
    for path in targets:
        if not os.path.isdir(path):
            if (os.path.splitext(path)[1] not in CPP_EXTENSIONS
                    and not is_cmake_file(path)):
                print("skip（非源码文件）: " + path)
                continue
            candidates = [path]
        else:
            candidates = collect_source_files(path)
        for f in candidates:
            if format_file(tools, f, repo_root):
                ok += 1
            else:
                failed += 1
    print("##################")
    print("格式化完成: {} 成功, {} 失败".format(ok, failed))
    print("##################")
    return failed


def main() -> int:
    tools = find_tools()
    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    for name, exe in tools.items():
        print("{:14}: {}".format(name, exe if exe else "（未安装）"))
    print("仓库根目录   : " + repo_root)

    targets = sys.argv[1:]
    if not targets:
        targets = [repo_root]
    else:
        targets = [t if os.path.isabs(t) else os.path.join(repo_root, t) for t in targets]
        for t in targets:
            if not os.path.exists(t):
                sys.exit("ERROR: 路径不存在: " + t)

    failed = format_targets(tools, targets, repo_root)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
