/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   yypack::json_pack 便捷 API（非抛式 JSON 编解码入口）
 * @file    yypack_json_pack.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-18
 * **********************************************************************
 * @remarks
 * - encode(val, indentCount, indentChar)：成功返回 JSON 文本；异常时
 *   返回空串（合法 JSON 输出不会为空串）；
 * - decode(text, val, err) / decode_file(file, val, err)：外层 try/catch
 *   捕获全部异常，失败返回 false 并将错误描述写入 *err；
 * - 风格与 yy/YJson.h 的非抛式适配层一致。
 ************************************************************************/
#ifndef YY_YYPACK_JSON_PACK_H
#define YY_YYPACK_JSON_PACK_H

#include <exception>
#include <string>
#include <utility>

#include "yypack_config.h"
#include "yypack_json_decoder.h"
#include "yypack_json_encoder.h"

namespace yypack {

/************************************************************************
 * @brief   JSON 编解码便捷入口
 ************************************************************************/
class json_pack
{
public:
    template <class T>
    static std::string encode( const T& val,
                               int indentCount = -1,
                               char indentChar = ' ' )
    {
        try
        {
            JsonEncoder en( indentCount, indentChar );
            return en.encode( val );
        }
        catch ( ... )
        {
            return std::string();
        }
    }

    template <class T>
    static bool decode( const std::string& text,
                        T& val,
                        std::string* err = nullptr )
    {
        if ( err != nullptr )
        {
            err->clear();
        }
        try
        {
            JsonDecoder de;
            bool ok = de.decode( text, val );
            if ( !ok && err != nullptr )
            {
                *err = "decode json fail";
            }
            return ok;
        }
        catch ( const std::exception& e )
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
                *err = "unknown exception while decoding json";
            }
            return false;
        }
    }

    /************************************************************************
     * @brief   值初始化后解码：缺失字段保持类型默认值（失败不污染原值）
     * @tparam  T   目标结构体类型（须可默认构造 + 可移动）
     * @param   text JSON 文本
     * @param   val 输出对象；成功时整体替换，缺失字段为 T{} 的默认值
     * @param   err 可选错误描述出参
     * @return  是否成功
     * **********************************************************************
     * @remarks
     * 与 decode 的 merge 语义互补：decode 保留调用方预置值（未初始化
     * 对象会保留垃圾值）；decode_default 先构造 T{} 再解码，缺失字段
     * 恒为类型默认值；解码失败时 val 原值不动。
     ************************************************************************/
    template <class T>
    static bool decode_default( const std::string& text,
                                T& val,
                                std::string* err = nullptr )
    {
        if ( err != nullptr )
        {
            err->clear();
        }
        try
        {
            T fresh {};
            JsonDecoder de;
            if ( !de.decode( text, fresh ) )
            {
                if ( err != nullptr )
                {
                    *err = "decode json fail";
                }
                return false;
            }
            val = std::move( fresh );
            return true;
        }
        catch ( const std::exception& e )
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
                *err = "unknown exception while decoding json";
            }
            return false;
        }
    }

    template <class T>
    static bool decode_file( const std::string& fname,
                             T& val,
                             std::string* err = nullptr )
    {
        if ( err != nullptr )
        {
            err->clear();
        }
        try
        {
            JsonDecoder de;
            bool ok = de.decode_file( fname, val );
            if ( !ok && err != nullptr )
            {
                *err = "decode json file fail";
            }
            return ok;
        }
        catch ( const std::exception& e )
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
                *err = "unknown exception while decoding json file";
            }
            return false;
        }
    }

    template <class T>
    static bool decode_file_default( const std::string& fname,
                                     T& val,
                                     std::string* err = nullptr )
    {
        if ( err != nullptr )
        {
            err->clear();
        }
        try
        {
            T fresh {};
            JsonDecoder de;
            if ( !de.decode_file( fname, fresh ) )
            {
                if ( err != nullptr )
                {
                    *err = "decode json file fail";
                }
                return false;
            }
            val = std::move( fresh );
            return true;
        }
        catch ( const std::exception& e )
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
                *err = "unknown exception while decoding json file";
            }
            return false;
        }
    }
};

}  // namespace yypack

#endif  // YY_YYPACK_JSON_PACK_H
