# gelf_client 使用说明（GELF 1.1 → Graylog）

`network::gelf_client` 是 network 库提供的日志客户端，把 GELF 1.1 消息发送到 Graylog，支持三种传输：

| 传输 | 帧格式 | 压缩 | TLS |
|------|--------|------|-----|
| `udp`（GELF UDP） | 一个数据报一条消息 | gzip（可选，默认关） | 不支持 |
| `tcp`（GELF TCP） | `JSON\0` | 不支持（协议约束） | 支持 |
| `raw_tcp`（Raw TCP） | `JSON\n` | 不支持 | 支持 |

## 快速开始

```cpp
#include "network/gelf/gelf_client.hpp"

network::gelf_client_config cfg;
cfg.transport = network::gelf_transport::udp;
cfg.host      = "<graylog-host>";
cfg.port      = "<gelf-udp-port>";

network::gelf_client client(cfg);

auto msg = network::make_gelf(
    "app-server-01", "user login failed",
    /*level=*/3,
    /*timestamp=*/std::chrono::system_clock::now(),
    /*full_message=*/"login failed: invalid password\nat auth.cpp:42",
    /*custom_fields=*/{{"app", "my-service"}, {"trace_id", "abc-123"}});

client.send(msg);   // true = 已入队
```

`make_gelf()` 的 `level`/`timestamp`/`full_message`/`custom_fields` 都有默认值，最少写 `make_gelf("host", "short message")` 即可（level 默认 6=info，timestamp 默认当前时间）。它对字段做完整校验（level 0-7、自定义字段 `_` 前缀与键名字符集、值非嵌套），非法输入抛 `std::invalid_argument`。

## 传输选择

- `udp`：默认推荐。高频、轻量日志，开销最小；单条 ≤8192 字节直接发，超过自动分片（≤128 片）。
- `tcp`：大消息或需要可靠传输；长连接复用，消息以 `\0` 结尾。
- `raw_tcp`：纯文本行；消息以 `\n` 结尾。注意 Graylog Raw TCP 输入不解析 JSON 字段，内容原样存为一行。

## 压缩（仅 UDP）

```cpp
cfg.compression_enabled = true;   // gzip；仅 udp 生效，tcp/raw_tcp 忽略
```

GELF TCP 的 `\0` 帧分隔与压缩二进制冲突，因此 TCP/Raw TCP 不支持压缩（协议约束，见 ADR-0004）。压缩后的数据若仍超过 8192 字节，同样自动分片。

## TLS（tcp / raw_tcp）

```cpp
cfg.transport                = network::gelf_transport::tcp;
cfg.ssl_config.disable_ssl   = false;
cfg.ssl_config.ca_certificate_path = "ca.pem";   // 校验对端证书用
// 可选：客户端证书（双向场景）
cfg.ssl_config.certificate_path   = "client.crt";
cfg.ssl_config.private_key_path   = "client.key";
cfg.tls_verify_peer         = true;              // 默认 true，可关
```

开启 TLS 时默认校验对端证书；Graylog 的 TLS 输入只防窃听、不认证客户端，因此生产环境仍需在网络层限制来源。TLS 端到端验证需在部署侧开启 Graylog TLS 输入并配置证书。

## 发送语义

- 异步 fire-and-forget：`send()` 非阻塞，任意线程可调用，入队成功返回 `true`；校验失败、队列满或已 `stop()` 返回 `false`，无回调。
- 同一客户端实例绑定池中单个 io_context，保证 FIFO 顺序。
- 有界队列（`queue_capacity`，默认 8192）满时丢弃新消息（drop-newest）并记警告日志，不阻塞业务线程。
- TCP/Raw TCP 懒连接：首次 send 才建连；断线后指数退避重连（1s→30s 封顶），默认开启 TCP keepalive。

## 停止与生命周期

```cpp
client.stop();        // 只停止接收新消息（此后 send 返回 false），不干预排空
client.wait_drained(); // 阻塞到所有已入队消息发送/放弃完成（默认 30s 超时）
```

排空由客户端内部链路自然完成：已入队消息会继续连接/发送（TCP 断线按退避重试），`stop()` 不干预；需要确定性等待"发完再退出"时调用 `wait_drained()`（不能在 io 线程内调用）。客户端通常以 `shared_ptr` 持有；进程退出时由 `auto_network_storage_instance` / `io_context_pool` 的停止序列兜底。

## 测试

- 本地单测（`gelf_client_test`）：与源码同目录（`_test` 后缀），loopback mock 接收端覆盖 UDP/TCP/Raw TCP、分片、gzip、`\0`/`\n` 帧与自签证书 TLS。
- 可选远端集成测试：把 `src/network/gelf/.env.example` 复制为**测试执行文件同目录**的 `.env` 并开启开关，向真实 Graylog 打消息；`.env` 缺失时集成用例自动跳过，只跑本地 mock 流程，不视为失败。可配置项：
  - `GELF_INTEGRATION_ENABLE`：总开关（1 启用）
  - `GELF_INTEGRATION_HOST`：远端 Graylog 地址
  - `GELF_INTEGRATION_UDP_PORT` / `TCP_PORT` / `RAW_PORT`：各传输端口，留空跳过对应用例
  - `GELF_INTEGRATION_TLS_PORT` / `TLS_CA`：TLS 集成（远端需先开启 TLS 输入并配置证书），未配置默认跳过
  - 到达验证在 Graylog Search 页面查询（集成用例只验证发送路径真实可用）

## 参考

- [ADR-0004: GELF 客户端传输设计](./adr/0004-gelf-client-transport-design.md)
- 远端部署与字节级协议：部署侧文档（README / GELF-接入指南 / gelf-protocol），不随本仓库分发
