#include "yymw/config_loader.h"

#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace yymw {
namespace {

// 本库支持的 yymw 标准配置 schema 版本。配置文件里的 schema_version 超过它即报错
// （提示升级 libyymw）；缺失按 1 处理，保证向后兼容。
constexpr std::uint32_t kConfigSchemaVersion = 1;

/************************************************************************
 * @brief 极简 JSON 值（只服务于配置加载，不追求通用性）
 ************************************************************************/
struct Json
{
    enum class Kind {
        Null,
        Bool,
        Number,
        String,
        Array,
        Object
    };

    Kind kind = Kind::Null;
    bool boolean = false;
    double number = 0.0;
    std::string str;
    std::vector<Json> array;
    std::vector<std::pair<std::string, Json>> object;

    [[nodiscard]] const Json* get(const std::string& key) const
    {
        if (kind != Kind::Object) {
            return nullptr;
        }
        for (const auto& kv : object) {
            if (kv.first == key) {
                return &kv.second;
            }
        }
        return nullptr;
    }
};

/************************************************************************
 * @brief 递归下降 JSON 解析器（支持行注释与块注释）
 ************************************************************************/
class Parser
{
public:
    Parser(const std::string& text, std::string* err)
        : text_(text)
        , err_(err)
    {
    }

    bool parse(Json& out)
    {
        skip_space();
        if (!parse_value(out)) {
            return false;
        }
        skip_space();
        if (pos_ != text_.size()) {
            return fail("trailing characters");
        }
        return true;
    }

private:
    bool fail(const char* what)
    {
        if (err_ != nullptr) {
            std::ostringstream os;
            os << "config: " << what << " at offset " << pos_;
            *err_ = os.str();
        }
        return false;
    }

    void skip_space()
    {
        while (pos_ < text_.size()) {
            const char c = text_[pos_];
            if (std::isspace(static_cast<unsigned char>(c))) {
                ++pos_;
                continue;
            }
            if (c == '/' && pos_ + 1 < text_.size()) {
                if (text_[pos_ + 1] == '/') {
                    pos_ += 2;
                    while (pos_ < text_.size() && text_[pos_] != '\n') {
                        ++pos_;
                    }
                    continue;
                }
                if (text_[pos_ + 1] == '*') {
                    pos_ += 2;
                    while (pos_ + 1 < text_.size() &&
                           !(text_[pos_] == '*' && text_[pos_ + 1] == '/')) {
                        ++pos_;
                    }
                    pos_ = pos_ + 1 < text_.size() ? pos_ + 2 : text_.size();
                    continue;
                }
            }
            break;
        }
    }

    bool parse_value(Json& out)
    {
        skip_space();
        if (pos_ >= text_.size()) {
            return fail("unexpected end of input");
        }

        const char c = text_[pos_];
        if (c == '{') {
            return parse_object(out);
        }
        if (c == '[') {
            return parse_array(out);
        }
        if (c == '"') {
            out.kind = Json::Kind::String;
            return parse_string(out.str);
        }
        if (c == 't' || c == 'f') {
            return parse_bool(out);
        }
        if (c == 'n') {
            if (text_.compare(pos_, 4, "null") == 0) {
                pos_ += 4;
                out.kind = Json::Kind::Null;
                return true;
            }
            return fail("invalid literal");
        }
        return parse_number(out);
    }

    bool parse_bool(Json& out)
    {
        if (text_.compare(pos_, 4, "true") == 0) {
            pos_ += 4;
            out.kind = Json::Kind::Bool;
            out.boolean = true;
            return true;
        }
        if (text_.compare(pos_, 5, "false") == 0) {
            pos_ += 5;
            out.kind = Json::Kind::Bool;
            out.boolean = false;
            return true;
        }
        return fail("invalid boolean");
    }

    bool parse_number(Json& out)
    {
        const char* begin = text_.c_str() + pos_;
        char* end = nullptr;
        const double value = std::strtod(begin, &end);
        if (end == begin) {
            return fail("invalid number");
        }
        pos_ = static_cast<std::size_t>(end - text_.c_str());
        out.kind = Json::Kind::Number;
        out.number = value;
        return true;
    }

