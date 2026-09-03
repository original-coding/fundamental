#pragma once

#include "network/network.hpp"
#include "network/use_asio.hpp"

#include "nlohmann/json.hpp"

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <string>

namespace network
{

/// GELF 传输方式（gelf_transport）。
enum class gelf_transport : std::uint8_t
{
    udp,     ///< GELF UDP：一个数据报一条消息，支持 gzip 压缩与分片
    tcp,     ///< GELF TCP：JSON + '\0' 帧分隔符，长连接
    raw_tcp, ///< Raw TCP：JSON + '\n' 帧分隔符，纯文本行
};

/// gelf_client 配置：必填 transport/host/port，其余全部带默认值。
struct gelf_client_config {
    gelf_transport transport = gelf_transport::udp;
    std::string host;
    std::string port;
    /// gzip 压缩开关，仅 UDP 生效（TCP 的帧分隔符与压缩二进制冲突，协议约束）。
    bool compression_enabled = false;
    network_client_ssl_config ssl_config;
    /// 开启 TLS 时是否校验对端证书，默认校验。
    bool tls_verify_peer = true;
    /// 统一有界队列容量，满时 drop-newest。
    std::size_t queue_capacity = 8192;
    std::chrono::milliseconds connect_timeout{10000};
    /// TCP/Raw TCP 是否启用 keepalive，默认开启。
    bool keepalive_enable = true;
};

/// GELF 日志客户端（异步 fire-and-forget）。
///
/// send() 任意线程可调用，非阻塞：入队成功返回 true，
/// 校验失败 / 队列满 / 已停止返回 false。同一实例绑定池中单个 io_context，保证 FIFO。
class gelf_client {
public:
    explicit gelf_client(gelf_client_config config);
    ~gelf_client();

    gelf_client(const gelf_client&) = delete;
    gelf_client& operator=(const gelf_client&) = delete;

    bool send(const nlohmann::json& msg);

    /// 幂等：只停止接收新消息（此后 send 返回 false），不干预排空；
    /// 已入队消息由既有排空链路自然发送或放弃。
    void stop();

    /// 阻塞等待排空完成：所有已入队消息均已发送或被放弃。
    /// 返回 true 表示排空完成；超时或从 io 线程调用返回 false。
    bool wait_drained(std::chrono::milliseconds timeout = std::chrono::seconds(30));

private:
    struct impl;
    std::shared_ptr<impl> impl_;
    /// 进程退出托管：exitStarted 前置触发 stop()，保证 flush 先于 io 池停止。
    Fundamental::Signal<void()>::GuardType exit_guard_;
};

/// 组装一条符合 GELF 1.1 的 GELF 消息。
///
/// level 默认 6（info）、timestamp 默认当前时间；自定义字段自动加 '_' 前缀。
/// 完整字段校验（level 范围、自定义键名字符集、值非嵌套），非法输入抛 std::invalid_argument。
nlohmann::json make_gelf(std::string host,
                         std::string short_message,
                         int level = 6,
                         std::chrono::system_clock::time_point timestamp = std::chrono::system_clock::now(),
                         std::string full_message = {},
                         std::map<std::string, nlohmann::json> custom_fields = {});

} // namespace network
