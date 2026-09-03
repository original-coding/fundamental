// gelf_client 单元测试：make_gelf 校验、send 校验、三种传输的字节级行为、
// 压缩/分片、TLS、有界队列与生命周期。
//
// io 池以单 io_context、单线程启动（init_io_context_pool(0)），
// 测试可确定性控制排空节奏，全部走公共 API 驱动。

#include <gtest/gtest.h>

#include <zlib.h>

#include "network/gelf/gelf_client.hpp"
#include "network/gelf/test_certs.hpp"
#include "network/io_context_pool.hpp"

#include "nlohmann/json.hpp"

#include <array>
#include <chrono>
#include <cstring>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifndef _WIN32
    #include <sys/socket.h>
    #include <sys/time.h>
#endif

using namespace std::chrono_literals;

namespace
{

// ---------------------------------------------------------------------------
// 集成测试配置：读取执行文件同目录的 .env（可选）。缺失时只跑本地 mock 流程。
// ---------------------------------------------------------------------------

std::map<std::string, std::string> g_integration_env;

std::map<std::string, std::string> load_env_file(const std::string& path)
{
    std::map<std::string, std::string> out;
    std::ifstream in(path);
    if (!in) return out;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line.front() == '#') continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        auto trim = [](std::string s) {
            const auto first = s.find_first_not_of(" \t\r");
            if (first == std::string::npos) return std::string{};
            const auto last = s.find_last_not_of(" \t\r");
            return s.substr(first, last - first + 1);
        };
        out[trim(line.substr(0, eq))] = trim(line.substr(eq + 1));
    }
    return out;
}

std::string env_value(const char* key, const std::string& fallback = {})
{
    const auto it = g_integration_env.find(key);
    return it == g_integration_env.end() ? fallback : it->second;
}

bool integration_enabled()
{
    return env_value("GELF_INTEGRATION_ENABLE") == "1";
}

// ---------------------------------------------------------------------------
// UDP 接收端：非阻塞 loopback socket，作为 mock 端点。
// ---------------------------------------------------------------------------

