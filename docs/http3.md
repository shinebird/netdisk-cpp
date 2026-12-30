# 原生 HTTP/3 传输

HTTP/3 供原生 `netdisk upload` 和 `netdisk download` 选择。登录仍通过 HTTPS。普通文件、续传、文件差异传输和网盘归档走各自的数据接口。任意 URL 解包、网页传输、WSS 通知和 gRPC 不受此选择影响。

## 启用

构建时打开 `NETDISK_ENABLE_HTTP3`。需要提供 nghttp3、带 OpenSSL 支持的 ngtcp2 和匹配的 TLS 库。当前代码用到 ngtcp2 的 `recv_stop_sending` 等回调，验证环境使用 1.27.90。gRPC 可以独立开启或关闭。服务端只在显式指定 `--http3-port` 时监听 UDP。地址未指定时沿用 `--listen-address`。

本机示例使用包含 127.0.0.1 的证书和已有的用户数据库。将目录、用户名和证书改为实际值。上传目的目录位于服务器，下载目的目录位于本机。

```powershell
netdisk --database-path users.db --listen-address 127.0.0.1 --http-port 8443 --http3-port 8443 --tls-cert-chain server-chain.pem --tls-private-key server-key.pem --resumable-upload http
netdisk upload --server https://127.0.0.1:8443 --username user --tls-ca-file ca.pem --protocol http3-auto --source D:\in\a.bin --source D:\in\b.bin --destination D:\store --jobs 2
netdisk download --server https://127.0.0.1:8443 --username user --tls-ca-file ca.pem --protocol http3 --source D:\store\a.bin --destination D:\out
```

服务端的 TCP 和 UDP 可以使用相同端口号。客户端优先使用显式给出的同主机 UDP 端口，否则经 HTTPS 能力查询发现端口。上传会在 QUIC 连接上再检查上传能力。两个连接都校验证书和主机名。启用 TCP 代理时，强制 HTTP/3 会报错，自动模式按原代理配置使用 HTTPS。

## 自动选择与失败处理

默认协议仍为 `http`。`http3` 要求数据使用 HTTP/3。`http3-auto` 在一次逻辑操作的安全起点允许选择一次 HTTPS。

| 观测到的情况 | 自动模式行为 |
| --- | --- |
| 未编译 HTTP/3、缺少对应能力、旧端没有能力接口 | 使用 HTTPS |
| UDP 不可达、QUIC 握手超时或连接丢失，尚未提交写请求、开始接收业务响应或产生本地传输进度 | 可使用 HTTPS |
| 证书或主机名验证失败、TLS 协商错误、能力响应损坏、鉴权失败、业务拒绝、单流重置、主动取消 | 不切换协议 |
| 已提交普通上传或归档上传，包括零字节上传 | 不重新发送写请求。回执不确定时核对目标，归档可按已有回执 ID 查询 |
| 已建立续传任务、已接收下载响应或开始解包 | 沿用当前协议的恢复与校验规则。需要换协议时由使用者显式恢复 |

同一协议内的恢复与重新选择协议分开处理。例如创建续传任务时服务器未返回回执，可以使用原任务 ID 重试。复用连接上的只读下载在响应头到达前，遇到旧连接失效或 GOAWAY 拒绝，可重新申请一次流。普通上传没有这种自动重放。收到异常结果后不要直接用 `--confirmed` 覆盖已有文件。

## 并发和停机

服务端在共享 UDP 监听上接纳新连接并成功处理第一个数据报后，结束当前批次的收包，给所有需要写出的连接一次发送机会。随后继续监听可读事件，处理套接字中排队的数据报。一次收包仍会把整个数据报交给 QUIC 库，后续握手数据可以分多个数据报到达。已有连接继续批量收包，接纳失败不会提前结束该批次。该调度不改变 ACK、拥塞控制或 UDP 分段卸载（USO）的退避条件。

同一次登录派生的并发通道共享能力查询和握手。等待者取消只移除自己的等待，最后一个等待者离开才取消尚未结束的共同操作。会话保留一条接收新请求的连接和至多一条正在排空的旧连接。迟到的旧连接错误只能影响对应的连接。不同登录之间不共享这组连接。

QUIC 的 MAX_STREAMS 限制随已关闭的请求流累积更新。服务端只在 QUIC 关闭远端双向流时补回一个额度，客户端等待可用额度或取消。流重置、停止发送、单文件错误都按流处理。命令行遇到失败后停止派发新文件，已经派发的其他文件按原逻辑收尾。连接级错误会唤醒受影响连接上的等待者。服务端停机时对仍有活动处理器的连接发送 GOAWAY，已有请求可在原停机期限内完成。

## 复验

在隔离 Release 构建目录生成 `netdisk` 和 `netdisk-http3-test`，为其准备同一批运行库。从仓库根目录运行以下命令。测试用例只在本机回环创建监听。故障端只编译进测试程序，使用临时工作目录。

```powershell
& $test
& $test --soak
python -B tests/http3_upload.py $exe
python -B tests/http3_download.py $exe $bsdtar
python -B tests/http3_fallback.py $exe $test
python -B tests/http3_isolation.py $exe
```

`$exe`、`$test` 和 `$bsdtar` 分别为两个程序与 bsdtar 的绝对路径。关闭 HTTP/3 的构建只运行上传及下载脚本并追加 `--disabled`。原生短测会在已有连接发起慢请求后并发建立四条独立连接，验证各自的响应和排空，再检查旧请求和旧连接复用。长测持续 30 分钟。小文件测试用本机 UDP 转发记录客户端 QUIC v1 Initial 的地址和源连接 ID，去重重发并逐文件校验 SHA-256。性能测量不经过该转发器。
