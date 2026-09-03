// GELF 测试日志生产者样例。
//
// 向 Graylog 持续发送带时间戳的测试日志，支持 udp / tcp / raw_tcp 三种传输；
// 启动时生成一个 UUID，通过 _uuid 自定义字段随每条消息上报，便于按 UUID 检索关联。

#include "network/gelf/gelf_client.hpp"
#include "network/io_context_pool.hpp"

#include "fundamental/basic/log.h"
#include "fundamental/basic/uuid_utils.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <thread>

#ifndef _WIN32
    #include <unistd.h>
#endif

namespace
{

struct options {
    std::string transport = "udp"; // udp | tcp | raw_tcp
    std::string host;              // Graylog GELF 输入地址
    std::string port;              // Graylog GELF 输入端口
    std::chrono::milliseconds interval{1000};
    std::size_t count = 0; // 0 = 持续发送，直到 Ctrl-C
};

enum class parse_result
{
    ok,
    help,
    error,
};

void print_help()
{
    std::cout << R"HELP(用法:
  GelfLogProducer -H <host> -p <port> [-t udp|tcp|raw_tcp] [-i <ms>] [-n <count>]

选项:
  -h, --help               显示本帮助
  -H, --host <host>        远端 Graylog GELF 输入地址（IP 或域名），必填
  -p, --port <port>        远端 Graylog GELF 输入端口，必填
  -t, --transport <name>   传输方式：udp（默认）| tcp | raw_tcp
  -i, --interval <ms>      两条消息的间隔毫秒数，默认 1000
  -n, --count <count>      最多发送的消息条数；不指定则持续发送直到 Ctrl-C

行为说明:
  - 启动时生成一个 UUID（RFC 4122 v4），随每条消息以 _uuid 自定义字段上报，
    控制台也会打印该 UUID，可用于在 Graylog 中关联检索。
  - 每条消息的 GELF host 字段取本机主机名；自定义字段：
    _uuid、_transport（传输模式）、_seq（递增序号）、_ts_ms（Unix 毫秒）、_app=gelf-log-producer。
  - short_message 形如 "test log #<seq> at <本地时间>"，GELF timestamp 为发送时刻。
  - 收到 SIGINT/SIGTERM（Ctrl-C）或达到 -n 条后停止接收并等待排空退出。

示例:
  GelfLogProducer -H <graylog-host> -p <gelf-udp-port>                    # UDP，每秒一条
  GelfLogProducer -H <graylog-host> -p <gelf-tcp-port> -t tcp -i 200     # TCP，每 200ms 一条
  GelfLogProducer -H <graylog-host> -p <gelf-raw-port> -t raw_tcp -n 10   # Raw TCP，发 10 条

Graylog 检索帮助:
  程序启动时打印的 UUID 与每条消息的 _uuid 字段对应。
  在 Graylog Search 页面查询字段 uuid（GELF 自定义字段 _xxx 检索时去掉下划线前缀）:
      uuid:<UUID>
 例如:
      uuid:3f2a9c1e-4b5d-4e6f-8a7b-9c0d1e2f3a4b
  配合时间范围过滤即可关联该次运行的全部测试日志。
  传输模式随每条消息以 _transport 字段上报（检索字段 transport），可按模式过滤，例如:
      transport:udp
      uuid:3f2a9c1e-4b5d-4e6f-8a7b-9c0d1e2f3a4b AND transport:raw_tcp
)HELP";
}

parse_result parse_args(int argc, char* argv[], options& opts)
{
    auto require_value = [&](int& i, const std::string& opt) -> std::optional<std::string> {
        if (i + 1 >= argc) {
            std::cerr << "缺少参数值: " << opt << "\n";
            return std::nullopt;
        }
        return std::string(argv[++i]);
    };

    for (int i = 1; i < argc; ++i) {
        std::string arg(argv[i]);
        std::string name(arg);
        std::optional<std::string> inline_value;
        const auto eq = arg.find('=');
        if (eq != std::string::npos) {
            name          = arg.substr(0, eq);
            inline_value  = arg.substr(eq + 1);
        }

        auto take = [&](int& idx, const std::string& opt) -> std::optional<std::string> {
            if (inline_value) return inline_value;
            return require_value(idx, opt);
        };

        if (name == "-h" || name == "--help") return parse_result::help;
        if (name == "-H" || name == "--host") {
            auto v = take(i, name);
            if (!v) return parse_result::error;
            opts.host = *v;
        } else if (name == "-p" || name == "--port") {
            auto v = take(i, name);
            if (!v) return parse_result::error;
            opts.port = *v;
        } else if (name == "-t" || name == "--transport") {
            auto v = take(i, name);
            if (!v) return parse_result::error;
            opts.transport = *v;
        } else if (name == "-i" || name == "--interval") {
            auto v = take(i, name);
            if (!v) return parse_result::error;
            try {
                const auto ms = std::stoll(*v);
                if (ms <= 0) throw std::out_of_range("interval");
                opts.interval = std::chrono::milliseconds(ms);
            } catch (...) {
                std::cerr << "无效的 interval: " << *v << "\n";
                return parse_result::error;
            }
        } else if (name == "-n" || name == "--count") {
            auto v = take(i, name);
            if (!v) return parse_result::error;
            try {
                const auto n = std::stoull(*v);
                if (n == 0) throw std::out_of_range("count");
                opts.count = n;
            } catch (...) {
                std::cerr << "无效的 count: " << *v << "\n";
                return parse_result::error;
            }
        } else {
            std::cerr << "未知选项: " << arg << "\n";
            return parse_result::error;
        }
    }

    if (opts.host.empty()) {
        std::cerr << "缺少必填项: --host\n";
        return parse_result::error;
    }
    if (opts.port.empty()) {
        std::cerr << "缺少必填项: --port\n";
        return parse_result::error;
    }
    if (opts.transport != "udp" && opts.transport != "tcp" && opts.transport != "raw_tcp") {
        std::cerr << "无效的 transport: " << opts.transport << "（可选 udp|tcp|raw_tcp）\n";
        return parse_result::error;
    }
    return parse_result::ok;
}