class UdpReceiver {
public:
    UdpReceiver() : socket_(io_)
    {
        socket_.open(asio::ip::udp::v4());
        socket_.bind(asio::ip::udp::endpoint(asio::ip::udp::v4(), 0));
        // 突发分片（约 25 片 × 8KB）时避免接收缓冲溢出丢包
        socket_.set_option(asio::socket_base::receive_buffer_size(1 << 20));
        socket_.native_non_blocking(true);
#ifndef _WIN32
        // 兜底：即使 native 非阻塞未生效，receive 也最多阻塞 100ms，避免测试线程无限挂起。
        timeval tv{0, 100000};
        ::setsockopt(socket_.native_handle(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
    }

    std::uint16_t port() const
    {
        return socket_.local_endpoint().port();
    }

    bool try_recv(std::string& out)
    {
        std::array<char, 65536> buf{};
        std::error_code ec;
        const std::size_t n = socket_.receive(asio::buffer(buf), 0, ec);
        if (ec == asio::error::would_block || ec == asio::error::try_again) return false;
        if (ec) return false;
        out.assign(buf.data(), n);
        return true;
    }

private:
    asio::io_context io_;
    asio::ip::udp::socket socket_;
};

// ---------------------------------------------------------------------------
// TCP mock 服务端：非阻塞 listener + 已连接 socket，按 '\0' 切帧。
// ---------------------------------------------------------------------------

class TcpMockServer {
public:
    explicit TcpMockServer(char delimiter = '\0') : acceptor_(io_), delimiter_(delimiter)
    {
        acceptor_.open(asio::ip::tcp::v4());
        acceptor_.bind(asio::ip::tcp::endpoint(asio::ip::tcp::v4(), 0));
        acceptor_.listen();
        acceptor_.non_blocking(true);
    }

    ~TcpMockServer()
    {
        close_all();
    }

    std::uint16_t port() const
    {
        return acceptor_.local_endpoint().port();
    }

    std::size_t accept_count() const
    {
        return total_accepts_;
    }

    /// 收取所有可读数据并按 '\0' 切帧；返回新帧数。
    std::size_t poll()
    {
        for (;;) {
            auto client = std::make_unique<asio::ip::tcp::socket>(io_);
            std::error_code ec;
            acceptor_.accept(*client, ec);
            if (ec) break; // would_block 等
            client->non_blocking(true);
            buffers_.push_back({});
            clients_.push_back(std::move(client));
            ++total_accepts_;
        }

        std::size_t new_frames = 0;
        for (std::size_t i = 0; i < clients_.size(); ++i) {
            std::array<char, 65536> buf{};
            std::error_code ec;
            const std::size_t n = clients_[i]->receive(asio::buffer(buf), 0, ec);
            if (ec == asio::error::would_block || ec == asio::error::try_again) continue;
            if (ec) continue;
            buffers_[i].append(buf.data(), n);
            for (;;) {
                const auto pos = buffers_[i].find(delimiter_);
                if (pos == std::string::npos) break;
                frames_.push_back(buffers_[i].substr(0, pos));
                buffers_[i].erase(0, pos + 1);
                ++new_frames;
            }
        }
        return new_frames;
    }

    std::vector<std::string> take_frames()
    {
        return std::exchange(frames_, {});
    }

    void close_all()
    {
        for (auto& c : clients_) {
            std::error_code ec;
            c->set_option(asio::socket_base::linger(true, 0), ec); // 强制 RST：断线后客户端写入立即失败
            c->close(ec);
        }
        clients_.clear();
        buffers_.clear();
    }

private:
    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_;
    std::vector<std::unique_ptr<asio::ip::tcp::socket>> clients_;
    std::vector<std::string> buffers_;
    std::vector<std::string> frames_;
    std::size_t total_accepts_ = 0;
    char delimiter_;
};

bool wait_for_datagrams(UdpReceiver& receiver, std::vector<std::string>& out, std::size_t count)
{
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (out.size() < count && std::chrono::steady_clock::now() < deadline) {
        std::string data;
        if (receiver.try_recv(data)) {
            out.push_back(std::move(data));
        } else {
            std::this_thread::sleep_for(1ms);
        }
    }
    return out.size() >= count;
}

bool wait_for_frames(TcpMockServer& server, std::vector<std::string>& out, std::size_t count)
{
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (out.size() < count && std::chrono::steady_clock::now() < deadline) {
        server.poll();
        auto frames = server.take_frames();
        out.insert(out.end(), frames.begin(), frames.end());
        if (out.size() < count) std::this_thread::sleep_for(1ms);
    }
    return out.size() >= count;
}

// ---------------------------------------------------------------------------
// TLS mock 服务端：独立 io_context + 线程，自签证书，支持可选客户端证书校验。
// ---------------------------------------------------------------------------

class TlsMockServer {
public:
    using ssl_socket = asio::ssl::stream<asio::ip::tcp::socket>;

    explicit TlsMockServer(char delimiter = '\0', bool request_client_cert = false) :
    acceptor_(io_), ssl_ctx_(asio::ssl::context::tlsv13), delimiter_(delimiter)
    {
        ssl_ctx_.use_certificate_chain(asio::buffer(gelf_test_certs::kServerCert,
                                                    std::strlen(gelf_test_certs::kServerCert)));
        ssl_ctx_.use_private_key(asio::buffer(gelf_test_certs::kServerKey, std::strlen(gelf_test_certs::kServerKey)),
                                 asio::ssl::context::pem);
        if (request_client_cert) {
            ssl_ctx_.set_verify_mode(asio::ssl::verify_peer | asio::ssl::verify_fail_if_no_peer_cert);
            ssl_ctx_.add_certificate_authority(asio::buffer(gelf_test_certs::kCaCert,
                                                            std::strlen(gelf_test_certs::kCaCert)));
        }
        acceptor_.open(asio::ip::tcp::v4());
        acceptor_.bind(asio::ip::tcp::endpoint(asio::ip::tcp::v4(), 0));
        acceptor_.listen();
        do_accept(); // 先注册 async_accept，再启动 run：避免 run() 空转直接返回
        thread_     = std::thread([this] { io_.run(); });
    }

    ~TlsMockServer()
    {
        io_.stop();
        if (thread_.joinable()) thread_.join();
    }

    std::uint16_t port() const
    {
        return acceptor_.local_endpoint().port();
    }

    std::size_t accept_count() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return accepted_;
    }

    std::vector<std::string> take_frames()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return std::exchange(frames_, {});
    }

private:
    void do_accept()
    {
        acceptor_.async_accept([this](const std::error_code& ec, asio::ip::tcp::socket sock) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                ++accepted_;
            }
            if (!ec) {
                auto stream = std::make_shared<ssl_socket>(std::move(sock), ssl_ctx_);
                streams_.push_back(stream);
                stream->async_handshake(asio::ssl::stream_base::server,
                                        [this, stream](const std::error_code& hec) {
                                            if (hec) {
                                                std::error_code ignore;
                                                stream->next_layer().close(ignore);
                                                return;
                                            }
                                            async_read_frame(stream);
                                        });
            }
            do_accept();
        });
    }

    void async_read_frame(const std::shared_ptr<ssl_socket>& stream)
    {
        auto buffer = std::make_shared<asio::streambuf>();
        asio::async_read_until(*stream,
                               *buffer,
                               delimiter_,
                               [this, stream, buffer](const std::error_code& ec, std::size_t) {
                                   if (ec) {
                                       std::error_code ignore;
                                       stream->next_layer().close(ignore);
                                       return;
                                   }
                                   std::istream is(buffer.get());
                                   std::string frame;
                                   std::getline(is, frame, delimiter_);
                                   {
                                       std::lock_guard<std::mutex> lock(mutex_);
                                       frames_.push_back(std::move(frame));
                                   }
                                   async_read_frame(stream);
                               });
    }

    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_;
    asio::ssl::context ssl_ctx_;
    std::thread thread_;
    char delimiter_;
    std::vector<std::shared_ptr<ssl_socket>> streams_;
    mutable std::mutex mutex_;
    std::vector<std::string> frames_;
    std::size_t accepted_ = 0;
};

bool wait_for_tls_frames(TlsMockServer& server, std::vector<std::string>& out, std::size_t count)
{
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (out.size() < count && std::chrono::steady_clock::now() < deadline) {
        auto frames = server.take_frames();
        out.insert(out.end(), frames.begin(), frames.end());
        if (out.size() < count) std::this_thread::sleep_for(1ms);
    }
    return out.size() >= count;
}

