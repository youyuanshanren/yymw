# yymw — 自研后端（backend-selfbuilt 分支）

本分支是 yymw 的完全自研通信中间件实现：传输后端为自研 core 网络层，零第三方传输依赖，不链接 zenoh / nng，也不包含 `3rdpart/`。

- `master` 与 `backend-thirdparty` 分支保留基于第三方库（zenoh / nng）的后端实现。
- 设计说明见 `docs/DESIGN.md`。
- 共享内存实现见 `include/yyshm`、`src/shm`；平台适配见 `src/pal`。

## Linux 构建与测试

```bash
cmake -S . -B build-linux -DYYMW_BUILD_TESTS=ON -DYYMW_BUILD_EXAMPLES=ON
cmake --build build-linux -j
ctest --test-dir build-linux --output-on-failure
```
