#pragma once

#if defined(YYMW_HAS_ZMQ)

#    include <memory>

#    include "../../backend_base.h"

namespace yymw {

/************************************************************************
 * @brief ZMQ 示例后端（可选编译）
 *
 * 该文件用于演示「换通信组件不改应用代码」：
 *   - 实现与 Zenoh 完全相同的 IBackendManager 接口；
 *   - 配置文件中写 "backend": "zmq" 即可切换；
 *   - 默认不参与编译，需 CMake 打开 YYMW_ENABLE_ZMQ 且找到 libzmq。
 *
 * 说明：示例后端不支持 SHM（shm_provider() 返回 nullptr），
 * 应用层的 borrow() 会自动回退到堆拷贝，行为仍然正确。
 ************************************************************************/
std::unique_ptr<IBackendManager> create_zmq_backend(const Config& config);

}  // namespace yymw

#endif  // YYMW_HAS_ZMQ
