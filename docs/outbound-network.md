# 出站代理和 TLS 连接

原生命令可选择 HTTP CONNECT 或 SOCKS5。网盘之间的校验上传、拉取、预检和增量计划也支持这两种代理。浏览器自己的连接仍使用浏览器网络配置，网页「传输设置」控制的是执行任务的网盘。

## 选择哪一段连接

| 命令 | 代理参数前缀 | 握手分段参数 | 作用范围 |
|---|---|---|---|
| `upload`、`download`、`ls`、`stat`、`find` 等原生文件命令 | `--proxy-` | `--tls-hello-record-bytes` | 命令行到网盘，包括 HTTPS 登录、gRPC 数据和回执 |
| `task` 全部子命令 | `--control-proxy-` | `--control-tls-hello-record-bytes` | 命令行到执行端，包括 WSS 订阅 |
| `task upload`、`task extract`、`task verify` | `--proxy-` | `--tls-hello-record-bytes` | 执行端到对端或直链来源 |

代理地址按发起连接的进程所在机器解释。两段都需要代理时分别指定。执行端使用了代理，不代表客户端也会通过它连接执行端。

```powershell
netdisk stat --server https://disk.example.org:8443 --username user --path "E:\备份" --protocol grpc --grpc-port 8444 --proxy-type http --proxy-host 127.0.0.1 --proxy-port 7890 --tls-hello-record-bytes 128

netdisk task upload --server https://sender.example.org:8443 --username user --peer https://receiver.example.org:8443 --peer-username user --source "D:\项目" --directory "E:\备份" --peer-protocol grpc --peer-grpc-port 8444 --method tar --incremental --on-conflict overwrite-if-different --proxy-type socks5 --proxy-host 127.0.0.1 --proxy-port 1080 --tls-hello-record-bytes 128 --wait
```

任务中的对端地址仍填 HTTPS 登录地址。gRPC 另外指定同一主机的数据端口。启用新的执行端代理或显式分段时，**对端密码会交给执行端代为登录**，请先确认信任该网盘。网页上检测双方支持的格式时也会登录。没有指定这些设置时，沿用客户端登录路径。旧版执行端维持原有兼容上传行为。

## 凭据与出错处理

- `--proxy-type http` 使用无认证的 HTTP 代理。HTTPS、WSS、gRPC 通过 CONNECT 建立隧道，普通 HTTP 直链使用绝对 URI。明文 HTTP 直链不会因使用代理而获得 TLS 保护。
- `--proxy-type socks5` 支持无认证或用户名密码认证。指定 `--proxy-username` 后另读密码。控制连接对应 `--control-proxy-username`。只向可信代理提供凭据。
- 使用 `--password-stdin` 时，一行一项。顺序为网盘密码、对端密码、数据连接 SOCKS5 密码、控制连接 SOCKS5 密码、`--source-stdin` 内容。跳过无关项。普通下载直链不要求网盘账号。
- 代理失败不重试直连。检查代理主机、端口、认证及是否允许连接目标的 HTTPS 和 gRPC 端口。自签证书见[本地信任配置](local-tls.md)。证书名称使用实际目标。
- gRPC 的显式代理或握手分段通过每 Channel 独立的 `GRPC_ARG_EVENT_ENGINE`（`RoutingEventEngine`）实现：代理模式下禁用 gRPC 内置代理（`GRPC_ARG_ENABLE_HTTP_PROXY=0`），始终解析并连接所配置的代理主机与端口，在真实 `EventEngine::Endpoint` 上完成 HTTP CONNECT 或 SOCKS5 握手（不受 `no_grpc_proxy` / `no_proxy` 绕过，失败也不回退直连），不再使用回环 CONNECT 转发适配器，也没有每 Channel 八条并发连接的硬上限。需要分段时仅在首个 ClientHello 写入阶段分段，之后读写直接透传底层连接。普通路径不挂载包装器。
- 历史只附加代理类型和有效的 ClientHello 正文上限，不保存代理地址、用户名和密码。启用 SQLite 后，使用原任务事务保存这些字段。手动执行 `task verify` 时为曾使用代理的任务重新提供代理。分段值默认沿用原值。旧任务没有这组字段。

## 服务接口

执行端能力 `outboundVersion` / `outbound_version` 至少为 1 时可使用新配置。HTTPS 的上传、拉取、预检和回执核实请求可增加以下对象。

```json
{
  "outbound": {
    "proxy": {"type":"http","host":"127.0.0.1","port":7890},
    "tlsHelloRecordBytes":128
  }
}
```

可以只指定其中一项。不要同时提交旧的顶层 `proxy`。gRPC 的 `OutboundOptions.address` 承载原目标字段的值，原地址字段留空，防止旧端忽略代理配置后仍按普通任务执行。旧命令仍支持原来的代理字段。任务摘要按需增加 `proxyType`、`tlsHelloRecordBytes`。

参见 [TLS 握手分段](tls-hello-records.md) 和 [服务器后台任务](transfer-tasks.md)。
