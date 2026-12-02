// =============================================================================
// chunked_pub —— 大帧分块发布示例（雷达点云等）
//
// 用法：
//   ./yymw_chunk_pub --listen tcp/0.0.0.0:7470 --size 8M --chunk 256K --fps 10
//   ./yymw_chunk_pub --image-file frame.bin --size 0   # 按文件大小发送
// =============================================================================

#include <yymw/chunked.h>
#include <yymw/middleware.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

std::size_t parseSize(const std::string& s)
{
    char* end = nullptr;
    unsigned long long v = std::strtoull(s.c_str(), &end, 10);
    if (end != nullptr && *end != '\0') {
        const char unit = static_cast<char>(std::tolower(*end));
        if (unit == 'k') {
            v <<= 10;
        } else if (unit == 'm') {
            v <<= 20;
        } else if (unit == 'g') {
            v <<= 30;
        }
    }
    return static_cast<std::size_t>(v);
}

yymw::ShmMode parseShm(const std::string& s)
{
    if (s == "native") {
        return yymw::ShmMode::Native;
    }
    if (s == "external") {
        return yymw::ShmMode::External;
    }
    if (s == "disabled") {
        return yymw::ShmMode::Disabled;
    }
    return yymw::ShmMode::Auto;
}

// 与订阅端严格一致的确定性模式
inline std::uint8_t pattern(std::uint64_t frame_id, std::size_t i)
{
    return static_cast<std::uint8_t>((frame_id * 131u) + i * 7u);
}

void usage(const char* argv0)
{
    std::printf(
        "用法: %s [选项]\n"
        "  --listen <endpoint>   监听（默认 tcp/0.0.0.0:7470）\n"
        "  --connect <endpoint>  连接（client 模式）\n"
        "  --topic <keyexpr>     主题（默认 radar/points）\n"
        "  --size <N[K|M|G]>     每帧字节数（默认 8M）\n"
        "  --chunk <N[K|M]>      分块大小（默认 256K）\n"
        "  --fps <n>             发送帧率（默认 10）\n"
        "  --duration <sec>      运行时长，0=一直跑\n"
        "  --shm <auto|native|external|disabled>  默认 auto\n"
        "  --image-file <path>   发送该文件内容（覆盖 --size）\n",
        argv0);
}

}  // namespace