// 把内嵌 PEM 写到临时文件（客户端配置走文件路径，与生产用法一致）。
class TempCertFiles {
public:
    TempCertFiles()
    {
        write("ca.crt", gelf_test_certs::kCaCert);
        write("client.crt", gelf_test_certs::kClientCert);
        write("client.key", gelf_test_certs::kClientKey);
        write("wrong-ca.crt", gelf_test_certs::kWrongCaCert);
    }

    ~TempCertFiles()
    {
        for (const auto& path : paths_) std::filesystem::remove(path);
    }

    const std::string& ca() const { return paths_[0]; }
    const std::string& client_cert() const { return paths_[1]; }
    const std::string& client_key() const { return paths_[2]; }
    const std::string& wrong_ca() const { return paths_[3]; }

private:
    void write(const std::string& name, const char* content)
    {
        const auto path = std::filesystem::temp_directory_path() / ("gelf-" + name);
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << content;
        paths_.push_back(path.string());
    }

    std::vector<std::string> paths_;
};

// ---------------------------------------------------------------------------
// gzip 工具（测试侧独立实现，验证线上字节）
// ---------------------------------------------------------------------------

std::string gzip_now(const std::string& input)
{
    z_stream stream{};
    EXPECT_EQ(deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY), Z_OK);
    stream.next_in  = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
    stream.avail_in = static_cast<uInt>(input.size());
    std::string out;
    out.resize(deflateBound(&stream, static_cast<uLong>(input.size())));
    stream.next_out  = reinterpret_cast<Bytef*>(out.data());
    stream.avail_out = static_cast<uInt>(out.size());
    EXPECT_EQ(deflate(&stream, Z_FINISH), Z_STREAM_END);
    out.resize(stream.total_out);
    deflateEnd(&stream);
    return out;
}

std::string gunzip(const std::string& input)
{
    z_stream stream{};
    EXPECT_EQ(inflateInit2(&stream, 15 + 16), Z_OK);
    std::string out;
    out.resize(input.size() * 4 + 1024);
    stream.next_in  = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
    stream.avail_in = static_cast<uInt>(input.size());
    int ret = Z_OK;
    do {
        if (stream.total_out >= out.size()) out.resize(out.size() * 2);
        stream.next_out  = reinterpret_cast<Bytef*>(out.data() + stream.total_out);
        stream.avail_out = static_cast<uInt>(out.size() - stream.total_out);
        ret              = inflate(&stream, Z_NO_FLUSH);
    } while (ret == Z_OK);
    EXPECT_EQ(ret, Z_STREAM_END);
    out.resize(stream.total_out);
    inflateEnd(&stream);
    return out;
}

std::string random_printable(std::size_t n)
{
    std::string out;
    out.resize(n);
    std::uint32_t state = 0x9e3779b9u;
    for (char& c : out) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        c = static_cast<char>('!' + (state % 95));
    }
    return out;
}

// ---------------------------------------------------------------------------
// IO 门闩：阻塞 io 线程直到 release()（析构自动释放，测试失败也不挂死）。
// ---------------------------------------------------------------------------

class IoGate {
public:
    explicit IoGate(asio::io_context& ctx)
    {
        release_promise_ = std::make_shared<std::promise<void>>();
        auto started     = std::make_shared<std::promise<void>>();
        auto release_future = release_promise_->get_future();
        asio::post(ctx,
                   [started, release_future = std::move(release_future)]() mutable {
                       started->set_value();
                       release_future.wait();
                   });
        started->get_future().wait();
    }

    ~IoGate()
    {
        release();
    }

    void release()
    {
        auto p = std::move(release_promise_);
        if (p) p->set_value();
    }

private:
    std::shared_ptr<std::promise<void>> release_promise_;
};

network::gelf_client_config make_udp_config(std::uint16_t port, std::size_t queue_capacity = 8192)
{
    network::gelf_client_config cfg;
    cfg.transport      = network::gelf_transport::udp;
    cfg.host           = "127.0.0.1";
    cfg.port           = std::to_string(port);
    cfg.queue_capacity = queue_capacity;
    return cfg;
}

network::gelf_client_config make_tcp_config(std::uint16_t port)
{
    network::gelf_client_config cfg;
    cfg.transport = network::gelf_transport::tcp;
    cfg.host      = "127.0.0.1";
    cfg.port      = std::to_string(port);
    cfg.connect_timeout = 200ms;
    return cfg;
}

network::gelf_client_config make_raw_tcp_config(std::uint16_t port)
{
    auto cfg      = make_tcp_config(port);
    cfg.transport = network::gelf_transport::raw_tcp;
    return cfg;
}

network::gelf_client_config make_tls_config(std::uint16_t port, bool verify_peer)
{
    auto cfg                 = make_tcp_config(port);
    cfg.ssl_config.disable_ssl = false;
    cfg.tls_verify_peer      = verify_peer;
    return cfg;
}

// ---------------------------------------------------------------------------
// make_gelf
// ---------------------------------------------------------------------------

TEST(MakeGelfTest, Defaults)
{
    const auto j = network::make_gelf("app-01", "hello");
    EXPECT_EQ(j["version"], "1.1");
    EXPECT_EQ(j["host"], "app-01");
    EXPECT_EQ(j["short_message"], "hello");
    EXPECT_EQ(j["level"], 6);
    EXPECT_TRUE(j["timestamp"].is_number());
    EXPECT_EQ(j.find("full_message"), j.end());
}

