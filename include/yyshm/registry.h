/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   进程级 Provider / Attacher 注册表
 * @file    registry.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "yyshm/attacher.h"
#include "yyshm/provider.h"

namespace yyshm {

/************************************************************************
 * @brief   进程级 Provider / Attacher 注册表
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 * 使用方式：
 *   1. 平台启动时调用 bootstrap()，按当前平台注册默认实现；
 *   2. 第三方通过 register_provider()/register_attacher() 追加；
 *   3. 通信层按描述符的 protocol 查找对应实现。
 * 线程安全：所有方法内部加锁；返回的裸指针在 Registry 生命周期内有效。
 ************************************************************************/
class Registry
{
public:
    static Registry& instance();

    Registry(const Registry&) = delete;
    Registry& operator=(const Registry&) = delete;

    /// 注册/覆盖某协议的 Provider
    void register_provider(ProviderPtr provider);

    /// 注册/覆盖某协议的 Attacher
    void register_attacher(AttacherPtr attacher);

    /// 取消注册
    void unregister_provider(Protocol protocol);
    void unregister_attacher(Protocol protocol);

    [[nodiscard]] Provider* provider(Protocol protocol) const;
    [[nodiscard]] Attacher* attacher(Protocol protocol) const;

    /// 共享所有权版本（池化包装器需要保活内层 one-shot 实现）
    [[nodiscard]] ProviderPtr provider_shared(Protocol protocol) const;
    [[nodiscard]] AttacherPtr attacher_shared(Protocol protocol) const;

    /// 已注册的协议列表
    [[nodiscard]] std::vector<Protocol> protocols() const;

    /// 是否认识该协议
    [[nodiscard]] bool supports(Protocol protocol) const;

    /************************************************************************
     * @brief   按当前编译平台注册默认 Provider / Attacher
     * @date    2026-12-07
     * **********************************************************************
     * @remarks
     * Linux   : Posix(+Memfd)
     * Windows : Win32（命名映射对象）
     * Android : Ashmem/Memfd
     * QNX     : QnxPosix(+QnxTypedMem)
     * 返回 false 表示至少一个默认实现初始化失败，或本平台没有任何可用
     * provider（providers_ 为空），err 给出原因。
     ************************************************************************/
    bool bootstrap(const ProviderConfig& cfg, std::string* err);

    /// 清空（测试用）
    void clear();

private:
    Registry() = default;

    mutable std::mutex mutex_;
    std::unordered_map<std::uint32_t, ProviderPtr> providers_;
    std::unordered_map<std::uint32_t, AttacherPtr> attachers_;
};

}  // namespace yyshm
