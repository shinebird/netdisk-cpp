# netdisk-cpp

[上传与下载性能调优指南](docs/transfer-performance.md) 记录了 HTTP 流式传输的分块与 TLS 缓冲配置、选型依据、对照实验和回归检查方法。

## 服务启动与停止

[Server](include/netdisk-cpp/server/Server.hpp) 统一管理 HTTPS、WSS 和可选的 gRPC 监听。HTTPS 和 WSS 共用端口。gRPC 使用单独的 TLS 端口，当前仅提供传输能力查询。上传、下载和回执仍通过原有的 HTTPS、WSS 接口完成。

`NETDISK_ENABLE_GRPC` 默认关闭，与历史探针的 `NETDISK_BUILD_GRPC_PROBE` 独立。开启编译选项后仍需显式传入 `--grpc-port` 才会启动 gRPC。以下示例使用已有的 SQLite 数据库和匹配的 PEM 证书链、无口令私钥。

```sh
netdisk --database-path users.db --listen-address 127.0.0.1 --http-port 8443 --grpc-port 8444 --tls-cert-chain server-chain.pem --tls-private-key server-key.pem --threads 2 --shutdown-timeout 30
```

| 参数 | 行为 |
| --- | --- |
| `--listen-address`、`--http-port` | HTTPS/WSS 默认监听 `::`，必须指定端口 |
| `--grpc-listen-address`、`--grpc-port` | gRPC 默认地址为 `127.0.0.1`，启用后端口必须与 HTTPS 不同 |
| `--tls-cert-chain`、`--tls-private-key` | 两项成对提供，两个入站监听共用。启用 gRPC 时必填。仅 HTTPS/WSS 可沿用内置测试证书 |
| `--tls-verify-peer` | 仅控制出站 TLS 校验，默认开启 |
| `--threads` | 共享应用层网络线程数，默认为硬件并发数，探测不到时为 1。必须为正数 |
| `--shutdown-timeout` | 网络收尾时限，单位为秒，默认 30，必须为正数 |

每个 Server 实例只调用一次 `run()`。调用方持有数据库与日志器直至返回。启动失败会释放已绑定的端口。各 HTTP/WSS 会话和各 RPC 在共享 Asio `io_context` 上使用独立的 strand，业务继续使用 Cobalt。gRPC 内部线程和既有文件、登录、解包工作池独立于 `--threads`。

其他线程可重复调用 `requestStop()`。SIGINT 和 SIGTERM 进入同一停止流程。服务停止接收新请求，通知本机发起的传输取消，允许在途 HTTP 响应完成，并向已升级的 WebSocket 发送 1001。到期关闭剩余连接。gRPC 在协调线程等待关闭，应用执行器继续处理完成回调。已开始且不可中断的文件操作可能使进程退出晚于网络时限。

## 登录与 gRPC 能力查询

1. 通过 HTTPS `POST /login` 提交 `username` 和 `password`，从成功响应取出 `Token`。HTTPS 和 WSS 保留原有请求头及浏览器票据用法。
2. 建立信任服务端证书的 gRPC TLS 通道。每次调用添加唯一的 `authorization` 元数据，值为 `Bearer <Token>`。只传令牌，不另传用户名。请勿将令牌写入命令行或日志。
3. 使用空请求调用 [Transfer.GetCapabilities](proto/netdisk/transfer/v1/transfer.proto)。普通用户和管理员均可查询。返回版本 1 及 `download` 列表。它与 HTTPS `GET /service/capabilities` 共用 `archiveProfiles()`，按归档方法和编解码器匹配最低、最高及默认压缩等级。

签名密钥与活跃会话只保存在当前 Server 实例内。令牌有效期为两小时，每位用户最多保留十个，成功认证会刷新最近使用顺序。退出重启后需重新登录。缺少凭据、重复头、校验失败、过期或已淘汰时返回 `UNAUTHENTICATED`。已认证但无权限返回 `PERMISSION_DENIED`。启动和停止期间尚能到达控制器的请求返回 `UNAVAILABLE`。

### 本机功能测试

在项目构建依赖外准备支持回调 Reactor 的 asio-grpc、gRPC、Protobuf 及代码生成工具、Boost.Cobalt、Python 3 和 OpenSSL 命令行。示例使用独立的单配置构建目录。

```sh
cmake -S . -B build/grpc-functional -DCMAKE_BUILD_TYPE=Release -DNETDISK_ENABLE_GRPC=ON
cmake --build build/grpc-functional --target netdisk netdisk-server-test netdisk-grpc-capabilities-test
python -B tests/grpc_capabilities.py build/grpc-functional/netdisk-grpc-capabilities-test
python -B tests/server.py build/grpc-functional/tools/netdisk/netdisk build/grpc-functional/netdisk-grpc-capabilities-test build/grpc-functional/netdisk-server-test
```

Windows 下给可执行文件路径加上 `.exe`。两个脚本均支持 `--openssl` 指定程序路径。[能力查询测试](tests/grpc_capabilities.py) 核对字段、并发及错误状态。[集成测试](tests/server.py) 使用临时数据库、一次性证书和 IPv4 回环端口，验证真实登录、跨协议会话、端口冲突回滚和活动停机。可加 `--off <另一个关闭 gRPC 构建的主程序路径>` 检验关闭构建对显式启用请求的拒绝。
