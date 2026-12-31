# yypack（router 进程内置拷贝）

本目录为 `apps/yymw-router` 配置文件解析所需的最小 yypack JSON 头文件拷贝，
不进入 `libyymw` 的编译、安装头目录或运行库依赖。

## 来源

- 上游仓库：`/mnt/hdd_data/05-git/yytools`（yytools）
- 上游 commit：`9a6c9dccb5af4f2184e619faaf0ffd8a1f1435b8`
- 拷贝日期：2026-12-31
- 源目录：`libyytools/include/yy/` 与 `libyytools/include/yy/3rd/nlohmann/`

## 内容

- `include/yy/yypack_json.h`、`yypack_macro.h`、`yypack_fields.h`、`yypack_member.h`、`YJson.h`
- `include/yy/yypack/` 下 JSON 编解码所需头文件（decoder/encoder/macro/traits/util 等）
- `include/yy/3rd/nlohmann/nlohmann/json.hpp`（nlohmann/json v3.11.3 单头文件）

## 许可

- yypack 源自 xpack（Apache License 2.0），许可文本见 `LICENSE/xpack-LICENSE`
- nlohmann/json 采用 MIT License，许可文本见 `LICENSE/nlohmann-LICENSE.MIT`
