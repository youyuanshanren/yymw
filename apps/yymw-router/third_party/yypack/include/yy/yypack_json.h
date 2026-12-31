/************************************************************************
 * @copyright Copyright (c) 2026
 *            All rights reserved.
 * **********************************************************************
 * @brief   yypack JSON 编解码主入口
 *          一行 include 同时获得 YY_PACK_JSON 宏与 yypack::json_pack API。
 * @file    yypack_json.h
 * @author  yongliang.wang (youyuanshanren@163.com)
 * @version 0.0.1
 * @date    2026-12-18
 * **********************************************************************
 * @remarks
 * 使用 YY_PACK_JSON 声明成员级修饰；若成员已用 YY_PACK_MEMBERS 登记
 * （见 yy/yypack_member.h），可直接用 YY_PACK_JSON_X( TYPE ) 派生全 O 组
 * 声明，无需重复书写成员列表。
 *
 * 使用示例：
 *   #include "yy/yypack_json.h"
 *
 *   struct DeviceConfig
 *   {
 *       int              id;
 *       std::string      name;
 *       std::vector<int> channels;
 *   };
 *   YY_PACK_JSON( DeviceConfig,
 *                 O(id),
 *                 X(F(OE), name),
 *                 X(F(SL), channels) );
 *
 *   DeviceConfig cfg { 1, "cam0", { 1, 2, 3 } };
 *   std::string text = yypack::json_pack::encode( cfg, 4, ' ' );
 *   DeviceConfig out;
 *   std::string  err;
 *   bool ok = yypack::json_pack::decode( text, out, &err );
 ************************************************************************/
#ifndef YY_YYPACK_JSON_H
#define YY_YYPACK_JSON_H

#include "yy/yypack/yypack_json_pack.h"
#include "yy/yypack/yypack_macro.h"

#endif  // YY_YYPACK_JSON_H
