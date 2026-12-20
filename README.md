# netdisk-cpp

[上传与下载性能调优指南](docs/transfer-performance.md) 记录了 HTTP 流式传输的分块与 TLS 缓冲配置、选型依据、对照实验和回归检查方法。

## 服务启动与停止

[Server](include/netdisk-cpp/server/Server.hpp) 统一管理 HTTPS、WSS 和可选的 gRPC 监听。HTTPS 和 WSS 共用端口。gRPC 使用单独的 TLS 端口，支持能力查询、文件列表和文件属性查询。上传、下载和回执仍通过原有的 HTTPS、WSS 接口完成。

`NETDISK_ENABLE_GRPC` 默认关闭，与历史探针的 `NETDISK_BUILD_GRPC_PROBE` 独立。开启编译选项后仍需显式传入 `--grpc-port` 才会启动 gRPC。以下示例使用已有的 SQLite 数据库和匹配的 PEM 证书链、无口令私钥。

```sh
netdisk --database-path users.db --listen-address 127.0.0.1 --http-port 8443 --grpc-port 8444 --tls-cert-chain server-chain.pem --tls-private-key server-key.pem --threads 2 --work-mode auto --shutdown-timeout 30
```

| 参数 | 行为 |
| --- | --- |
| `--listen-address`、`--http-port` | HTTPS/WSS 默认监听 `::`，必须指定端口 |
| `--grpc-listen-address`、`--grpc-port` | gRPC 默认地址为 `127.0.0.1`，启用后端口必须与 HTTPS 不同 |
| `--tls-cert-chain`、`--tls-private-key` | 两项成对提供，两个入站监听共用。启用 gRPC 时必填。仅 HTTPS/WSS 可沿用内置测试证书 |
| `--tls-verify-peer` | 仅控制出站 TLS 校验，默认开启 |
| `--threads` | 共享应用层网络线程数，默认为硬件并发数，探测不到时为 1。必须为正数 |
| `--work-mode` | 通用任务的调度模式，可选 `auto`、`dedicated`、`compact` 或 `shared`。默认为 `auto` |
| `--shutdown-timeout` | 网络收尾时限，单位为秒，默认 30，必须为正数 |

每个 Server 实例只调用一次 `run()`。调用方持有数据库与日志器直至返回。启动失败会释放已绑定的端口。各 HTTP/WSS 会话和各 RPC 在共享 Asio `io_context` 上使用独立的 strand，业务继续使用 Cobalt。gRPC 内部线程和工作池的线程数独立于 `--threads`。

其他线程可重复调用 `requestStop()`。SIGINT 和 SIGTERM 进入同一停止流程。服务停止接收新请求，通知本机发起的传输取消，允许在途 HTTP 响应完成，并向已升级的 WebSocket 发送 1001。到期关闭剩余连接。gRPC 在协调线程等待关闭，应用执行器继续处理完成回调。已开始且不可中断的文件操作可能使进程退出晚于网络时限。

## 工作调度

每个 Server 都拥有独立的 [WorkManager](include/netdisk-cpp/core/work/WorkManager.hpp)，由本实例的协议处理器共享。网络协程异步等待工作许可，任务结束后回到原 strand。阻塞式文件、数据库和归档操作使用独立工作线程。能力查询仍在 RPC 自己的 strand 上完成。

| `--work-mode` | 通用工作线程 | 行为 |
| --- | ---: | --- |
| `auto` | 1～2 | 初始两条，按整机 CPU 忙碌率调节 |
| `dedicated` | 2 | 固定两条 |
| `compact` | 1 | 固定一条 |
| `shared` | 1 | 仅显式允许的短计算可借用网络线程。当前只开放已枚举的小型文件列表编码，最多 32 项，每项文件名和绝对路径分别不超过 256 和 512 个原生字符单元 |

`auto` 每秒采样。连续 5 次达到 85% 时降到一条，连续 15 次不超过 55% 且通用池有任务时恢复两条。实际变化后冷却 30 秒，期间继续累计。采样失败、计数回退或间隔达到 1.5 秒会重置连续计数，保留当前档位。Windows 使用 `GetSystemTimes`，Linux 读取 `/proc/stat`。其他平台保持初始档。降档只限制后续派发，已执行的任务自然完成。`auto` 不会切到 `shared`。

| 任务 | 执行上限 | 在途上限，含执行中 | 额外等待上限 |
| --- | ---: | ---: | ---: |
| 通用文件与计算 | 1～2 | 4 | 8 |
| 流式归档输出、入站解包、目录缓存 | 4 | 4 | 8 |
| 主动上传 | 2 | 2 | 4 |
| 主动下载解包 | 2 | 2 | 4 |
| 登录 | 1 | 1 | 16 |

归档池按三个方向轮换，同类请求按到达顺序派发。主动传输的准备、归档或解包复用一个许可，防止自传时重复占用同类资源。入站批量上传在发送 `100 Continue` 前申请许可。等待队列已满时，尚未开始响应的普通 HTTP 请求返回 503 并关闭连接。已有批量传输控制接口保留原业务状态。

嵌入方可调用 [Server::trySetWorkMode](include/netdisk-cpp/server/Server.hpp)。切换成功返回 `applied`，重复设置同一模式返回 `unchanged`，不会重置计数。有活动传输或待完成任务时返回 `busy`，未就绪或停机中返回 `stopping`。手动模式停用自动采样，重新选择 `auto` 会建立新基准。切换仅对当前实例生效，没有远程管理端点或持久化配置。

`Server::workStatistics()` 提供最近的 CPU 忙碌率（万分比）、冷却秒数、模式和目标变更次数，以及各池的线程、许可、队列、峰值、累计结果、平均和最长等待时间。计数按许可统计，一次传输的多个子任务只计一次。完成表示工作调用正常结束，协议级失败以业务回执为准。停机首先关闭新请求入口，已受理请求在截止前可完成必要的后续工作。到期取消剩余等待，运行中的阻塞调用安全返回后再回收工作线程。