std::string local_hostname()
{
#ifdef _WIN32
    return "gelf-producer";
#else
    char buf[256] = {};
    if (::gethostname(buf, sizeof(buf) - 1) != 0) return "gelf-producer";
    return std::string(buf);
#endif
}

std::string local_time_string(const std::chrono::system_clock::time_point& now)
{
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[32] = {};
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
    std::ostringstream oss;
    oss << buf << '.' << std::setw(3) << std::setfill('0') << ms;
    return oss.str();
}

} // namespace

int main(int argc, char* argv[])
{
    options opts;
    const auto parsed = parse_args(argc, argv, opts);
    if (parsed == parse_result::help) {
        print_help();
        return 0;
    }
    if (parsed == parse_result::error) {
        std::cerr << "参数解析失败，使用 --help 查看用法。\n";
        return 1;
    }

    std::atomic_bool g_stop{false};
    network::io_context_pool::Instance().notify_sys_signal.Connect(
        [&g_stop](std::error_code /*ec*/, int /*signo*/) { g_stop.store(true, std::memory_order_release); });
    network::init_io_context_pool(2);

    network::gelf_client_config cfg;
    cfg.host = opts.host;
    cfg.port = opts.port;
    if (opts.transport == "tcp") {
        cfg.transport = network::gelf_transport::tcp;
    } else if (opts.transport == "raw_tcp") {
        cfg.transport = network::gelf_transport::raw_tcp;
    } else {
        cfg.transport = network::gelf_transport::udp;
    }
    network::gelf_client client(cfg);

    const std::string uuid_str = Fundamental::to_string(Fundamental::GenerateUUID());
    const std::string source   = local_hostname();
    FINFO("gelf producer started, uuid={}, source={}, transport={}, host={}, port={}, interval={}ms, count={}",
          uuid_str,
          source,
          opts.transport,
          opts.host,
          opts.port,
          opts.interval.count(),
          opts.count == 0 ? "unlimited" : std::to_string(opts.count));
    std::cout << "==============================================\n"
              << "  GelfLogProducer 启动\n"
              << "  UUID: " << uuid_str << "\n"
              << "  Graylog Search: uuid:" << uuid_str << "\n"
              << "==============================================\n"
              << std::flush;

    std::uint64_t seq = 0;
    const auto tick   = std::min(opts.interval, std::chrono::milliseconds(200));
    while (!g_stop.load(std::memory_order_acquire)) {
        const auto now    = std::chrono::system_clock::now();
        const auto ts_ms  = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
        const std::string short_message = "test log #" + std::to_string(seq) + " at " + local_time_string(now);
        const bool accepted = client.send(network::make_gelf(source,
                                                             short_message,
                                                             6,
                                                             now,
                                                             "",
                                                             {{"uuid", uuid_str},
                                                              {"transport", opts.transport},
                                                              {"seq", seq},
                                                              {"ts_ms", ts_ms},
                                                              {"app", "gelf-log-producer"}}));
        if (!accepted) {
            FWARN("消息未入队(已停止或队列满), seq={}", seq);
            break;
        }
        ++seq;
        if (opts.count != 0 && seq >= opts.count) break;

        // 分片睡眠，及时响应 Ctrl-C
        auto remain = opts.interval;
        while (remain > std::chrono::milliseconds::zero() && !g_stop.load(std::memory_order_acquire)) {
            const auto slice = std::min(remain, tick);
            std::this_thread::sleep_for(slice);
            remain -= slice;
        }
    }

    FINFO("gelf producer stopping, uuid={}, sent={}", uuid_str, seq);
    client.stop();
    const bool drained = client.wait_drained(std::chrono::seconds(5));
    FINFO("gelf producer stopped, uuid={}, drained={}", uuid_str, drained);
    network::io_context_pool::Instance().stop();
    return 0;
}