TEST(MakeGelfTest, FullMessageAndCustomFields)
{
    const auto now = std::chrono::system_clock::now();
    const auto j   = network::make_gelf("app-01",
                                     "payment failed",
                                     3,
                                     now,
                                     "stack trace",
                                     {{"app", "pay-svc"}, {"count", 42}, {"ok", true}});
    EXPECT_EQ(j["version"], "1.1");
    EXPECT_EQ(j["level"], 3);
    EXPECT_EQ(j["full_message"], "stack trace");
    EXPECT_EQ(j["timestamp"], std::chrono::duration<double>(now.time_since_epoch()).count());
    EXPECT_EQ(j["_app"], "pay-svc");
    EXPECT_EQ(j["_count"], 42);
    EXPECT_EQ(j["_ok"], true);
}

TEST(MakeGelfTest, InvalidInputs)
{
    const auto now = std::chrono::system_clock::now();
    EXPECT_THROW(network::make_gelf("", "m"), std::invalid_argument);
    EXPECT_THROW(network::make_gelf("h", ""), std::invalid_argument);
    EXPECT_THROW(network::make_gelf("h", "m", -1), std::invalid_argument);
    EXPECT_THROW(network::make_gelf("h", "m", 8), std::invalid_argument);
    EXPECT_THROW(network::make_gelf("h", "m", 6, now, "", {{"", 1}}), std::invalid_argument);
    EXPECT_THROW(network::make_gelf("h", "m", 6, now, "", {{"id", 1}}), std::invalid_argument);
    EXPECT_THROW(network::make_gelf("h", "m", 6, now, "", {{"bad key", 1}}), std::invalid_argument);
    EXPECT_THROW(network::make_gelf("h", "m", 6, now, "", {{"nested", nlohmann::json{{"a", 1}}}}),
                 std::invalid_argument);
}

// ---------------------------------------------------------------------------
// send 校验（不依赖网络）
// ---------------------------------------------------------------------------

TEST(GelfClientApiTest, SendRejectsInvalidMessages)
{
    network::gelf_client client(make_udp_config(1));
    EXPECT_FALSE(client.send(nlohmann::json::object()));
    EXPECT_FALSE(client.send(nlohmann::json{{"version", "1.1"}}));
    EXPECT_FALSE(client.send(nlohmann::json{{"version", "1.1"}, {"host", "h"}}));
    EXPECT_FALSE(client.send(nlohmann::json{{"version", "1.1"}, {"host", ""}, {"short_message", "s"}}));
    EXPECT_FALSE(client.send(nlohmann::json{{"version", "1.1"}, {"host", "h"}, {"short_message", ""}}));
    EXPECT_TRUE(client.send(nlohmann::json{{"version", "1.1"}, {"host", "h"}, {"short_message", "s"}}));
}

// ---------------------------------------------------------------------------
// UDP 最小链路
// ---------------------------------------------------------------------------

TEST(GelfClientUdpTest, SendMinimalMessage)
{
    UdpReceiver receiver;
    network::gelf_client client(make_udp_config(receiver.port()));

    ASSERT_TRUE(client.send(network::make_gelf("test-host", "hello gelf")));

    std::vector<std::string> datagrams;
    ASSERT_TRUE(wait_for_datagrams(receiver, datagrams, 1));
    const auto j = nlohmann::json::parse(datagrams[0]);
    EXPECT_EQ(j["version"], "1.1");
    EXPECT_EQ(j["host"], "test-host");
    EXPECT_EQ(j["short_message"], "hello gelf");
    EXPECT_EQ(j["level"], 6);
    EXPECT_TRUE(j["timestamp"].is_number());
}

TEST(GelfClientUdpTest, FifoOrder)
{
    UdpReceiver receiver;
    network::gelf_client client(make_udp_config(receiver.port()));

    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(client.send(network::make_gelf("test-host", "msg-" + std::to_string(i))));
    }

    std::vector<std::string> datagrams;
    ASSERT_TRUE(wait_for_datagrams(receiver, datagrams, 3));
    for (std::size_t i = 0; i < datagrams.size(); ++i) {
        const auto j = nlohmann::json::parse(datagrams[i]);
        EXPECT_EQ(j["short_message"], "msg-" + std::to_string(i));
    }
}

TEST(GelfClientUdpTest, ChunkedMessage)
{
    UdpReceiver receiver;
    network::gelf_client client(make_udp_config(receiver.port()));
    const std::string big = std::string(9000, 'a');
    ASSERT_TRUE(client.send(network::make_gelf("test-host", big)));

    constexpr std::size_t expected_chunks = 2;
    std::vector<std::string> datagrams;
    ASSERT_TRUE(wait_for_datagrams(receiver, datagrams, expected_chunks));
    ASSERT_EQ(datagrams.size(), expected_chunks);

    for (std::size_t i = 0; i < datagrams.size(); ++i) {
        const auto& d = datagrams[i];
        ASSERT_GE(d.size(), 12u);
        EXPECT_EQ(static_cast<unsigned char>(d[0]), 0x1e);
        EXPECT_EQ(static_cast<unsigned char>(d[1]), 0x0f);
        EXPECT_EQ(static_cast<unsigned char>(d[10]), i);
        EXPECT_EQ(static_cast<unsigned char>(d[11]), expected_chunks);
    }
    // 同一消息所有分片 Message ID 一致
    EXPECT_EQ(datagrams[0].substr(2, 8), datagrams[1].substr(2, 8));

    std::string reassembled = datagrams[0].substr(12) + datagrams[1].substr(12);
    const auto j            = nlohmann::json::parse(reassembled);
    EXPECT_EQ(j["short_message"], big);
}