## 登录与 gRPC 只读查询

1. 通过 HTTPS `POST /login` 提交 `username` 和 `password`，从成功响应取出 `Token`。HTTPS 和 WSS 保留原有请求头及浏览器票据用法。
2. 建立信任服务端证书的 gRPC TLS 通道。每次调用添加唯一的 `authorization` 元数据，值为 `Bearer <Token>`。只传令牌，不另传用户名。请勿将令牌写入命令行或日志。
3. 使用空请求调用 [Transfer.GetCapabilities](proto/netdisk/transfer/v1/transfer.proto)。普通用户和管理员均可查询。返回版本 1、`download` 列表以及 `list_files`、`get_file_info` 两个开关。旧服务未返回的开关按关闭处理。`download` 与 HTTPS `GET /service/capabilities` 共用 `archiveProfiles()`，按归档方法和编解码器匹配最低、最高及默认压缩等级。

签名密钥与活跃会话只保存在当前 Server 实例内。令牌有效期为两小时，每位用户最多保留十个，成功认证会刷新最近使用顺序。退出重启后需重新登录。缺少凭据、重复头、校验失败、过期或已淘汰时返回 `UNAUTHENTICATED`。已认证但无权限返回 `PERMISSION_DENIED`。启动和停止期间尚能到达控制器的请求返回 `UNAVAILABLE`。

### 文件列表与属性

两个 RPC 均使用上述凭据，接受服务端的 UTF-8 绝对路径。Windows 也接受盘符形式（如 `D:`）。无需 URL 或 Base64 编码。普通用户和管理员均可查询服务进程有权读取的路径。请按部署需要限制服务账号的文件系统权限和监听地址。

| RPC | 请求与结果 |
| --- | --- |
| `ListFiles` | 将 `path` 设为 `root` 可枚举根目录。传入目录时仅列出直接子项，顺序由文件系统决定。普通文件返回该文件一项。空目录直接以 `OK` 结束 |
| `GetFileInfo` | 传入文件或目录，返回 `file` 及 `is_regular_file`。后者与 HTTPS `checkFileExists` 的普通文件判定对应。虚拟路径 `root` 仅用于列表 |

`FileInfo` 提供 `file_name`、`absolute_path`、`is_directory`、`file_size` 和 `last_modified_ms`。修改时间沿用 HTTPS 的毫秒值。请用字段存在性区分零字节和大小未知。盘符根目录可报告卷容量。

列表按流返回，每批 `files` 最多 128 项，单批 Protobuf 消息不超过 256 KiB。每个服务实例最多同时持有 32 个列表游标。读取下一批前等待上一次写完成，网络等待期间释放文件工作许可。目录枚举期间发生的文件变化可能影响结果。客户端应设置截止时间，提前退出时取消调用，读至流末尾后检查最终状态。**仅 `OK` 表示列表完整**，出错后重新列举时不要拼接上次的部分结果。

空路径、相对路径和内嵌 NUL 返回 `INVALID_ARGUMENT`。路径不存在返回 `NOT_FOUND`，无权访问返回 `PERMISSION_DENIED`。工作队列或游标已满、单项超过批次限制时返回 `RESOURCE_EXHAUSTED`。

### 本机功能测试

在项目构建依赖外准备支持回调 Reactor 的 asio-grpc、gRPC、Protobuf 及代码生成工具、Boost.Cobalt、Python 3 和 OpenSSL 命令行。示例使用独立的单配置构建目录。

```sh
cmake -S . -B build/grpc-functional -DCMAKE_BUILD_TYPE=Release -DNETDISK_ENABLE_GRPC=ON
cmake --build build/grpc-functional --target netdisk netdisk-server-test netdisk-grpc-capabilities-test
python -B tests/grpc_capabilities.py build/grpc-functional/netdisk-grpc-capabilities-test
python -B tests/server.py build/grpc-functional/tools/netdisk/netdisk build/grpc-functional/netdisk-grpc-capabilities-test build/grpc-functional/netdisk-server-test
```

Windows 下给可执行文件路径加上 `.exe`。两个脚本均支持 `--openssl` 指定程序路径。[只读查询测试](tests/grpc_capabilities.py) 覆盖能力字段、长路径分批、慢读、过载、取消、截止时间及错误状态。[集成测试](tests/server.py) 使用临时数据库、一次性证书和 IPv4 回环端口，验证真实登录、跨协议会话、HTTPS 与 gRPC 文件属性一致性、端口冲突回滚和活动停机。可加 `--off <另一个关闭 gRPC 构建的主程序路径>` 检验关闭构建对显式启用请求的拒绝。

### 工作池回归

使用上面的隔离构建目录，准备好运行库和 PATH 中的 OpenSSL。两个 Python 脚本只使用临时目录和回环端口，测试进程的标准输入提供切换命令。正式程序只解析启动选项。

```sh
cmake --build build/grpc-functional --target netdisk netdisk-work-test netdisk-server-test
build/grpc-functional/netdisk-work-test
python -B tests/work_modes.py build/grpc-functional/tools/netdisk/netdisk build/grpc-functional/netdisk-server-test
python -B tests/work_shutdown.py build/grpc-functional/netdisk-server-test
python -B tests/download_http.py build/grpc-functional/tools/netdisk/netdisk /path/to/bsdtar 1
```

最后一条命令的第二个参数应为本机 `bsdtar` 的实际路径，末尾参数为网络线程数。另用 3 条网络线程复测。测试包含 6 路自上传与 6 路自下载同时执行，并验证解出文件的 SHA-256。
