#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""遍历仓库，对所有自有 C/C++ 源码执行 clang-format 原地格式化。

用法:
    python3 tools/format_all.py              # 格式化整个仓库的自有源码
    python3 tools/format_all.py <dir|file>   # 只格式化指定目录或文件

说明:
    - clang-format 从 PATH 中查找（找不到时尝试 ~/.local/bin/clang-format），
      不随仓库分发可执行文件；安装方式: pip install clang-format
      或系统包管理器（apt install clang-format 等）。
    - 格式配置使用仓库根目录的 .clang-format（clang-format 会自动向上查找）。
    - 排除第三方树与构建产物目录。
"""

import os
import shutil
import subprocess
import sys

# 不格式化的目录（第三方树、构建产物、工具/文档等）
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

FORMAT_EXTENSIONS = {".h", ".hpp", ".cpp", ".cc", ".c"}


def find_clang_format() -> str:
    exe = shutil.which("clang-format")
    if exe:
        return exe
    fallback = os.path.expanduser("~/.local/bin/clang-format")
    if os.access(fallback, os.X_OK):
        return fallback
    sys.exit(
        "ERROR: 未找到 clang-format。请先安装:\n"
        "  pip install --user clang-format    # 或\n"
        "  sudo apt install clang-format"
    )


def collect_source_files(root: str) -> list:
    files = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = [d for d in dirnames if d not in EXCLUDED_DIRS]
        for name in filenames:
            if os.path.splitext(name)[1] in FORMAT_EXTENSIONS:
                files.append(os.path.join(dirpath, name))
    return sorted(files)


def format_file(clang_format: str, path: str) -> bool:
    result = subprocess.run(
        [clang_format, "-i", "--style=file", path],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    if result.returncode != 0:
        print("ERROR! clang-format [{}]: {}".format(path, result.stderr.decode(errors="replace").strip()))
        return False
    return True


def format_targets(clang_format: str, targets: list) -> int:
    ok = 0
    failed = 0
    for path in targets:
        if not os.path.isdir(path):
            if os.path.splitext(path)[1] not in FORMAT_EXTENSIONS:
                print("skip（非源码文件）: " + path)
                continue
            candidates = [path]
        else:
            candidates = collect_source_files(path)
        for f in candidates:
            if format_file(clang_format, f):
                ok += 1
            else:
                failed += 1
    print("##################")
    print("格式化完成: {} 成功, {} 失败".format(ok, failed))
    print("##################")
    return failed


def main() -> int:
    clang_format = find_clang_format()
    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    print("clang-format : " + clang_format)
    print("仓库根目录   : " + repo_root)

    targets = sys.argv[1:]
    if not targets:
        targets = [repo_root]
    else:
        targets = [t if os.path.isabs(t) else os.path.join(repo_root, t) for t in targets]
        for t in targets:
            if not os.path.exists(t):
                sys.exit("ERROR: 路径不存在: " + t)

    failed = format_targets(clang_format, targets)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