TEST(GelfClientUdpTest, TooLargeRejected)
{
    UdpReceiver receiver;
    network::gelf_client client(make_udp_config(receiver.port()));
    const std::size_t oversized = 128 * 8192 + 64;
    EXPECT_FALSE(client.send(network::make_gelf("test-host", std::string(oversized, 'a'))));
}

TEST(GelfClientUdpTest, TooLargeRejectedEvenWithCompression)
{
    UdpReceiver receiver;
    auto cfg            = make_udp_config(receiver.port());
    cfg.compression_enabled = true;
    network::gelf_client client(cfg);
    // 伪随机内容可被 gzip 压到约 83%，2MB 压缩后仍远超 1MB，必然超 128 片
    const std::size_t oversized = 2 * 128 * 8192 + 64;
    EXPECT_FALSE(client.send(network::make_gelf("test-host", random_printable(oversized))));
}

TEST(GelfClientUdpTest, GzipCompressionMagic)
{
    UdpReceiver receiver;
    auto cfg                = make_udp_config(receiver.port());
    cfg.compression_enabled = true;
    network::gelf_client client(cfg);
    ASSERT_TRUE(client.send(network::make_gelf("test-host", "hello gelf")));

    std::vector<std::string> datagrams;
    ASSERT_TRUE(wait_for_datagrams(receiver, datagrams, 1));
    ASSERT_GE(datagrams[0].size(), 2u);
    EXPECT_EQ(static_cast<unsigned char>(datagrams[0][0]), 0x1f);
    EXPECT_EQ(static_cast<unsigned char>(datagrams[0][1]), 0x8b);

    const auto j = nlohmann::json::parse(gunzip(datagrams[0]));
    EXPECT_EQ(j["short_message"], "hello gelf");
}

TEST(GelfClientUdpTest, CompressionThenChunking)
{
    UdpReceiver receiver;
    auto cfg                = make_udp_config(receiver.port());
    cfg.compression_enabled = true;
    network::gelf_client client(cfg);
    const std::string payload = random_printable(200000);
    const auto msg            = network::make_gelf("test-host", payload);
    const std::string expected_gzip = gzip_now(msg.dump());
    const std::size_t expected_chunks = (expected_gzip.size() + 8191) / 8192;
    ASSERT_GT(expected_chunks, 1u);

    ASSERT_TRUE(client.send(msg));

    std::vector<std::string> datagrams;
    ASSERT_TRUE(wait_for_datagrams(receiver, datagrams, expected_chunks));
    ASSERT_EQ(datagrams.size(), expected_chunks);
    // 压缩后仍超限 → 先分片：报文以 12 字节分片头开头，gzip 魔数在头之后
    EXPECT_EQ(static_cast<unsigned char>(datagrams[0][0]), 0x1e);
    EXPECT_EQ(static_cast<unsigned char>(datagrams[0][1]), 0x0f);
    EXPECT_EQ(static_cast<unsigned char>(datagrams[0][12]), 0x1f);
    EXPECT_EQ(static_cast<unsigned char>(datagrams[0][13]), 0x8b);

    std::string compressed;
    for (const auto& d : datagrams) compressed += d.substr(12);
    EXPECT_EQ(compressed, expected_gzip);
    const auto j = nlohmann::json::parse(gunzip(compressed));
    EXPECT_EQ(j["short_message"], payload);
}

// ---------------------------------------------------------------------------
// GELF TCP
// ---------------------------------------------------------------------------

TEST(GelfClientTcpTest, SendMinimalMessage)
{
    TcpMockServer server;
    network::gelf_client client(make_tcp_config(server.port()));
    ASSERT_TRUE(client.send(network::make_gelf("test-host", "hello tcp")));

    std::vector<std::string> frames;
    ASSERT_TRUE(wait_for_frames(server, frames, 1));
    const auto j = nlohmann::json::parse(frames[0]);
    EXPECT_EQ(j["host"], "test-host");
    EXPECT_EQ(j["short_message"], "hello tcp");
}

TEST(GelfClientTcpTest, FifoOrder)
{
    TcpMockServer server;
    network::gelf_client client(make_tcp_config(server.port()));
    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(client.send(network::make_gelf("test-host", "tcp-msg-" + std::to_string(i))));
    }

    std::vector<std::string> frames;
    ASSERT_TRUE(wait_for_frames(server, frames, 3));
    for (std::size_t i = 0; i < frames.size(); ++i) {
        EXPECT_EQ(nlohmann::json::parse(frames[i])["short_message"], "tcp-msg-" + std::to_string(i));
    }
}

TEST(GelfClientTcpTest, LazyConnect)
{
    TcpMockServer server;
    network::gelf_client client(make_tcp_config(server.port()));
    std::this_thread::sleep_for(200ms);
    EXPECT_EQ(server.accept_count(), 0u); // 未 send 不建连

    ASSERT_TRUE(client.send(network::make_gelf("test-host", "wake")));
    std::vector<std::string> frames;
    ASSERT_TRUE(wait_for_frames(server, frames, 1));
    EXPECT_EQ(server.accept_count(), 1u);
}

