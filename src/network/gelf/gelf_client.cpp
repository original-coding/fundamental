#include "network/gelf/gelf_client.hpp"

#include "fundamental/basic/log.h"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <deque>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace network
{
namespace
{

constexpr std::size_t kGelfUdpPayloadMax      = 8192; ///< 单报文/分片数据上限
constexpr std::size_t kGelfChunkHeaderSize    = 12;   ///< 分片头：1e 0f + 8B Message ID + seq/count
constexpr std::size_t kGelfChunkCountMax      = 128;  ///< 服务端重组上限
constexpr std::size_t kGelfChunkedMessageMax  = kGelfUdpPayloadMax * kGelfChunkCountMax;

/// gzip 压缩（zlib deflateInit2，windowBits=15+16 产出 gzip 流）；失败返回 nullopt。
std::optional<std::string> gzip_compress(const std::string& input)
{
    if (input.size() > static_cast<std::size_t>(std::numeric_limits<uInt>::max())) return std::nullopt;

    z_stream stream{};
    if (deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        return std::nullopt;
    }

    std::string out;
    out.resize(deflateBound(&stream, static_cast<uLong>(input.size())));
    stream.next_in   = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
    stream.avail_in  = static_cast<uInt>(input.size());
    stream.next_out  = reinterpret_cast<Bytef*>(out.data());
    stream.avail_out = static_cast<uInt>(out.size());

    const int ret = deflate(&stream, Z_FINISH);
    const bool ok = (ret == Z_STREAM_END);
    out.resize(stream.total_out);
    deflateEnd(&stream);
    if (!ok) return std::nullopt;
    return out;
}

/// 把一条 GELF 载荷切成一到多个 UDP 报文：≤8192 直接发，超限按 GELF 分片切。
/// 返回空 vector 表示超过 128 片（>1MB），调用方应拒绝发送。
std::vector<std::string> build_udp_datagrams(const std::string& payload, std::uint64_t message_id)
{
    if (payload.size() <= kGelfUdpPayloadMax) return {payload};

    const std::size_t chunk_count = (payload.size() + kGelfUdpPayloadMax - 1) / kGelfUdpPayloadMax;
    if (chunk_count > kGelfChunkCountMax) return {};

    std::array<char, 8> id_bytes{};
    for (std::size_t i = 0; i < id_bytes.size(); ++i) {
        id_bytes[id_bytes.size() - 1 - i] = static_cast<char>((message_id >> (i * 8)) & 0xffU);
    }

    std::vector<std::string> out;
    out.reserve(chunk_count);
    const auto count_byte = static_cast<char>(static_cast<std::uint8_t>(chunk_count));
    for (std::size_t seq = 0; seq < chunk_count; ++seq) {
        std::string chunk;
        chunk.reserve(kGelfUdpPayloadMax + kGelfChunkHeaderSize);
        chunk.push_back('\x1e');
        chunk.push_back('\x0f');
        chunk.append(id_bytes.data(), id_bytes.size());
        chunk.push_back(static_cast<char>(static_cast<std::uint8_t>(seq)));
        chunk.push_back(count_byte);
        const std::size_t offset = seq * kGelfUdpPayloadMax;
        const std::size_t len    = std::min(kGelfUdpPayloadMax, payload.size() - offset);
        chunk.append(payload, offset, len);
        out.push_back(std::move(chunk));
    }
    return out;
}

bool is_valid_custom_field_key(const std::string& key)
{
    for (char c : key) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.') continue;
        return false;
    }
    return true;
}

bool validate_gelf_json(const nlohmann::json& msg)
{
    if (!msg.is_object() || msg.empty()) return false;
    for (const char* field : {"version", "host", "short_message"}) {
        const auto it = msg.find(field);
        if (it == msg.end() || !it->is_string()) return false;
        if (it->get_ref<const std::string&>().empty()) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// TCP 流封装：明文 socket 或 TLS stream（握手内置于 async_connect）。
// ---------------------------------------------------------------------------

class tcp_stream : public std::enable_shared_from_this<tcp_stream> {
public:
    enum class mode
    {
        plain,
        tls,
    };

    tcp_stream(asio::io_context& io, mode m, std::shared_ptr<asio::ssl::context> ssl_ctx, bool verify_peer) :
    mode_(m), ssl_ctx_(std::move(ssl_ctx)), verify_peer_(verify_peer)
    {
#ifndef NETWORK_DISABLE_SSL
        if (mode_ == mode::tls) {
            tls_ = std::make_unique<asio::ssl::stream<asio::ip::tcp::socket>>(io, *ssl_ctx_);
            tls_->set_verify_mode(verify_peer_ ? asio::ssl::verify_peer : asio::ssl::verify_none);
            return;
        }
#endif
        plain_ = std::make_unique<asio::ip::tcp::socket>(io);
    }

    bool is_open() const
    {
#ifndef NETWORK_DISABLE_SSL
        if (mode_ == mode::tls) return tls_->next_layer().is_open();
#endif
        return plain_->is_open();
    }

    void cancel()
    {
        std::error_code ec;
#ifndef NETWORK_DISABLE_SSL
        if (mode_ == mode::tls) {
            tls_->next_layer().cancel(ec);
            return;
        }
#endif
        plain_->cancel(ec);
    }

    void close()
    {
        std::error_code ec;
#ifndef NETWORK_DISABLE_SSL
        if (mode_ == mode::tls) {
            tls_->next_layer().cancel(ec);
            tls_->next_layer().close(ec);
            return;
        }
#endif
        plain_->cancel(ec);
        plain_->close(ec);
    }

    template <typename ConnectHandler>
    void async_connect(const asio::ip::tcp::endpoint& ep, ConnectHandler&& handler)
    {
#ifndef NETWORK_DISABLE_SSL
        if (mode_ == mode::tls) {
            auto self = shared_from_this();
            tls_->next_layer().async_connect(ep,
                                             [self, handler = std::forward<ConnectHandler>(handler)](
                                                 const std::error_code& ec) mutable {
                                                 if (ec) {
                                                     handler(ec);
                                                     return;
                                                 }
                                                 self->tls_->async_handshake(asio::ssl::stream_base::client,
                                                                             std::move(handler));
                                             });
            return;
        }
#endif
        plain_->async_connect(ep, std::forward<ConnectHandler>(handler));
    }

    template <typename WriteHandler>
    void async_write(const asio::const_buffer& buffer, WriteHandler&& handler)
    {
#ifndef NETWORK_DISABLE_SSL
        if (mode_ == mode::tls) {
            asio::async_write(*tls_, buffer, std::forward<WriteHandler>(handler));
            return;
        }
#endif
        asio::async_write(*plain_, buffer, std::forward<WriteHandler>(handler));
    }

    void set_keepalive(bool enable)
    {
#ifndef NETWORK_DISABLE_SSL
        if (mode_ == mode::tls) {
            enable_tcp_keep_alive(tls_->next_layer(), enable);
            return;
        }
#endif
        enable_tcp_keep_alive(*plain_, enable);
    }

private:
    mode mode_;
    std::shared_ptr<asio::ssl::context> ssl_ctx_;
    bool verify_peer_ = true;
#ifndef NETWORK_DISABLE_SSL
    std::unique_ptr<asio::ssl::stream<asio::ip::tcp::socket>> tls_;
#endif
    std::unique_ptr<asio::ip::tcp::socket> plain_;
};

} // namespace

nlohmann::json make_gelf(std::string host,
                         std::string short_message,
                         int level,
                         std::chrono::system_clock::time_point timestamp,
                         std::string full_message,
                         std::map<std::string, nlohmann::json> custom_fields)
{
    if (host.empty()) throw std::invalid_argument("make_gelf: host must not be empty");
    if (short_message.empty()) throw std::invalid_argument("make_gelf: short_message must not be empty");
    if (level < 0 || level > 7) throw std::invalid_argument("make_gelf: level must be in [0,7]");

    nlohmann::json j;
    j["version"]       = "1.1";
    j["host"]          = std::move(host);
    j["short_message"] = std::move(short_message);
    j["timestamp"]     = std::chrono::duration<double>(timestamp.time_since_epoch()).count();
    j["level"]         = level;
    if (!full_message.empty()) j["full_message"] = std::move(full_message);

    for (auto& [key, value] : custom_fields) {
        if (key.empty()) throw std::invalid_argument("make_gelf: custom field key must not be empty");
        if (!is_valid_custom_field_key(key)) {
            throw std::invalid_argument("make_gelf: invalid custom field key: " + key);
        }
        const std::string prefixed = "_" + key;
        if (prefixed == "_id") throw std::invalid_argument("make_gelf: custom field '_id' is reserved");
        if (!(value.is_string() || value.is_number() || value.is_boolean())) {
            throw std::invalid_argument("make_gelf: custom field value must be scalar: " + key);
        }
        j[prefixed] = value;
    }
    return j;
}

struct gelf_client::impl : std::enable_shared_from_this<gelf_client::impl> {
    explicit impl(gelf_client_config config) :
    config_(std::move(config)), io_(io_context_pool::Instance().get_io_context()), resolver_(io_) {}

    bool send(const nlohmann::json& msg)
    {
        if (stopped_.load(std::memory_order_acquire)) return false;
        if (!validate_gelf_json(msg)) return false;
        // 新消息入队即允许重试解析（之前解析失败时）。
        resolve_failed_.store(false, std::memory_order_release);

        std::string payload;
        try {
            payload = msg.dump();
        } catch (const std::exception& e) {
            FWARN("gelf_client: 序列化消息失败: {}", e.what());
            return false;
        }

        std::vector<std::string> datagrams;
        if (config_.transport == gelf_transport::udp) {
            if (config_.compression_enabled) {
                auto compressed = gzip_compress(payload);
                if (!compressed) {
                    FWARN("gelf_client: gzip 压缩失败, 丢弃消息");
                    return false;
                }
                payload = std::move(*compressed);
            }

            datagrams = build_udp_datagrams(payload, next_message_id());
            if (datagrams.empty()) {
                FWARN("gelf_client: 消息超过 {} 片(>{}B), 拒绝发送", kGelfChunkCountMax, kGelfChunkedMessageMax);
                return false;
            }
        } else {
            // TCP 系：JSON + 帧分隔符，不支持压缩/分片（协议约束）。
            payload.push_back(config_.transport == gelf_transport::raw_tcp ? '\n' : '\0');
            datagrams.push_back(std::move(payload));
        }

        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            if (queue_.size() >= config_.queue_capacity) {
                FWARN("gelf_client: 队列已满({}), 丢弃最新消息", config_.queue_capacity);
                return false;
            }
            queue_.push_back(std::move(datagrams));
        }
        pending_messages_.fetch_add(1, std::memory_order_release);

        if (!drain_pending_.exchange(true, std::memory_order_acq_rel)) {
            asio::post(io_, [self = shared_from_this()] { self->drain(); });
        }
        return true;
    }

    void stop()
    {
        stopped_.store(true, std::memory_order_release);
    }

    bool wait_drained(std::chrono::milliseconds timeout)
    {
        if (io_context_pool::Instance().running_in_io_thread()) {
            FWARN("gelf_client: wait_drained 不能在 io 线程调用, 会死锁");
            return false;
        }
        std::unique_lock<std::mutex> lock(stop_mutex_);
        if (!stop_cv_.wait_for(lock,
                               timeout,
                               [this] { return pending_messages_.load(std::memory_order_acquire) == 0; })) {
            FWARN("gelf_client: 排空等待超时({}ms)", timeout.count());
            return false;
        }
        return true;
    }

    // 仅 io 线程调用。有界队列 + 单条在途发送，天然保证 FIFO 与内存上界。
    void drain()
    {
        if (config_.transport == gelf_transport::udp) {
            drain_udp();
        } else {
            drain_tcp();
        }
    }

    void drain_udp()
    {
        for (;;) {
            if (sending_ || resolving_) return;
            if (!endpoint_) {
                if (resolve_failed_.load(std::memory_order_acquire)) {
                    // 解析已失败：丢弃队首消息继续排空，避免重试风暴（下次 send 会重置重试）。
                    drop_one_message();
                    if (queue_empty()) break;
                    continue;
                }
                start_resolve();
                return;
            }

            if (current_index_ >= current_datagrams_.size()) {
                if (!current_datagrams_.empty()) on_message_sent();
                if (!pop_next_message()) break;
            }

            if (current_index_ >= current_datagrams_.size()) continue; // 防御：空消息

            if (!ensure_udp_socket()) {
                FWARN("gelf_client: udp socket 不可用, 丢弃一条消息");
                current_index_ = current_datagrams_.size();
                continue;
            }

            sending_ = true;
            auto buffer = std::make_shared<std::string>(std::move(current_datagrams_[current_index_]));
            ++current_index_;
            udp_socket_->async_send_to(asio::buffer(*buffer), *endpoint_,
                                       [self = shared_from_this(), buffer](const std::error_code& ec, std::size_t) {
                                           self->sending_ = false;
                                           if (ec) FWARN("gelf_client: udp 发送失败: {}", ec.message());
                                           self->drain();
                                       });
            return;
        }

        finish_drain();
    }

private:
    std::uint64_t next_message_id()
    {
        const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
                                .count();
        const std::uint64_t counter = message_id_counter_.fetch_add(1, std::memory_order_relaxed);
        return (static_cast<std::uint64_t>(now_ms) << 32) | (counter & 0xffffffffULL);
    }

    bool queue_empty()
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        return queue_.empty();
    }

    void pop_and_discard_one()
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (!queue_.empty()) queue_.pop_front();
    }

    void drop_one_message()
    {
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            if (queue_.empty()) return;
            queue_.pop_front();
        }
        on_message_done();
    }

    void on_message_sent()
    {
        current_datagrams_.clear();
        current_index_ = 0;
        on_message_done();
    }

    void on_message_done()
    {
        const auto left = pending_messages_.fetch_sub(1, std::memory_order_acq_rel);
        if (left == 1) {
            std::lock_guard<std::mutex> lock(stop_mutex_);
            stop_cv_.notify_all();
        }
    }

    bool has_pending_data()
    {
        if (current_index_ < current_datagrams_.size()) return true;
        std::lock_guard<std::mutex> lock(queue_mutex_);
        return !queue_.empty();
    }

    void discard_all_pending()
    {
        std::uint64_t dropped = 0;
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            dropped = queue_.size();
            queue_.clear();
        }
        if (!current_datagrams_.empty()) {
            current_datagrams_.clear();
            current_index_ = 0;
            ++dropped;
        }
        for (std::uint64_t i = 0; i < dropped; ++i) on_message_done();
    }

    void start_resolve()
    {
        resolving_ = true;
        resolver_.async_resolve(config_.host,
                                config_.port,
                                [self = shared_from_this()](const std::error_code& ec,
                                                            asio::ip::udp::resolver::results_type results) {
                                    self->resolving_ = false;
                                    if (ec || results.empty()) {
                                        const std::string reason = ec ? std::string(ec.message()) : "empty results";
                                        FWARN("gelf_client: 解析 {}:{} 失败: {}",
                                              self->config_.host,
                                              self->config_.port,
                                              reason);
                                        self->resolve_failed_.store(true, std::memory_order_release);
                                    } else {
                                        self->endpoint_ = *results.begin();
                                    }
                                    self->drain();
                                });
    }

    bool ensure_udp_socket()
    {
        if (udp_socket_) return true;
        udp_socket_ = std::make_unique<asio::ip::udp::socket>(io_);
        std::error_code ec;
        udp_socket_->open(asio::ip::udp::v4(), ec);
        if (ec) {
            FWARN("gelf_client: udp socket open 失败: {}", ec.message());
            udp_socket_.reset();
            return false;
        }
        return true;
    }

    void close_udp_socket()
    {
        if (!udp_socket_) return;
        std::error_code ec;
        udp_socket_->cancel(ec);
        udp_socket_->close(ec);
        udp_socket_.reset();
    }

    // -----------------------------------------------------------------------
    // GELF TCP：懒连接 + 指数退避重连 + keepalive，JSON '\0' 帧
    // -----------------------------------------------------------------------

    void drain_tcp()
    {
        for (;;) {
            if (tcp_sending_ || tcp_connecting_ ||
                tcp_reconnect_pending_.load(std::memory_order_acquire)) {
                return;
            }
            if (!tcp_endpoint_) {
                start_tcp_resolve();
                return;
            }
            if (!tcp_stream_ || !tcp_stream_->is_open()) {
                if (!prepare_tcp_stream()) {
                    // TLS 配置不可用：丢弃队首消息，日志通道降级为丢弃，不阻塞业务。
                    drop_one_message();
                    if (queue_empty() && current_index_ >= current_datagrams_.size()) break;
                    continue;
                }
                if (!has_pending_data()) break; // 无可发送内容：不空连，收尾关闭
                start_tcp_connect();
                return;
            }

            if (current_index_ >= current_datagrams_.size()) {
                if (!current_datagrams_.empty()) on_message_sent();
                if (!pop_next_message()) break;
            }
            if (current_index_ >= current_datagrams_.size()) continue;

            tcp_sending_ = true;
            auto buffer = std::make_shared<std::string>(std::move(current_datagrams_[current_index_]));
            ++current_index_;
            tcp_stream_->async_write(asio::buffer(*buffer),
                                     [self = shared_from_this(), buffer](const std::error_code& ec, std::size_t) {
                                         self->tcp_sending_ = false;
                                         if (ec) {
                                             FWARN("gelf_client: tcp 发送失败: {}", ec.message());
                                             self->on_message_sent(); // 放弃当前消息
                                             self->close_tcp_socket();
                                             if (!self->stopped_.load(std::memory_order_acquire) &&
                                                 self->has_pending_data()) {
                                                 self->schedule_tcp_reconnect();
                                             }
                                         } else {
                                             self->reconnect_delay_ = std::chrono::seconds(1);
                                         }
                                         self->drain();
                                     });
            return;
        }
        finish_drain();
    }

    void start_tcp_resolve()
    {
        tcp_resolver_.async_resolve(config_.host,
                                    config_.port,
                                    [self = shared_from_this()](const std::error_code& ec,
                                                                asio::ip::tcp::resolver::results_type results) {
                                        if (ec || results.empty()) {
                                            FWARN("gelf_client: tcp 解析 {}:{} 失败: {}",
                                                  self->config_.host,
                                                  self->config_.port,
                                                  ec ? std::string(ec.message()) : "empty results");
                                            self->schedule_tcp_reconnect();
                                            return;
                                        }
                                        self->tcp_endpoint_ = *results.begin();
                                        self->drain();
                                    });
    }

    void start_tcp_connect()
    {
        if (tcp_connecting_ || tcp_reconnect_pending_.load(std::memory_order_acquire)) return;
        if (!tcp_endpoint_) {
            start_tcp_resolve();
            return;
        }
        if (!tcp_stream_ || tcp_stream_->is_open()) return;

        tcp_connecting_ = true;
        const std::uint64_t attempt = ++tcp_connect_attempt_;

        auto timeout = std::make_shared<asio::steady_timer>(io_);
        timeout->expires_after(config_.connect_timeout);
        timeout->async_wait([self = shared_from_this(), timeout, attempt](const std::error_code& ec) {
            if (ec) return;
            if (attempt == self->tcp_connect_attempt_ && self->tcp_connecting_) {
                FWARN("gelf_client: tcp 连接超时, 取消");
                if (self->tcp_stream_) self->tcp_stream_->cancel();
            }
        });

        tcp_stream_->async_connect(*tcp_endpoint_,
                                   [self = shared_from_this(), timeout, attempt](const std::error_code& ec) {
                                       if (attempt != self->tcp_connect_attempt_) return;
                                       timeout->cancel();
                                       self->tcp_connecting_ = false;
                                       if (!ec) {
                                           if (self->config_.keepalive_enable) {
                                               self->tcp_stream_->set_keepalive(true);
                                           }
                                           self->reconnect_delay_ = std::chrono::seconds(1);
                                           self->drain();
                                       } else {
                                           FWARN("gelf_client: tcp 连接/握手失败: {}", ec.message());
                                           self->close_tcp_socket();
                                           if (self->stopped_.load(std::memory_order_acquire)) {
                                               self->discard_all_pending(); // 已停止且连接失败：放弃剩余队列
                                           } else if (self->has_pending_data()) {
                                               self->schedule_tcp_reconnect();
                                           }
                                           self->drain();
                                       }
                                   });
    }

    void schedule_tcp_reconnect()
    {
        if (tcp_reconnect_pending_.load(std::memory_order_acquire)) return;
        if (stopped_.load(std::memory_order_acquire)) return;
        tcp_reconnect_pending_.store(true, std::memory_order_release);
        reconnect_timer_.expires_after(reconnect_delay_);
        reconnect_delay_ = std::min(reconnect_delay_ * 2, std::chrono::milliseconds{30000});
        reconnect_timer_.async_wait([self = shared_from_this()](const std::error_code& ec) {
            if (ec) return;
            self->tcp_reconnect_pending_.store(false, std::memory_order_release);
            self->drain();
        });
    }

    void close_tcp_socket()
    {
        if (!tcp_stream_) return;
        tcp_stream_->close();
    }

    bool prepare_tcp_stream()
    {
        if (tcp_stream_ && tcp_stream_->is_open()) return true;
        tcp_stream_.reset();
        if (tls_config_failed_) return false;
        if (tls_enabled()) {
            if (!ssl_context_) {
                config_.ssl_config.preload();
                if (config_.ssl_config.load_exception) {
                    tls_config_failed_ = true;
                    FWARN("gelf_client: TLS 配置加载失败");
                    return false;
                }
                ssl_context_ = config_.ssl_config.ssl_context;
            }
            tcp_stream_ =
                std::make_shared<tcp_stream>(io_, tcp_stream::mode::tls, ssl_context_, config_.tls_verify_peer);
        } else {
            tcp_stream_ = std::make_shared<tcp_stream>(io_, tcp_stream::mode::plain, nullptr, false);
        }
        return true;
    }

    bool tls_enabled() const
    {
#ifndef NETWORK_DISABLE_SSL
        return !config_.ssl_config.disable_ssl;
#else
        return false;
#endif
    }

    void finish_drain()
    {
        drain_pending_.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            if (!queue_.empty() && !drain_pending_.exchange(true, std::memory_order_acq_rel)) {
                asio::post(io_, [self = shared_from_this()] { self->drain(); });
            }
        }
        if (stopped_.load(std::memory_order_acquire)) {
            close_udp_socket();
            close_tcp_socket();
        }
    }

    bool pop_next_message()
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (queue_.empty()) return false;
        current_datagrams_ = std::move(queue_.front());
        queue_.pop_front();
        current_index_ = 0;
        return true;
    }

    gelf_client_config config_;
    asio::io_context& io_;
    asio::ip::udp::resolver resolver_;
    asio::ip::tcp::resolver tcp_resolver_{io_};
    std::unique_ptr<asio::ip::udp::socket> udp_socket_;
    std::shared_ptr<tcp_stream> tcp_stream_;
    std::shared_ptr<asio::ssl::context> ssl_context_;
    std::optional<asio::ip::udp::endpoint> endpoint_;
    std::optional<asio::ip::tcp::endpoint> tcp_endpoint_;
    std::deque<std::vector<std::string>> queue_;
    std::mutex queue_mutex_;
    std::mutex stop_mutex_;
    std::condition_variable stop_cv_;
    std::atomic<std::uint64_t> pending_messages_{0};
    std::atomic_bool stopped_{false};
    std::atomic_bool drain_pending_{false};
    std::atomic_bool resolve_failed_{false};
    std::atomic_bool tcp_reconnect_pending_{false};
    std::atomic<std::uint64_t> message_id_counter_{0};
    asio::steady_timer reconnect_timer_{io_};
    std::chrono::milliseconds reconnect_delay_{1000};
    std::vector<std::string> current_datagrams_; ///< 仅 io 线程访问
    std::size_t current_index_ = 0;              ///< 仅 io 线程访问
    bool sending_   = false; ///< 仅 io 线程访问
    bool resolving_ = false; ///< 仅 io 线程访问
    bool tcp_sending_   = false; ///< 仅 io 线程访问
    bool tcp_connecting_ = false; ///< 仅 io 线程访问
    bool tls_config_failed_ = false; ///< 仅 io 线程访问
    std::uint64_t tcp_connect_attempt_ = 0; ///< 仅 io 线程访问
};

gelf_client::gelf_client(gelf_client_config config) :
impl_(std::make_shared<impl>(std::move(config))),
exit_guard_(Fundamental::Application::Instance().exitStarted.GuardConnect(
    [weak = std::weak_ptr<impl>(impl_)]() {
        if (auto self = weak.lock()) self->stop();
    },
    /*append_mode=*/false))
{
}

gelf_client::~gelf_client() = default;

bool gelf_client::send(const nlohmann::json& msg)
{
    return impl_->send(msg);
}

void gelf_client::stop()
{
    impl_->stop();
}

bool gelf_client::wait_drained(std::chrono::milliseconds timeout)
{
    return impl_->wait_drained(timeout);
}

} // namespace network