    static void append_utf8(std::string& out, unsigned cp)
    {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool parse_string(std::string& out)
    {
        ++pos_;  // 跳过起始引号
        out.clear();
        while (pos_ < text_.size()) {
            const char c = text_[pos_++];
            if (c == '"') {
                return true;
            }
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (pos_ >= text_.size()) {
                break;
            }
            const char esc = text_[pos_++];
            switch (esc) {
                case '"':
                    out.push_back('"');
                    break;
                case '\\':
                    out.push_back('\\');
                    break;
                case '/':
                    out.push_back('/');
                    break;
                case 'b':
                    out.push_back('\b');
                    break;
                case 'f':
                    out.push_back('\f');
                    break;
                case 'n':
                    out.push_back('\n');
                    break;
                case 'r':
                    out.push_back('\r');
                    break;
                case 't':
                    out.push_back('\t');
                    break;
                case 'u':
                {
                    if (pos_ + 4 > text_.size()) {
                        return fail("bad \\u escape");
                    }
                    unsigned cp = 0;
                    for (int k = 0; k < 4; ++k) {
                        const char h = text_[pos_ + static_cast<std::size_t>(k)];
                        cp <<= 4;
                        if (h >= '0' && h <= '9') {
                            cp |= static_cast<unsigned>(h - '0');
                        } else if (h >= 'a' && h <= 'f') {
                            cp |= static_cast<unsigned>(h - 'a' + 10);
                        } else if (h >= 'A' && h <= 'F') {
                            cp |= static_cast<unsigned>(h - 'A' + 10);
                        } else {
                            return fail("bad \\u escape");
                        }
                    }
                    pos_ += 4;
                    append_utf8(out, cp);
                    break;
                }
                default:
                    return fail("bad escape");
            }
        }
        return fail("unterminated string");
    }

    bool parse_object(Json& out)
    {
        out.kind = Json::Kind::Object;
        ++pos_;  // '{'
        skip_space();
        if (pos_ < text_.size() && text_[pos_] == '}') {
            ++pos_;
            return true;
        }
        while (pos_ < text_.size()) {
            skip_space();
            if (pos_ >= text_.size() || text_[pos_] != '"') {
                return fail("object key expected");
            }
            std::string key;
            if (!parse_string(key)) {
                return false;
            }
            skip_space();
            if (pos_ >= text_.size() || text_[pos_] != ':') {
                return fail("':' expected");
            }
            ++pos_;
            Json value;
            if (!parse_value(value)) {
                return false;
            }
            out.object.emplace_back(std::move(key), std::move(value));

            skip_space();
            if (pos_ < text_.size() && text_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (pos_ < text_.size() && text_[pos_] == '}') {
                ++pos_;
                return true;
            }
            return fail("'}' expected");
        }
        return fail("unterminated object");
    }

    bool parse_array(Json& out)
    {
        out.kind = Json::Kind::Array;
        ++pos_;  // '['
        skip_space();
        if (pos_ < text_.size() && text_[pos_] == ']') {
            ++pos_;
            return true;
        }
        while (pos_ < text_.size()) {
            Json value;
            if (!parse_value(value)) {
                return false;
            }
            out.array.push_back(std::move(value));

            skip_space();
            if (pos_ < text_.size() && text_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (pos_ < text_.size() && text_[pos_] == ']') {
                ++pos_;
                return true;
            }
            return fail("']' expected");
        }
        return fail("unterminated array");
    }

    const std::string& text_;
    std::size_t pos_ = 0;
    std::string* err_ = nullptr;
};

// ----------------------------------------------------------------------
// 字段合并辅助：类型不匹配时忽略，保持配置容错
// ----------------------------------------------------------------------
bool read_string(const Json& obj, const char* key, std::string& out)
{
    const Json* v = obj.get(key);
    if (v == nullptr || v->kind != Json::Kind::String) {
        return false;
    }
    out = v->str;
    return true;
}

bool read_bool(const Json& obj, const char* key, bool& out)
{
    const Json* v = obj.get(key);
    if (v == nullptr || v->kind != Json::Kind::Bool) {
        return false;
    }
    out = v->boolean;
    return true;
}

bool read_size(const Json& obj, const char* key, std::size_t& out)
{
    const Json* v = obj.get(key);
    if (v == nullptr || v->kind != Json::Kind::Number || v->number < 0) {
        return false;
    }
    out = static_cast<std::size_t>(v->number);
    return true;
}

bool read_u32(const Json& obj, const char* key, std::uint32_t& out)
{
    std::size_t tmp = out;
    if (!read_size(obj, key, tmp)) {
        return false;
    }
    out = static_cast<std::uint32_t>(tmp);
    return true;
}

bool read_u16(const Json& obj, const char* key, std::uint16_t& out)
{
    std::size_t tmp = out;
    if (!read_size(obj, key, tmp)) {
        return false;
    }
    out = static_cast<std::uint16_t>(tmp);
    return true;
}

void apply_shm(const Json& root, ShmConfig& shm)
{
    const Json* obj = root.get("shm");
    if (obj == nullptr || obj->kind != Json::Kind::Object) {
        return;
    }

    std::string text;
    if (read_string(*obj, "mode", text)) {
        if (text == "auto") {
            shm.mode = ShmMode::Auto;
        } else if (text == "native") {
            shm.mode = ShmMode::Native;
        } else if (text == "external") {
            shm.mode = ShmMode::External;
        } else if (text == "disabled") {
            shm.mode = ShmMode::Disabled;
        }
    }

    read_size(*obj, "threshold", shm.threshold);
    read_size(*obj, "segment_size", shm.segment_size);
    read_size(*obj, "max_chunk", shm.max_chunk);
    read_size(*obj, "alignment", shm.alignment);
    read_bool(*obj, "fallback_copy", shm.fallback_copy);
    read_bool(*obj, "zero_copy_receive", shm.zero_copy_receive);
    read_bool(*obj, "allow_native", shm.allow_native);
    read_string(*obj, "device", shm.device);
    read_string(*obj, "fd_channel", shm.fd_channel);
    read_u32(*obj, "fd_timeout_ms", shm.fd_timeout_ms);
    read_bool(*obj, "allow_any_peer_uid", shm.allow_any_peer_uid);
    read_string(*obj, "name_prefix", shm.name_prefix);
    read_size(*obj, "dedup_window", shm.dedup_window);
    read_u32(*obj, "retire_grace_ms", shm.retire_grace_ms);
    read_size(*obj, "pool_slot_size", shm.pool_slot_size);
    read_size(*obj, "pool_slot_count", shm.pool_slot_count);
    read_u32(*obj, "pool_wait_ms", shm.pool_wait_ms);
    read_u32(*obj, "pool_retire_grace_ms", shm.pool_retire_grace_ms);

    if (read_string(*obj, "alloc_mode", text)) {
        if (text == "oneshot") {
            shm.alloc_mode = ShmAllocMode::OneShot;
        } else if (text == "pooled") {
            shm.alloc_mode = ShmAllocMode::Pooled;
        }
    }

    if (const Json* protocols = obj->get("protocols");
        protocols != nullptr && protocols->kind == Json::Kind::Array) {
        shm.protocols.clear();
        for (const auto& item : protocols->array) {
            if (item.kind == Json::Kind::String) {
                shm.protocols.push_back(item.str);
            }
        }
    }
}

// "discovery": { listen_endpoint, peers:[...], beacon_ms, lease_ms, host_id, metadata }
void apply_discovery(const Json& root, DiscoveryConfig& d)
{
    const Json* obj = root.get("discovery");
    if (obj == nullptr || obj->kind != Json::Kind::Object) {
        return;
    }
    read_string(*obj, "listen_endpoint", d.listen_endpoint);
    read_string(*obj, "host_id", d.host_id);
    read_string(*obj, "metadata", d.metadata);
    read_u32(*obj, "beacon_ms", d.beacon_ms);
    read_u32(*obj, "lease_ms", d.lease_ms);
    if (const Json* peers = obj->get("peers");
        peers != nullptr && peers->kind == Json::Kind::Array) {
        d.peers.clear();
        for (const auto& item : peers->array) {
            if (item.kind == Json::Kind::String) {
                d.peers.push_back(item.str);
            }
        }
    }
}

void apply_chunked(const Json& root, ChunkedConfig& c)
{
    const Json* obj = root.get("chunked");
    if (obj == nullptr || obj->kind != Json::Kind::Object) {
        return;
    }
    read_bool(*obj, "enabled", c.enabled);
    read_size(*obj, "threshold", c.threshold);
    read_size(*obj, "chunk_size", c.chunk_size);
}

bool apply_root(const Json& root, Config& cfg, std::string* err)
{
    if (root.kind != Json::Kind::Object) {
        if (err != nullptr) {
            *err = "config: root must be an object";
        }
        return false;
    }

    // ---- schema 版本 ----
    // 缺失视为 1（兼容既有配置）；超过本库支持上限直接报错，提示升级 libyymw，
    // 避免新配置在旧库上被静默按旧语义解析而走错路径。
    std::uint32_t version = 1;
    if (root.get("schema_version") != nullptr && !read_u32(root, "schema_version", version)) {
        if (err != nullptr) {
            *err = "config: schema_version must be an integer";
        }
        return false;
    }
    if (version > kConfigSchemaVersion) {
        if (err != nullptr) {
            *err = "config: schema_version " + std::to_string(version) + " > supported " +
                   std::to_string(kConfigSchemaVersion) + " (please upgrade libyymw)";
        }
        return false;
    }

    // 传输后端由编译期决定（CMake: YYMW_TRANSPORT=zenoh|nng），配置文件不含
    // backend。旧配置若残留 "backend" 键，忽略即可——不报错、不影响行为。

    std::string text;
    read_string(root, "config_file", cfg.config_file);

    // ---- 先读旧扁平键（最低优先级，保证向后兼容）----
    read_string(root, "uuid", cfg.uuid);
    read_string(root, "connect_endpoint", cfg.connect_endpoint);
    read_string(root, "listen_endpoint", cfg.listen_endpoint);
    read_string(root, "multicast_interface", cfg.multicast_interface);
    read_string(root, "rpc_listen_endpoint", cfg.rpc_listen_endpoint);
    read_string(root, "rpc_connect_endpoint", cfg.rpc_connect_endpoint);
    read_bool(root, "peer_mode", cfg.peer_mode);
    read_u16(root, "peer_listen_port", cfg.peer_listen_port);
    read_u32(root, "connect_retry_ms", cfg.connect_retry_ms);
    if (read_string(root, "reliability", text)) {
        if (text == "reliable") {
            cfg.reliability = Reliability::Reliable;
        } else if (text == "best_effort" || text == "besteffort") {
            cfg.reliability = Reliability::BestEffort;
        }
    }

    // ---- 再读标准分组 node{} / transport{}（存在则覆盖，为新的推荐格式）----
    if (const Json* node = root.get("node"); node != nullptr && node->kind == Json::Kind::Object) {
        read_string(*node, "uuid", cfg.uuid);
        if (read_string(*node, "reliability", text)) {
            if (text == "reliable") {
                cfg.reliability = Reliability::Reliable;
            } else if (text == "best_effort" || text == "besteffort") {
                cfg.reliability = Reliability::BestEffort;
            }
        }
    }

    if (const Json* tr = root.get("transport");
        tr != nullptr && tr->kind == Json::Kind::Object) {
        read_string(*tr, "connect_endpoint", cfg.connect_endpoint);
        read_string(*tr, "listen_endpoint", cfg.listen_endpoint);
        read_string(*tr, "multicast_interface", cfg.multicast_interface);
        read_bool(*tr, "peer_mode", cfg.peer_mode);
        read_u16(*tr, "peer_listen_port", cfg.peer_listen_port);
        read_u32(*tr, "connect_retry_ms", cfg.connect_retry_ms);

        // rpc：标准放 transport.rpc{}；同时兼容 transport 下的扁平 rpc_*_endpoint
        if (const Json* rpc = tr->get("rpc"); rpc != nullptr && rpc->kind == Json::Kind::Object) {
            read_string(*rpc, "listen_endpoint", cfg.rpc_listen_endpoint);
            read_string(*rpc, "connect_endpoint", cfg.rpc_connect_endpoint);
        } else {
            read_string(*tr, "rpc_listen_endpoint", cfg.rpc_listen_endpoint);
            read_string(*tr, "rpc_connect_endpoint", cfg.rpc_connect_endpoint);
        }
    }

    apply_shm(root, cfg.shm);
    apply_chunked(root, cfg.chunked);
    apply_discovery(root, cfg.discovery);
    return true;
}

}  // namespace

bool load_config_file(const std::string& path, Config& out, std::string* err)
{
    std::ifstream in(path);
    if (!in) {
        if (err != nullptr) {
            *err = "config: cannot open '" + path + "'";
        }
        return false;
    }

    std::ostringstream buffer;
    buffer << in.rdbuf();
    const std::string text = buffer.str();

    Json root;
    std::string parse_err;
    Parser parser(text, &parse_err);
    if (!parser.parse(root)) {
        if (err != nullptr) {
            *err = parse_err.empty() ? "config: parse failed" : parse_err;
        }
        return false;
    }

    return apply_root(root, out, err);
}

}  // namespace yymw
