#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
扫描源码中的中文文字/注释：用于检查 C/C++ 源码里是否混入了不应提交的中文说明。
用法：python3 tools/search_chinese_literal.py [目录...]
默认扫描 libyymw 目录。
"""

import os
import re
import sys

# 中文字符范围（CJK 统一表意文字 + 扩展 A + 兼容表意文字）
CHINESE_RE = re.compile(r'[\u4e00-\u9fff\u3400-\u4dbf\uf900-\ufaff]')

C_EXTS = {".h", ".hpp", ".hh", ".hxx", ".c", ".cc", ".cpp", ".cxx"}


def scan_dir(root):
    hits = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = [d for d in dirnames if d not in {"build", ".git", "third_party"}]
        for fn in filenames:
            if os.path.splitext(fn)[1] not in C_EXTS:
                continue
            path = os.path.join(dirpath, fn)
            try:
                with open(path, "r", encoding="utf-8") as f:
                    for lineno, line in enumerate(f, 1):
                        if CHINESE_RE.search(line):
                            hits.append((path, lineno, line.rstrip()))
            except (UnicodeDecodeError, OSError):
                pass
    return hits


def main():
    # 默认扫描 libyymw；ROOT 基于脚本位置推导，与 cwd 无关
    root_dir = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    roots = sys.argv[1:] or [os.path.join(root_dir, "libyymw")]
    total = 0
    for root in roots:
        hits = scan_dir(root)
        if hits:
            print(f"== {root} ==")
            for path, lineno, line in hits:
                print(f"{path}:{lineno}: {line}")
            total += len(hits)
    print(f"total chinese literal lines: {total}")


if __name__ == "__main__":
    main()
