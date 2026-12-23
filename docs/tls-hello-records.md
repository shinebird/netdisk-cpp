# TLS 握手分段

使用 `--tls-hello-record-bytes 128` 可以将客户端首次 ClientHello 拆为正文不超过 128 字节的 TLS 记录。省略时采用默认设置。可以单独使用，也可以搭配[出站代理](outbound-network.md)。

| 设置 | 行为 |
|---|---|
| `0` | 关闭 |
| `64` 到 `16384` | 限制单条记录的正文，单位为字节 |
| 任务省略此项 | 执行端使用启动时的 `--outbound-tls-hello-record-bytes`，默认 0 |

```powershell
netdisk --http-port 8443 --grpc-port 8444 --tls-cert-chain server.pem --tls-private-key server.key --outbound-tls-hello-record-bytes 128
```

该服务器的出站连接默认采用 128 字节上限。网页可在「传输设置」中选择继承、关闭、预设或自定义上限。任务显式设为 0 可以覆盖服务端默认。原生 `task` 命令连接执行端时另用 `--control-tls-hello-record-bytes`。

## 接收端

同一 HTTPS/WSS 或 gRPC 监听自动接收分段和未分段的合法握手，无需开关、额外端口或双方协商。HTTPS/WSS 服务端保持 TLS 1.3。gRPC 以其 TLS 库提供的版本协商为准。未增加自报握手配置的 HTTP 头或 gRPC metadata。

客户端若设置了大于消息长度的上限，仍可能只发送一条记录。服务端仅凭记录数量无法判定客户端是否配置过此选项。任务详情展示的是执行端的有效出站配置。

## 处理范围

沿用 ech-worker 的首个 ClientHello 记录分段方式，保持握手消息内容和原记录版本，后续 TLS 数据原样交给原有传输路径。不会按该上限缩小文件正文的写入块。记录长度不等于 TCP 包长度，网络协议栈可以合并或拆分写入。TLS 握手消息的分段约束见 [RFC 8446 §5.1](https://www.rfc-editor.org/rfc/rfc8446.html#section-5.1)。

## 回归

在编译目录准备运行库，执行以下本机 TLS 测试。关闭 gRPC 的构建去掉 `--grpc`。

```powershell
python -B tests/outbound_network.py build/p42/ON/tools/netdisk/netdisk.exe --grpc
python -B tests/outbound_network.py build/p42/ON/tools/netdisk/netdisk.exe --grpc --tasks
python -B tests/outbound_network.py build/p42/ON/tools/netdisk/netdisk.exe --grpc --recovery
```
