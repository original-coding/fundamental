# GelfLogProducer（Graylog 测试日志生产者）

一个演示/联调用可执行程序：向 Graylog 持续发送带时间戳的 GELF 测试日志，
支持 udp / tcp / raw_tcp 三种传输，远端地址与端口由命令行传入。

每次启动会生成一个 RFC 4122 v4 UUID，随每条消息的 `_uuid` 自定义字段上报，
并在控制台打印——用同一个 UUID 即可在 Graylog 中关联到这次运行的全部日志。

## 构建

```bash
./test-gen-linux.sh && cd build-linux && make -j$(nproc) GelfLogProducer
```

产物：`build-linux/samples/GelfLogProducer/GelfLogProducer`

## 用法

```bash
GelfLogProducer -H <graylog-host> -p <port> [-t udp|tcp|raw_tcp] [-i <ms>] [-n <count>]
```

| 选项 | 说明 |
|------|------|
| `-h, --help` | 显示帮助（含 Graylog 检索指引） |
| `-H, --host <host>` | 远端 Graylog GELF 输入地址，必填 |
| `-p, --port <port>` | 远端 Graylog GELF 输入端口，必填 |
| `-t, --transport <name>` | `udp`（默认）/ `tcp` / `raw_tcp` |
| `-i, --interval <ms>` | 消息间隔，默认 1000ms |
| `-n, --count <count>` | 发送条数上限；不填则持续发送直到 Ctrl-C |

示例：

```bash
# UDP，每秒一条
GelfLogProducer -H <graylog-host> -p <gelf-udp-port>

# GELF TCP，每 200ms 一条
GelfLogProducer -H <graylog-host> -p <gelf-tcp-port> -t tcp -i 200

# Raw TCP，发 10 条后退出
GelfLogProducer -H <graylog-host> -p <gelf-raw-port> -t raw_tcp -n 10
```

说明：本文档中的 `<graylog-host>`、`<gelf-udp-port>` 等为占位符，请按实际部署填写。
GELF 消息的 `host` 字段取本机主机名；每条消息携带自定义字段：
`_uuid`（本次运行 UUID）、`_transport`（传输模式：udp/tcp/raw_tcp）、`_seq`（递增序号）、
`_ts_ms`（Unix 毫秒）、`_app=gelf-log-producer`。

## 联调环境

联调使用的真实 Graylog 参考部署由部署侧管理（接入方式与字节级协议见部署侧文档：
README / GELF-接入指南 / gelf-protocol）；远端地址、端口与凭据配置在部署侧 `.env`，不随本仓库分发。
对真实实例跑一轮 `GelfLogProducer` 后，即可按下方指引用打印的 UUID 在 Search 中关联回查。

## 按 UUID 关联检索（Graylog）

GELF 自定义字段入库时去掉下划线前缀：`_uuid` → 检索字段 `uuid`。

### Web 界面

Graylog → Search：

```
uuid:<启动时打印的UUID>
```

例如 `uuid:3f2a9c1e-4b5d-4e6f-8a7b-9c0d1e2f3a4b`，再限定时间范围即可看到该次运行的全部消息。

传输模式随每条消息以 `_transport` 上报（入库去下划线前缀为 `transport`），可按模式过滤：

```
transport:udp
```

也可以与 UUID 组合精确锁定某次运行：

```
uuid:3f2a9c1e-4b5d-4e6f-8a7b-9c0d1e2f3a4b AND transport:raw_tcp
```

### REST API

```bash
FROM=$(date -u -d '10 minutes ago' +%Y-%m-%dT%H:%M:%S.000Z)
TO=$(date -u +%Y-%m-%dT%H:%M:%S.000Z)
curl -s -u '<user>:<password>' \
  -H 'Accept: application/json' \
  "http://<graylog-web-host>:<graylog-web-port>/api/search/universal/absolute?query=uuid%3A<UUID>&from=$FROM&to=$TO&limit=50&offset=0&sort=timestamp%3Adesc&fields=message%2Csource%2Ctimestamp&decorate=false"
```

> 注意：Graylog 7 的 legacy absolute search 需要 `Accept: application/json`（否则返回 CSV），
> 且 `fields` 参数必填；Web 端口/凭据请按实际部署填写。

Raw TCP 输入的日志不会解析 JSON 字段，原始行整体入库（检索字段为 `message`），
如需按 UUID 过滤 Raw TCP 消息，可检索消息文本中的 UUID 子串：

```
message:"<UUID>"
```
