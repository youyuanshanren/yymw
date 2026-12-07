/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   同机零拷贝数据面（DESIGN §7 / §13.6）。
 * @file    shm_plane.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-07
 * **********************************************************************
 * @remarks
 ************************************************************************/

#pragma once
// =============================================================================
// 同机零拷贝数据面（DESIGN §7 / §13.6）。
//
// 基于 yyshm：PooledProvider(POSIX 池段) 借出 slot，发布者把载荷直写入 slot，
// 控制帧只搬运描述符（SHM_DATA），订阅端按名 attach 得到 SegmentPtr，其引用计数
// 随 Message 生命周期递增/递减；slot 全部引用归零后回收复用。
//
// 仅在支持 POSIX 共享内存的平台启用（Linux）；其余平台 init() 返回 false，
// 上层自动退回拷贝/TCP 路径。命名一律 yymw。
// =============================================================================
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "yymw/config.h"
#include "yyshm/descriptor.h"
#include "yyshm/segment.h"

namespace yyshm {
class Provider;
class Attacher;
using ProviderPtr = std::shared_ptr<Provider>;
using AttacherPtr = std::shared_ptr<Attacher>;
}  // namespace yyshm

namespace yymw {
namespace core {

class ShmPlane
{
public:
    ShmPlane();
    ~ShmPlane();

    ShmPlane( const ShmPlane& )            = delete;
    ShmPlane& operator=( const ShmPlane& ) = delete;

    /// 依据 ShmConfig 初始化池段 Provider / Attacher。失败返回
    /// false（平台不支持/内存不足）。
    bool init( const ShmConfig& cfg );
    void shutdown();

    [[nodiscard]] bool enabled() const { return pooled_ != nullptr; }

    /// 供 Publisher::borrow 使用的分配端（External 模式）。
    [[nodiscard]] yyshm::Provider* provider() { return pooled_.get(); }

    /// attach 描述符 → Segment（引用 +1，随返回的 SegmentPtr 生命周期释放）。
    yyshm::SegmentPtr attach( const yyshm::Descriptor& desc );

    // ---- 描述符 <-> 字节（显式小端序列化，禁止裸结构体上线）----
    static std::string serialize_desc( const yyshm::Descriptor& d );
    static bool deserialize_desc( const std::string& s,
                                  yyshm::Descriptor& out );

    // ---- 指标 ----
    void note_published()
    {
        published_.fetch_add( 1, std::memory_order_relaxed );
    }

    void note_received()
    {
        received_.fetch_add( 1, std::memory_order_relaxed );
    }

    void note_attach_fail()
    {
        attach_fail_.fetch_add( 1, std::memory_order_relaxed );
    }

    [[nodiscard]] std::uint64_t published() const { return published_.load(); }

    [[nodiscard]] std::uint64_t received() const { return received_.load(); }

    [[nodiscard]] std::uint64_t attach_failures() const
    {
        return attach_fail_.load();
    }

    [[nodiscard]] std::size_t threshold() const { return threshold_; }

private:
    yyshm::ProviderPtr inner_;
    yyshm::ProviderPtr pooled_;
    yyshm::AttacherPtr inner_att_;
    yyshm::AttacherPtr pooled_att_;
    std::size_t threshold_ = 0;

    std::atomic<std::uint64_t> published_ { 0 };
    std::atomic<std::uint64_t> received_ { 0 };
    std::atomic<std::uint64_t> attach_fail_ { 0 };
};

}  // namespace core
}  // namespace yymw