TEST(GelfClientTcpTest, ReconnectAfterDisconnect)
{
    TcpMockServer server;
    network::gelf_client client(make_tcp_config(server.port()));
    ASSERT_TRUE(client.send(network::make_gelf("test-host", "m1")));

    std::vector<std::string> frames;
    ASSERT_TRUE(wait_for_frames(server, frames, 1));

    server.close_all(); // 服务端断开
    EXPECT_EQ(server.accept_count(), 1u);

    // 断线期间发送：触发写失败 → 指数退避重连
    ASSERT_TRUE(client.send(network::make_gelf("test-host", "m2")));
    ASSERT_TRUE(client.send(network::make_gelf("test-host", "m3")));

    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (server.accept_count() < 2 && std::chrono::steady_clock::now() < deadline) {
        server.poll();
        std::this_thread::sleep_for(10ms);
    }
    ASSERT_GE(server.accept_count(), 2u); // 已自动重连

    ASSERT_TRUE(client.send(network::make_gelf("test-host", "m4")));
    std::vector<std::string> after;
    ASSERT_TRUE(wait_for_frames(server, after, 2)); // 重连后补发 m3 + 新发 m4
    EXPECT_EQ(nlohmann::json::parse(after[0])["short_message"], "m3");
    EXPECT_EQ(nlohmann::json::parse(after[1])["short_message"], "m4");
}

// ---------------------------------------------------------------------------
// Raw TCP
// ---------------------------------------------------------------------------

TEST(GelfClientRawTcpTest, SendMinimalMessage)
{
    TcpMockServer server('\n');
    network::gelf_client client(make_raw_tcp_config(server.port()));
    ASSERT_TRUE(client.send(network::make_gelf("test-host", "hello raw")));

    std::vector<std::string> frames;
    ASSERT_TRUE(wait_for_frames(server, frames, 1));
    const auto j = nlohmann::json::parse(frames[0]);
    EXPECT_EQ(j["host"], "test-host");
    EXPECT_EQ(j["short_message"], "hello raw");
}

TEST(GelfClientRawTcpTest, FifoOrder)
{
    TcpMockServer server('\n');
    network::gelf_client client(make_raw_tcp_config(server.port()));
    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(client.send(network::make_gelf("test-host", "raw-msg-" + std::to_string(i))));
    }

    std::vector<std::string> frames;
    ASSERT_TRUE(wait_for_frames(server, frames, 3));
    for (std::size_t i = 0; i < frames.size(); ++i) {
        EXPECT_EQ(nlohmann::json::parse(frames[i])["short_message"], "raw-msg-" + std::to_string(i));
    }
}

TEST(GelfClientRawTcpTest, CompressionIgnoredForTcp)
{
    TcpMockServer server('\n');
    auto cfg                = make_raw_tcp_config(server.port());
    cfg.compression_enabled = true; // 协议约束：TCP 系不支持压缩，应被忽略
    network::gelf_client client(cfg);
    ASSERT_TRUE(client.send(network::make_gelf("test-host", "plain")));

    std::vector<std::string> frames;
    ASSERT_TRUE(wait_for_frames(server, frames, 1));
    EXPECT_EQ(frames[0].front(), '{'); // 未压缩的 JSON
    EXPECT_EQ(nlohmann::json::parse(frames[0])["short_message"], "plain");
}

// ---------------------------------------------------------------------------
// TLS（GELF TCP + Raw TCP 共用 TCP 传输层）
// ---------------------------------------------------------------------------

TEST(GelfClientTlsTest, HandshakeWithTrustedCa)
{
    TlsMockServer server;
    TempCertFiles certs;
    auto cfg = make_tls_config(server.port(), true);
    cfg.ssl_config.ca_certificate_path = certs.ca();
    network::gelf_client client(cfg);
    ASSERT_TRUE(client.send(network::make_gelf("test-host", "tls hello")));

    std::vector<std::string> frames;
    ASSERT_TRUE(wait_for_tls_frames(server, frames, 1));
    EXPECT_EQ(nlohmann::json::parse(frames[0])["short_message"], "tls hello");
}

TEST(GelfClientTlsTest, VerifyRejectsUnknownCert)
{
    TlsMockServer server;
    TempCertFiles certs;
    auto cfg = make_tls_config(server.port(), true);
    cfg.ssl_config.ca_certificate_path = certs.wrong_ca(); // 信任错误的 CA → 握手校验失败
    network::gelf_client client(cfg);
    ASSERT_TRUE(client.send(network::make_gelf("test-host", "secret")));

    // 握手失败 → 消息丢弃 + 指数退避重连；不崩溃
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (server.accept_count() < 2 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(10ms);
    }
    EXPECT_GE(server.accept_count(), 2u);
    EXPECT_TRUE(server.take_frames().empty());
    client.stop(); // 终止持续重连链，保证测试进程干净退出
}

TEST(GelfClientTlsTest, VerifyDisabled)
{
    TlsMockServer server;
    auto cfg = make_tls_config(server.port(), false); // 不校验对端证书
    network::gelf_client client(cfg);
    ASSERT_TRUE(client.send(network::make_gelf("test-host", "no verify")));

    std::vector<std::string> frames;
    ASSERT_TRUE(wait_for_tls_frames(server, frames, 1));
    EXPECT_EQ(nlohmann::json::parse(frames[0])["short_message"], "no verify");
}

