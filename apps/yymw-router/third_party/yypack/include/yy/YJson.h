/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   nlohmann/json 适配层：非抛式 JSON 解析、点路径取值与序列化
 * @file json.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-11-26 10:56
 * **********************************************************************
 * @remarks
 * libyytools/include/yy/3rd/nlohmann/nlohmann/json.hpp 为 nlohmann/json v3.11.3 官方单头文件，
 * 采用 MIT 许可证发布（详见 libyytools/include/yy/3rd/nlohmann/LICENSE.MIT），
 * 版权归 Niels Lohmann 及其他贡献者所有。
 * 本适配层将 nlohmann/json 的异常接口封装为返回 bool/默认值的非抛式
 * 接口，避免异常外泄到调用方；取值 key 支持 "a.b.c" 点路径逐级下钻
 * （仅支持对象层级，不支持数组下标）。
 ************************************************************************/
#pragma once

#include <string>
#include <utility>

#include "yy/3rd/nlohmann/nlohmann/json.hpp"

namespace yy {

using json = nlohmann::json;

/************************************************************************
 * @brief   解析 JSON 文本（非抛式）
 * @param   text 待解析的 JSON 文本
 * @param   out 解析成功时写入结果；失败时保持原值不变
 * @param   err 可选，失败时写入错误描述，成功时清空
 * @return  bool 解析成功返回 true
 * **********************************************************************
 * @remarks
 * 内部 try/catch 包住 nlohmann 的 parse 异常，保证不向外抛异常
 ************************************************************************/
inline bool jsonParse( const std::string& text,
                       json& out,
                       std::string* err = nullptr )
{
    try
    {
        out = json::parse( text );
        if ( err != nullptr )
        {
            err->clear();
        }
        return true;
    }
    catch ( const json::exception& e )
    {
        if ( err != nullptr )
        {
            *err = e.what();
        }
        return false;
    }
    catch ( ... )
    {
        if ( err != nullptr )
        {
            *err = "unknown exception while parsing json";
        }
        return false;
    }
}

/************************************************************************
 * @brief   序列化 json 对象为字符串（非抛式）
 * @param   j 待序列化的 json 对象
 * @param   pretty true 时以 4 空格缩进格式化输出
 * @param   err 可选，失败时写入错误描述，成功时清空
 * @return  std::string 序列化结果；失败时返回空串
 * **********************************************************************
 * @remarks
 * 非法 UTF-8 内容等情况 dump 会抛 type_error，此处转为返回空串
 ************************************************************************/
inline std::string jsonDump( const json& j,
                             bool pretty      = false,
                             std::string* err = nullptr )
{
    try
    {
        if ( err != nullptr )
        {
            err->clear();
        }
        return pretty ? j.dump( 4 ) : j.dump();
    }
    catch ( const json::exception& e )
    {
        if ( err != nullptr )
        {
            *err = e.what();
        }
        return std::string();
    }
    catch ( ... )
    {
        if ( err != nullptr )
        {
            *err = "unknown exception while dumping json";
        }
        return std::string();
    }
}

/************************************************************************
 * @brief   按 "a.b.c" 点路径逐级下钻查找 json 节点
 * @param   j 被查找的 json 对象
 * @param   path 点路径，如 "device.baudrate"
 * @return  const json* 命中的节点指针；路径不存在、中间层不是对象或
 * **********************************************************************
 * @remarks
 * 路径含空段（如 "a..b"）时返回 nullptr
 * 查找过程不抛异常；返回指针指向 j 内部，调用方不得长期持有
 ************************************************************************/
inline const json* jsonFind( const json& j, const std::string& path )
{
    if ( path.empty() )
    {
        return nullptr;
    }
    const json* cur = &j;
    size_t pos      = 0;
    while ( true )
    {
        size_t dot = path.find( '.', pos );
        size_t len = ( dot == std::string::npos ) ? path.size() - pos
                                                  : dot - pos;
        if ( len == 0 || !cur->is_object() )
        {
            return nullptr;
        }
        auto it = cur->find( path.substr( pos, len ) );
        if ( it == cur->end() )
        {
            return nullptr;
        }
        cur = &( *it );
        if ( dot == std::string::npos )
        {
            break;
        }
        pos = dot + 1;
    }
    return cur;
}

/************************************************************************
 * @brief   按点路径取值并转换为指定类型（非抛式）
 * @param   j    被查找的 json 对象
 * @param   key  点路径，如 "device.baudrate"
 * @param   out  成功时写入转换结果；失败（路径不存在或类型不符）时
 *               保持原值不变
 * @return  bool 取值并转换成功返回 true
 * @date    2026-11-26 10:56
 * **********************************************************************
 * @remarks
 * 类型不符（如对字符串取 int）由 nlohmann 抛 type_error，此处捕获后
 * 返回 false，out 不被修改
 ************************************************************************/
template <class T>

/************************************************************************
 * @brief   按点路径取值并转换为目标类型写入 out（非抛式）
 * @tparam T 目标值类型
 * @param   j 被查找的 json 对象
 * @param   key 点路径，如 device.baudrate
 * @param   out 成功时写入取值结果
 * @return  取值并转换成功返回 true；路径不存在或类型不符返回 false 且 out 不变
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline bool jsonGet( const json& j, const std::string& key, T& out )
{
    const json* node = jsonFind( j, key );
    if ( node == nullptr )
    {
        return false;
    }
    try
    {
        out = node->get<T>();
        return true;
    }
    catch ( ... )
    {
        return false;
    }
}

/************************************************************************
 * @brief   按点路径取值，失败时回退默认值（非抛式）
 * @param   j             被查找的 json 对象
 * @param   key           点路径，如 "device.baudrate"
 * @param   default_value 路径不存在或类型不符时返回的默认值
 * @return  T 取到的值或默认值
 * @date    2026-11-26 10:56
 * **********************************************************************
 * @remarks
 * 不存在/类型不符均返回默认值，不抛异常
 ************************************************************************/
template <class T>

/************************************************************************
 * @brief   按点路径取值，失败时回退默认值（非抛式）
 * @tparam T 返回值类型
 * @param   j 被查找的 json 对象
 * @param   key 点路径，如 device.baudrate
 * @param   default_value 路径不存在或类型不符时的默认值
 * @return  取到的值，失败时返回 default_value
 * **********************************************************************
 * @remarks
 ************************************************************************/
inline T jsonValue( const json& j, const std::string& key, T default_value )
{
    T result = std::move( default_value );
    jsonGet( j, key, result );
    return result;
}

}  // namespace yy
