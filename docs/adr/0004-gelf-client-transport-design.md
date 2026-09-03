# ADR-0004: GELF 客户端（gelf_client）传输设计

- 状态：已接受（2026-09-01）
- 背景：应用侧需要把日志通过 GELF 1.1 发送到 Graylog 部署（远端地址与接入方式见部署侧文档）。network 库新增 `network::gelf_client`，基于 asio 支持 GELF UDP / GELF TCP / Raw TCP，TCP 支持 TLS，UDP 支持可选 gzip 压缩。

## 决策

1. **单类多传输**：`gelf_client` + `gelf_transport { udp, tcp, raw_tcp }`，配置 `gelf_client_config`；UDP/TCP/Raw 内部隔离实现，不暴露子类。
2. **API**：`bool send(const nlohmann::json&)`，任意线程、异步 fire-and-forget，入队成功返回 true；`make_gelf()` 负责组装与完整字段校验，失败抛 `std::invalid_argument`；客户端只做传输必需校验（非空、必填字段缺失返回 false）。
3. **UDP**：≤8192 字节直接发；超限自动分片（12 字节头，≤128 片，Message ID=毫秒时间戳+原子序号）；gzip 压缩可选（默认关），压缩后超限仍分片。
4. **压缩仅 UDP**：GELF TCP 的 `\0` 帧分隔与压缩二进制冲突，Raw TCP 同理；压缩格式只用 gzip（GELF 规范默认、Graylog 按首字节自动识别）。
5. **TCP/Raw TCP**：`JSON\0` / `JSON\n` 帧；懒连接 + 指数退避重连（1s→30s 封顶）+ TCP keepalive；两者均支持 TLS，复用 `network_client_ssl_config`，默认校验对端证书、可配置关闭。
6. **队列与顺序**：统一有界队列（默认 8192），满时 drop-newest + 警告日志；每个实例绑定池中单个 io_context，保证 FIFO。
7. **生命周期**：`stop()` 幂等——只拒收新消息（send 返回 false），不干预排空；已入队消息由既有排空链路自然发送或放弃。`wait_drained()` 阻塞等待排空完成（默认 30s 超时，不可在 io 线程调用），供"发完再退出"场景使用。析构/进程退出走 `auto_network_storage_instance` / `io_context_pool` 惯例。

## 背景（为什么这么做）

- GELF TCP 不支持压缩是协议约束（`\0` 与压缩二进制冲突），不是实现限制；压缩只在 UDP 生效。
- gzip 是 GELF 1.1 规范默认压缩方式；只支持一种压缩格式，配置收敛为布尔开关。
- 日志通道不允许阻塞业务路径，因此 fire-and-forget + 有界队列 + 丢弃；UDP 同样入队以限流突发。
- 绑定单 io_context 以最简方式保证顺序；日志吞吐不需要多线程，strand 留作后续优化。
- TLS 默认校验对端证书是安全基线；Graylog TLS 输入只防窃听、不认证客户端，仍需网络层控制来源。

## 后果

- network 库新增 `ZLIB::ZLIB` 链接，gelf 模块内用 `deflateInit2` 产出 gzip 流。
- 端到端 TLS 验证需远端 Graylog 开启 TLS 输入（属部署侧配置）。
- 新增本地 loopback mock 单测（含自签证书 TLS）与可选远端集成测试（由执行文件同目录的 .env 配置，未配置时默认跳过）。
- 使用说明见 `docs/gelf-client.md`。