TEST(GelfClientTlsTest, ClientCertificate)
{
    TlsMockServer server('\0', /*request_client_cert=*/true);
    TempCertFiles certs;
    auto cfg = make_tls_config(server.port(), true);
    cfg.ssl_config.ca_certificate_path = certs.ca();
    cfg.ssl_config.certificate_path    = certs.client_cert();
    cfg.ssl_config.private_key_path    = certs.client_key();
    network::gelf_client client(cfg);
    ASSERT_TRUE(client.send(network::make_gelf("test-host", "with client cert")));

    std::vector<std::string> frames;
    ASSERT_TRUE(wait_for_tls_frames(server, frames, 1));
    EXPECT_EQ(nlohmann::json::parse(frames[0])["short_message"], "with client cert");
}

// ---------------------------------------------------------------------------
// 有界队列：满时 drop-newest
// ---------------------------------------------------------------------------

TEST(GelfClientQueueTest, DropNewestWhenFull)
{
    UdpReceiver receiver;
    auto& ctx = network::io_context_pool::Instance().get_io_context();
    IoGate gate(ctx); // 阻塞 io 线程，让队列无法排空

    network::gelf_client client(make_udp_config(receiver.port(), /*queue_capacity=*/2));
    EXPECT_TRUE(client.send(network::make_gelf("test-host", "msg-1")));
    EXPECT_TRUE(client.send(network::make_gelf("test-host", "msg-2")));
    EXPECT_FALSE(client.send(network::make_gelf("test-host", "msg-3"))); // 队列满，drop-newest

    gate.release();

    std::vector<std::string> datagrams;
    ASSERT_TRUE(wait_for_datagrams(receiver, datagrams, 2));
    EXPECT_EQ(nlohmann::json::parse(datagrams[0])["short_message"], "msg-1");
    EXPECT_EQ(nlohmann::json::parse(datagrams[1])["short_message"], "msg-2");
}

// ---------------------------------------------------------------------------
// 生命周期：stop() 语义与进程退出托管
// ---------------------------------------------------------------------------

TEST(GelfClientLifecycleTest, SendAfterStopReturnsFalse)
{
    UdpReceiver receiver;
    network::gelf_client client(make_udp_config(receiver.port()));
    client.stop();
    EXPECT_FALSE(client.send(network::make_gelf("h", "m")));
}

TEST(GelfClientLifecycleTest, StopDrainsUdpQueue)
{
    UdpReceiver receiver;
    auto cfg            = make_udp_config(receiver.port());
    cfg.queue_capacity  = 8;
    network::gelf_client client(cfg);
    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(client.send(network::make_gelf("test-host", "udp-" + std::to_string(i))));
    }
    client.stop();
    ASSERT_TRUE(client.wait_drained());

    std::vector<std::string> datagrams;
    ASSERT_TRUE(wait_for_datagrams(receiver, datagrams, 3));
    for (std::size_t i = 0; i < datagrams.size(); ++i) {
        EXPECT_EQ(nlohmann::json::parse(datagrams[i])["short_message"], "udp-" + std::to_string(i));
    }
}

TEST(GelfClientLifecycleTest, StopDrainsTcpQueue)
{
    TcpMockServer server;
    network::gelf_client client(make_tcp_config(server.port()));
    ASSERT_TRUE(client.send(network::make_gelf("test-host", "tcp-0")));

    std::vector<std::string> frames;
    ASSERT_TRUE(wait_for_frames(server, frames, 1)); // 连接已建立

    ASSERT_TRUE(client.send(network::make_gelf("test-host", "tcp-1")));
    ASSERT_TRUE(client.send(network::make_gelf("test-host", "tcp-2")));
    client.stop();
    ASSERT_TRUE(client.wait_drained()); // 排空完成（连接已关闭）

    ASSERT_TRUE(wait_for_frames(server, frames, 3));
    EXPECT_EQ(nlohmann::json::parse(frames[0])["short_message"], "tcp-0");
    EXPECT_EQ(nlohmann::json::parse(frames[1])["short_message"], "tcp-1");
    EXPECT_EQ(nlohmann::json::parse(frames[2])["short_message"], "tcp-2");
}

TEST(GelfClientLifecycleTest, StopIsIdempotent)
{
    UdpReceiver receiver;
    network::gelf_client client(make_udp_config(receiver.port()));
    ASSERT_TRUE(client.send(network::make_gelf("test-host", "m1")));
    client.stop();
    client.stop(); // 幂等
    EXPECT_FALSE(client.send(network::make_gelf("test-host", "m2")));

    std::vector<std::string> datagrams;
    ASSERT_TRUE(wait_for_datagrams(receiver, datagrams, 1));
    EXPECT_EQ(nlohmann::json::parse(datagrams[0])["short_message"], "m1");
}

TEST(GelfClientLifecycleTest, StopDrainsByConnecting)
{
    TcpMockServer server;
    network::gelf_client client(make_tcp_config(server.port()));
    ASSERT_TRUE(client.send(network::make_gelf("test-host", "m1"))); // 未连接：消息入队
    client.stop();                                                   // 只停止接收
    ASSERT_TRUE(client.wait_drained());                              // 排空链路自然连接并发送

    std::vector<std::string> frames;
    ASSERT_TRUE(wait_for_frames(server, frames, 1));
    EXPECT_EQ(nlohmann::json::parse(frames[0])["short_message"], "m1");
}