int main(int argc, char** argv)
{
    std::string listen = "tcp/0.0.0.0:7470";
    std::string connect;
    std::string topic = "radar/points";
    std::string shm = "auto";
    std::string file;
    std::size_t size = 8u << 20;
    std::size_t chunk = 256u << 10;
    int fps = 10;
    double duration = 0.0;
    bool peer_mode = false;
    std::string multicast_interface;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&](std::string& out) -> bool {
            if (i + 1 >= argc) {
                return false;
            }
            out = argv[++i];
            return true;
        };
        std::string v;
        if (a == "-h" || a == "--help") {
            usage(argv[0]);
            return 0;
        } else if (a == "--listen" && next(v)) {
            listen = v;
        } else if (a == "--connect" && next(v)) {
            connect = v;
        } else if (a == "--topic" && next(v)) {
            topic = v;
        } else if (a == "--shm" && next(v)) {
            shm = v;
        } else if (a == "--image-file" && next(v)) {
            file = v;
        } else if (a == "--size" && next(v)) {
            size = parseSize(v);
        } else if (a == "--chunk" && next(v)) {
            chunk = parseSize(v);
        } else if (a == "--fps" && next(v)) {
            fps = std::atoi(v.c_str());
        } else if (a == "--duration" && next(v)) {
            duration = std::atof(v.c_str());
        } else if (a == "--peer") {
            peer_mode = true;
            listen.clear();
            connect.clear();
        } else if (a == "--multicast-interface" && next(v)) {
            multicast_interface = v;
        } else {
            std::fprintf(stderr, "未知参数: %s\n", a.c_str());
            return 2;
        }
    }

    // ---- 帧数据 ----
    std::vector<std::uint8_t> frame;
    if (!file.empty()) {
        FILE* f = std::fopen(file.c_str(), "rb");
        if (f == nullptr) {
            std::fprintf(stderr, "打开失败: %s\n", file.c_str());
            return 1;
        }
        std::fseek(f, 0, SEEK_END);
        const long n = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        if (n <= 0) {
            std::fclose(f);
            return 1;
        }
        frame.resize(static_cast<std::size_t>(n));
        std::fread(frame.data(), 1, frame.size(), f);
        std::fclose(f);
        size = frame.size();
        std::printf("[INFO] 使用文件 %s (%zu bytes)\n", file.c_str(), size);
    } else {
        frame.resize(size);
    }

    // ---- yymw ----
    yymw::Config cfg = yymw::Config::create_default();
    cfg.uuid = "yymw-chunk-pub";
    cfg.peer_mode = peer_mode;
    cfg.connect_endpoint = peer_mode ? "" : connect;
    cfg.listen_endpoint = peer_mode ? "" : (connect.empty() ? listen : "");
    cfg.multicast_interface = multicast_interface;
    cfg.shm.mode = parseShm(shm);
    cfg.shm.threshold = 4096;

    yymw::Middleware& mw = yymw::MiddlewareFactory::get_or_create("yymw_chunk_pub");
    if (!mw.initialize(cfg)) {
        std::fprintf(stderr, "[ERROR] yymw initialize failed\n");
        return 1;
    }
    auto pub = mw.create_publisher(topic);
    if (!pub) {
        std::fprintf(stderr, "[ERROR] create_publisher(%s) failed\n", topic.c_str());
        return 1;
    }

    yymw::ChunkPublisherOptions opt;
    opt.chunk_size = chunk;
    yymw::ChunkedPublisher cp(*pub, opt);

    std::printf("[INFO] backend=%s shm=%s topic=%s %s\n", mw.backend_name(),
                yymw::shm_mode_name(mw.effective_shm_mode()), topic.c_str(),
                connect.empty() ? ("listen=" + listen).c_str() : ("connect=" + connect).c_str());
    std::printf("[INFO] frame=%zu bytes chunk=%zu bytes -> %zu chunks/frame @ %d fps\n", size,
                cp.chunk_size(), (size + cp.chunk_size() - 1) / cp.chunk_size(), fps);

    const auto start = std::chrono::steady_clock::now();
    const auto period = std::chrono::microseconds(fps > 0 ? 1000000 / fps : 0);
    auto last = start;
    std::uint64_t frame_id = 1;

    while (true) {
        const auto now = std::chrono::steady_clock::now();
        if (duration > 0.0 && std::chrono::duration<double>(now - start).count() >= duration) {
            break;
        }

        // 填充确定性模式（frame_id 从 1 开始，与订阅端一致）
        if (file.empty()) {
            for (std::size_t i = 0; i < frame.size(); ++i) {
                frame[i] = pattern(frame_id, i);
            }
        }

        if (!cp.publish(frame.data(), frame.size())) {
            std::fprintf(stderr, "[WARN] publish frame %llu failed\n",
                         static_cast<unsigned long long>(frame_id));
        }
        ++frame_id;

        if (std::chrono::duration<double>(now - last).count() >= 1.0) {
            std::printf("[STAT] frames=%llu chunks=%llu bytes=%llu fail=%llu\n",
                        static_cast<unsigned long long>(cp.published_frames()),
                        static_cast<unsigned long long>(cp.published_chunks()),
                        static_cast<unsigned long long>(cp.published_bytes()),
                        static_cast<unsigned long long>(cp.failed_chunks()));
            std::fflush(stdout);
            last = now;
        }

        if (period.count() > 0) {
            std::this_thread::sleep_for(period);
        }
    }

    pub->shutdown();
    yymw::MiddlewareFactory::shutdown("yymw_chunk_pub");
    return 0;
}
