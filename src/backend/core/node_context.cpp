#include "node_context.h"

#include <unistd.h>

#include "common.h"

namespace yymw {
namespace core {

void NodeContext::init(const Config& cfg)
{
    config = &cfg;
    if (!cfg.uuid.empty()) {
        uuid_hex = cfg.uuid;
    } else {
        uuid_hex = Uuid::random().hex();
    }
    host_id = resolve_host_id(cfg.discovery.host_id);
    name = cfg.node_name.empty() ? "node-" + uuid_hex.substr(0, 8) : cfg.node_name;
    pid = static_cast<std::uint32_t>(::getpid());
    caps = 0;  // M3 起按需置 kCapShm
}

}  // namespace core
}  // namespace yymw