TEST(GelfClientLifecycleTest, WaitDrainedFlushesUdpQueue)
{
    UdpReceiver receiver;
    auto cfg           = make_udp_config(receiver.port());
    cfg.queue_capacity = 8;
    network::gelf_client client(cfg);
    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(client.send(network::make_gelf("test-host", "flush-" + std::to_string(i))));
    }
    client.stop();
    ASSERT_TRUE(client.wait_drained()); // 返回时已全部发出

    std::vector<std::string> datagrams;
    ASSERT_TRUE(wait_for_datagrams(receiver, datagrams, 3));
    for (std::size_t i = 0; i < datagrams.size(); ++i) {
        EXPECT_EQ(nlohmann::json::parse(datagrams[i])["short_message"], "flush-" + std::to_string(i));
    }
}

// ---------------------------------------------------------------------------
// 远端集成（可选）：读执行文件同目录 .env，未配置则跳过（默认只走本地 mock）。
// 到达验证请到 Graylog Search 查询；本组只验证发送路径真实可用。
// ---------------------------------------------------------------------------

TEST(GelfIntegrationTest, UdpSend)
{
    if (!integration_enabled()) GTEST_SKIP() << "GELF_INTEGRATION_ENABLE != 1";
    const std::string port = env_value("GELF_INTEGRATION_UDP_PORT");
    if (port.empty()) GTEST_SKIP() << "GELF_INTEGRATION_UDP_PORT 未配置";
    auto cfg            = make_udp_config(static_cast<std::uint16_t>(std::stoi(port)));
    cfg.host            = env_value("GELF_INTEGRATION_HOST", "127.0.0.1");
    network::gelf_client client(cfg);
    EXPECT_TRUE(client.send(network::make_gelf("gelf-integration-test", "integration udp", 6,
                                               std::chrono::system_clock::now(), "",
                                               {{"app", "gelf-client-test"}})));
    client.stop();
    ASSERT_TRUE(client.wait_drained());
}

TEST(GelfIntegrationTest, TcpSend)
{
    if (!integration_enabled()) GTEST_SKIP() << "GELF_INTEGRATION_ENABLE != 1";
    const std::string port = env_value("GELF_INTEGRATION_TCP_PORT");
    if (port.empty()) GTEST_SKIP() << "GELF_INTEGRATION_TCP_PORT 未配置";
    auto cfg            = make_tcp_config(static_cast<std::uint16_t>(std::stoi(port)));
    cfg.host            = env_value("GELF_INTEGRATION_HOST", "127.0.0.1");
    network::gelf_client client(cfg);
    EXPECT_TRUE(client.send(network::make_gelf("gelf-integration-test", "integration tcp", 6,
                                               std::chrono::system_clock::now(), "",
                                               {{"app", "gelf-client-test"}})));
    client.stop();
    ASSERT_TRUE(client.wait_drained());
}

TEST(GelfIntegrationTest, RawTcpSend)
{
    if (!integration_enabled()) GTEST_SKIP() << "GELF_INTEGRATION_ENABLE != 1";
    const std::string port = env_value("GELF_INTEGRATION_RAW_PORT");
    if (port.empty()) GTEST_SKIP() << "GELF_INTEGRATION_RAW_PORT 未配置";
    auto cfg            = make_raw_tcp_config(static_cast<std::uint16_t>(std::stoi(port)));
    cfg.host            = env_value("GELF_INTEGRATION_HOST", "127.0.0.1");
    network::gelf_client client(cfg);
    EXPECT_TRUE(client.send(network::make_gelf("gelf-integration-test", "integration raw", 6,
                                               std::chrono::system_clock::now(), "",
                                               {{"app", "gelf-client-test"}})));
    client.stop();
    ASSERT_TRUE(client.wait_drained());
}

TEST(GelfIntegrationTest, TlsSend)
{
    if (!integration_enabled()) GTEST_SKIP() << "GELF_INTEGRATION_ENABLE != 1";
    // TLS 集成默认跳过：远端 Graylog 需先开启 TLS 输入并配置证书。
    const std::string port = env_value("GELF_INTEGRATION_TLS_PORT");
    const std::string ca   = env_value("GELF_INTEGRATION_TLS_CA");
    if (port.empty() || ca.empty()) GTEST_SKIP() << "TLS 未配置（远端未开证书时跳过）";
    auto cfg                 = make_tls_config(static_cast<std::uint16_t>(std::stoi(port)), true);
    cfg.host                 = env_value("GELF_INTEGRATION_HOST", "127.0.0.1");
    cfg.ssl_config.ca_certificate_path = ca;
    network::gelf_client client(cfg);
    EXPECT_TRUE(client.send(network::make_gelf("gelf-integration-test", "integration tls", 6,
                                               std::chrono::system_clock::now(), "",
                                               {{"app", "gelf-client-test"}})));
    client.stop();
    ASSERT_TRUE(client.wait_drained());
}

} // namespace

int main(int argc, char** argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    if (argc > 0) {
        const auto env_path = std::filesystem::path(argv[0]).parent_path() / ".env";
        g_integration_env   = load_env_file(env_path.string());
    }
    // 单 io_context 单线程：确定性驱动客户端，也便于 gate 测试阻塞排空。
    network::init_io_context_pool(0);
    const int result = RUN_ALL_TESTS();
    network::io_context_pool::Instance().stop();
    return result;
}
