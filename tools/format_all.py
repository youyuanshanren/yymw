#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
批量代码格式化脚本（yymw 专用）。

规则（与 yytools / yyco 一致）：
1. C/C++ 代码：只格式化 libyymw 目录下的代码（include / src / platform），
   使用 tools/.clang-format 配置；只处理 .h / .hpp / .hh / .hxx / .c / .cc / .cpp / .cxx
2. CMake 代码：遍历工程内全部 CMakeLists.txt 与 .cmake 文件（排除第三方与
   构建产物目录），使用 tools/cmake-format.json 配置
3. 两类格式化均排除第三方代码与构建产物目录，避免遍历无关文件。

防"卡住"设计（与 yytools/yyco 对齐）：
- 排除目录用 build* 前缀匹配，覆盖 build / build-android-arm64 / build-qnx-aarch64
  / build-win / build-win32 等所有带平台后缀的构建目录，避免构建产物里成百上千的
  CMake 生成文件被逐个格式化导致长时间无输出
- 每个文件单独调用 clang-format / cmake-format，并逐文件打印进度 [i/总数] 与耗时
- 单次调用 60s 超时即报 TIMEOUT 并继续，不再无限挂起
"""

import os
import shutil
import subprocess
import sys
import time

# 工程根目录 = 本脚本所在目录(tools/)的上一级；从任意 cwd 运行均正确
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# clang-format 可执行文件：优先用 tools/clang-format.exe（Windows 自带），否则用 PATH 中的
CF_EXE = os.path.join(ROOT, "tools", "clang-format.exe")
if not os.path.exists(CF_EXE):
    CF_EXE = shutil.which("clang-format") or "clang-format"

CMAKE_FORMAT_EXE = shutil.which("cmake-format")

C_CXX_EXTS = {".h", ".hpp", ".hh", ".hxx", ".c", ".cc", ".cpp", ".cxx"}

# 需要排除的目录名（第三方、构建产物、缓存等）。
# 注意：构建目录一律用 build* 前缀匹配，避免新增带后缀的构建目录时漏排。
EXCLUDE_DIR_NAMES = {
    "third_party",
    "dist", "backup", ".git", ".cache", "catch_test/catch",
}


def is_excluded_dir(name: str) -> bool:
    return name in EXCLUDE_DIR_NAMES or name.startswith("build")


def iter_files_by_ext(roots, exts):
    for root in roots:
        for dirpath, dirnames, filenames in os.walk(root):
            dirnames[:] = [d for d in dirnames if not is_excluded_dir(d)]
            for fn in filenames:
                if os.path.splitext(fn)[1] in exts:
                    yield os.path.join(dirpath, fn)


def iter_cmake_files(roots):
    for root in roots:
        for dirpath, dirnames, filenames in os.walk(root):
            dirnames[:] = [d for d in dirnames if not is_excluded_dir(d)]
            for fn in filenames:
                if fn == "CMakeLists.txt" or fn.endswith(".cmake"):
                    yield os.path.join(dirpath, fn)


def run_one(exe, args, path):
    try:
        result = subprocess.run(
            [exe] + args + [path],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=60,
        )
    except subprocess.TimeoutExpired:
        print("TIMEOUT (60s)! {} [{}]".format(os.path.basename(exe), path),
              flush=True)
        return False
    if result.returncode != 0:
        print("ERROR! {} [{}]: {}".format(
            os.path.basename(exe), path,
            result.stderr.decode(errors="replace").strip()), flush=True)
        return False
    return True


def format_files(files, total, label):
    cfg = os.path.join(ROOT, "tools", "cmake-format.json")
    ok = 0
    failed = 0
    for f in files:
        rel = os.path.relpath(f, ROOT)
        i = ok + failed + 1
        print("[{}/{}] {} ... ".format(i, total, rel), end="", flush=True)
        t0 = time.monotonic()
        if label == "clang-format":
            good = run_one(CF_EXE, ["-i", "--style=file"], f)
        else:
            if not CMAKE_FORMAT_EXE:
                print("skip (cmake-format 未安装)", flush=True)
                continue
            good = run_one(CMAKE_FORMAT_EXE, ["-c", cfg, "-i"], f)
        dt = time.monotonic() - t0
        if good:
            ok += 1
        else:
            failed += 1
        print("{} ({:.1f}s)".format("ok" if good else "FAIL", dt), flush=True)
    return ok, failed


def main():
    started = time.monotonic()

    # 1) C/C++：libyymw 目录下的代码
    cxx_files = list(iter_files_by_ext([os.path.join(ROOT, "libyymw")], C_CXX_EXTS))

    # 2) CMake：工程内全部 CMakeLists.txt 与 .cmake（排除第三方/构建目录）
    cmake_files = list(iter_cmake_files([ROOT]))

    total = len(cxx_files) + len(cmake_files)
    print("[format_all] C/C++ files: {}, CMake files: {}, 合计: {}".format(
        len(cxx_files), len(cmake_files), total), flush=True)

    ok = 0
    failed = 0
    if cxx_files:
        o, f = format_files(cxx_files, total, "clang-format")
        ok += o
        failed += f
    if cmake_files:
        o, f = format_files(cmake_files, total, "cmake-format")
        ok += o
        failed += f

    print("[format_all] done. {} 成功, {} 失败, 总耗时 {:.1f}s".format(
        ok, failed, time.monotonic() - started), flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
