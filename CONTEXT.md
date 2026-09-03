# Glossary

网络层改造的领域词汇。术语以本文件为准，不要漂移成同义词。

## 构建验收

- **零警告验收**：整个构建输出（库 + applications + samples）无任何编译器警告；不改编译选项（不加 `-Wno-*`、不加 `-Werror`），只改源码。见 ADR-0002。
- **验收矩阵**：4 种构建组合——gcc/RelWithDebInfo、gcc/Debug、clang/RelWithDebInfo、clang/Debug，全部满足零警告验收。
- **警告修复范围**：`src/` 与 applications/samples 的 `src/` 目录；third-parties 源码不修改。
- **LTO 策略**：LTO 只在 Release 模式 + gcc 启用；clang 一律不启用（LLVM bitcode 依赖 LTO 插件，环境不保证可用）。见 ADR-0002。

- **对外暴露的接口**：库的公共 C++ API（方法签名、回调签名、类层次）与跨进程 wire 格式的合称。二者都是部署环境下的契约。
- **接口冻结（冻结 A）**：对外暴露的接口签名与语义完全不变，只改内部实现的约束。见 ADR-0001。
- **崩溃修复豁免**：把"崩溃 / UB / 挂死"修复为"错误返回 / 正常关闭"不属于接口语义变化，不受冻结约束。见 ADR-0001。
- **协议任务**：以一个协议为粒度的工作单元，流程固定为 审计 → 改造 → 补测试 → 验收，每任务独立 commit。
- **测试载体**：某协议测试所归属的测试可执行。RPC 核心 / WebSocket 转发 / SOCKS5 共用 TestRpc；netlink 用其独立 netlink_test；protocal_pipe 用独立新建测试。
- **审计发现**：按 `docs/asio-async-standards.md` §10 清单扫描后的具体问题，落到 `file:line`，记录为 `.scratch/<task>/issues/` 下的 ticket。
- **验收标准**：一个协议任务完成的定义——相关测试全绿（未被测试覆盖的改造必须新建用例）、release 构建通过、ASAN 无内存错误/泄漏、测试进程退出不挂死。

## P2P 打洞

- **均衡打洞**：sym 侧源端口数与 cone 侧目的端口数取相近值，使最坏情况下单轮命中概率（由 S×P 决定）最大化。
  _Avoid_: 平衡打洞
- **泛洪限速**：打洞探测包分批发送（每批几十个）而非一次性突发，避免被 NAT/出口识别为 UDP 洪泛。
  _Avoid_: 限流、节流
- **连续端口块**：sym 侧为应对按序分配端口的对称 NAT 而打开的一段连续本地源端口。
  _Avoid_: 端口段、端口区间

## GELF 日志客户端

- **GELF 消息**：一段符合 GELF 1.1 的 JSON 载荷，必填 `version`/`host`/`short_message`；自定义字段以 `_` 开头，值只允许标量，不支持嵌套对象/数组。
  _Avoid_: 日志报文、graylog 消息
- **GELF 分片**：UDP 传输中，单条 GELF 消息超过 8192 字节时切成的传输单元：12 字节头（`1e 0f` + 8 字节 Message ID + 序号/总数）加数据，最多 128 片。
  _Avoid_: 分包、拆包
- **帧分隔符**：TCP/Raw TCP 传输中标记一条消息结束的字节：GELF TCP 为 `\0`，Raw TCP 为 `\n`。它同时决定了 TCP 传输不支持压缩。
  _Avoid_: 帧定界符
- **懒连接**：TCP/Raw TCP 长连接在首次 `send` 时才建立的策略；断线后指数退避重连（1s→30s 封顶）。
  _Avoid_: 延迟连接、按需连接
- **drop-newest**：有界队列满时丢弃新到消息的语义，已入队的旧消息不受影响，并记警告日志。
  _Avoid_: 丢最旧
