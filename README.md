# netdisk-cpp

[原生 HTTP/3 传输](docs/http3.md) 说明如何配置 QUIC 监听、选择 `http3` 或 `http3-auto`，以及上传回执丢失和多流中断时如何恢复。

[服务器状态](docs/server-status.md) 说明管理员如何用网页账号菜单或 `netdisk status` 查看整机 CPU、五个工作池的积压及传输配额，支持 HTTPS、gRPC 查询和 WSS 实时观察。

[独立文件及目录完整性核验](docs/integrity-verification.md) 提供只读的 `netdisk verify` 和网页核验入口，可比较 SHA-256、目录结构及软硬链接，支持本机、HTTPS、gRPC 和两台网盘之间的核验。

[传输限速与并发控制](docs/transfer-limits.md) 说明 HTTPS 与 gRPC 共用的服务端上限、原生命令 `--limit-rate` 和 `--jobs`、网页并发及后台任务调速。默认不限速，普通文件客户端默认串行。

[上传与下载性能调优指南](docs/transfer-performance.md) 记录了 HTTP 流式传输的分块与 TLS 缓冲配置、选型依据、对照实验和回归检查方法。

[数据库访问层](docs/repository.md) 介绍通用存取接口、内存和 SQLite 实现、协程调度及兼容性验证。

## 构建时更新网页

在已配置好的构建目录中执行 `cmake --build build --config Release --target netdisk`。生成嵌入资源之前，`NetdiskFrontend` 检查网页源码、构建配置、依赖锁文件、发布脚本和已发布的页面及资源。与 `frontend/published.sha256` 一致时直接使用仓库内的 `data/user`，无需安装 Node.js。每个构建目录独立记录上次嵌入的网页内容。

网页变动、摘要缺失或资源被删改时，CMake 在 `frontend` 中自动运行 `npm run publish`，依次检查 TypeScript、构建 Vite 页面并更新 `data/user`，然后打包进本次可执行文件。首次修改网页或依赖锁文件变更后，请先在仓库根目录执行 `npm --prefix frontend ci`。构建过程不会自动安装依赖，发布失败时会停止。多个 CMake 构建目录会串行检查和发布网页，请勿在编译期间手工替换资源。

只想检查并更新网页时可运行 `cmake --build build --target NetdiskFrontend`。提交前将源码、`data/user` 中更新或移除的资源和 `frontend/published.sha256` 一起纳入版本控制。单独执行 `npm run build` 只更新 `frontend/dist`。

## 服务启动与停止

[Server](include/netdisk-cpp/server/Server.hpp) 统一管理 HTTPS、WSS 和可选的 gRPC 监听。HTTPS 和 WSS 共用端口。gRPC 使用单独的 TLS 端口，提供能力查询、退出登录、文件列表、文件属性、普通文件上传和下载、批量压缩上传和下载及批量下载链接管理以及服务器后台任务管理。批量链接中的文件由 HTTPS 提供。

`NETDISK_ENABLE_GRPC` 默认关闭，与历史探针的 `NETDISK_BUILD_GRPC_PROBE` 独立。开启编译选项后仍需显式传入 `--grpc-port` 才会启动 gRPC。以下示例使用已有的 SQLite 数据库和匹配的 PEM 证书链、无口令私钥。

```sh
netdisk --database-path users.db --listen-address 127.0.0.1 --http-port 8443 --grpc-port 8444 --tls-cert-chain server-chain.pem --tls-private-key server-key.pem --threads 2 --work-mode auto --shutdown-timeout 30
```

| 参数 | 行为 |
| --- | --- |
| `--listen-address`、`--http-port` | HTTPS/WSS 默认监听 `::`，必须指定端口 |
| `--http3-listen-address`、`--http3-port` | HTTP/3 使用 UDP，地址默认沿用 `--listen-address`，需在编译时启用 `NETDISK_ENABLE_HTTP3` 并在启动时指定 UDP 端口 |
| `--grpc-listen-address`、`--grpc-port` | gRPC 默认地址为 `127.0.0.1`，启用后端口必须与 HTTPS 不同 |
| `--resumable-upload` | 普通文件断点续传与回执。默认 `off`，可选 `http`、`grpc`、`both`。选择 `grpc` 或 `both` 时还需 `--grpc-port` |
| `--archive-receipts` | 接收端归档回执默认保存在 `memory`。选择 `sqlite` 可在重启后查询，两个协议共用可执行文件同目录的 `uploads.db`，独立于普通文件续传 |
| `--task-history` | 执行端后台任务历史。默认 `memory`，选择 `sqlite` 后可在重启并重新登录后查看历史、核实符合条件的上传。与普通续传及接收端回执分别配置，共用 `uploads.db` |
| `--upload-verification` | 续传文件校验默认 `stream`。选 `readback` 会在发布前额外重读临时文件 |
| `--tls-cert-chain`、`--tls-private-key` | 两项成对提供，两个入站监听共用。启用 gRPC 时必填。仅 HTTPS/WSS 可沿用内置测试证书 |
| `--tls-ca-file` | 指定出站 HTTPS 和 gRPC 唯一信任的 PEM 证书集，支持多张[本地自签名证书和私有 CA](docs/local-tls.md)。服务端和原生命令均可使用 |
| `--tls-verify-peer` | 服务端出站 HTTPS 证书和主机名校验，默认开启。关闭时不得指定信任文件，gRPC 始终验证证书 |
| `--threads` | 共享应用层网络线程数，默认为硬件并发数，探测不到时为 1。必须为正数 |
| `--work-mode` | 通用任务的调度模式，可选 `auto`、`dedicated`、`compact` 或 `shared`。默认为 `auto` |
| `--shutdown-timeout` | 网络收尾时限，单位为秒，默认 30，必须为正数 |

每个 Server 实例只调用一次 `run()`。调用方持有数据库与日志器直至返回。启动失败会释放已绑定的端口。各 HTTP/WSS 会话和各 RPC 在共享 Asio `io_context` 上使用独立的 strand，业务继续使用 Cobalt。gRPC 内部线程和工作池的线程数独立于 `--threads`。

其他线程可重复调用 `requestStop()`。SIGINT 和 SIGTERM 进入同一停止流程。服务停止接收新请求，通知本机发起的传输取消，允许在途 HTTP 响应完成，并向已升级的 WebSocket 发送 1001。到期关闭剩余连接。gRPC 在协调线程等待关闭，应用执行器继续处理完成回调。已开始且不可中断的文件操作可能使进程退出晚于网络时限。

HTTP 请求和会话异常由每个 Server 按需启动的独立线程解析调用栈并记录日志。网络线程只采集异常摘要和栈帧，响应不等待符号解析。最多排队 128 条，每条保留至多 4 KiB 摘要和 128 帧。队列满或无法立即取得队列锁时，服务丢弃本条诊断，在后续日志中汇总丢弃数。关闭时，尚未开始解析的记录只输出摘要。已经开始的符号解析可能使进程退出晚于网络关闭。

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

## 登录与 gRPC 文件访问

1. 通过 HTTPS `POST /login` 提交 `username` 和 `password`，从成功响应取出 `Token`。HTTPS 和 WSS 保留原有请求头及浏览器票据用法。
2. 建立信任服务端证书的 gRPC TLS 通道。每次调用添加唯一的 `authorization` 元数据，值为 `Bearer <Token>`。只传令牌，不另传用户名。请勿将令牌写入命令行或日志。
3. 使用空请求调用 [Transfer.GetCapabilities](proto/netdisk/transfer/v1/transfer.proto)。普通用户和管理员均可查询。返回版本 1、`download` 列表以及 `list_files`、`get_file_info`、`download_file`、`upload_file`、`download_archive`、`upload_archive`、`batch_download_links`、`session_logout`、`logout_all_sessions`、`transfer_tasks`、`background_batch_upload`、`background_extraction`、`background_grpc_upload`、`background_archive_pull`、`background_grpc_pull`、`background_verified_https_upload` 等能力开关。旧服务未返回的开关按关闭处理。`download` 与 HTTPS `GET /service/capabilities` 共用 `archiveProfiles()`，按归档方法和编解码器匹配最低、最高及默认压缩等级。

签名密钥与活跃会话只保存在当前 Server 实例内。令牌有效期为两小时，每位用户最多保留十个，成功认证会刷新最近使用顺序。已通过鉴权的文件传输不会因令牌过期中断。新的请求（包括下一段续传和最终提交）仍需有效令牌。服务重启后需重新登录。缺少凭据、重复头、校验失败、令牌过期、已退出或已淘汰时返回 `UNAUTHENTICATED`。已认证但无权限返回 `PERMISSION_DENIED`。启动和停止期间尚能到达控制器的请求返回 `UNAVAILABLE`。

### 退出登录

在网页的账号菜单中选择「退出登录」可撤销当前令牌。选择「退出全部设备」需再次输入密码，成功后当前服务器上该账号的所有已有登录都会失效。连接旧版服务时，网页仅提供「清除本机登录信息」，服务器上的令牌可能仍然有效。

HTTPS `POST /service/session/logout` 和 gRPC `Transfer.Logout` 共用会话。退出会使关联的下载票据和批量链接失效，并关闭相应的进度连接。服务器允许已通过鉴权的传输继续，但离开网页可能中断浏览器任务。详见[会话管理、接口及退出后的恢复](docs/session-management.md)。

### 服务器后台任务

两台网盘之间可以从源端「批量上传」，也可以在接收端打开「下载并解压」，选择「远端网盘」，填写源网盘的主机和登录端口、账号、文件或目录绝对路径及接收端保存目录。命令行使用 [`netdisk task extract --peer`](docs/transfer-tasks.md#从远端网盘主动拉取)。两种拉取协议均通过 TLS 连接，支持[代理](docs/outbound-network.md)和 [TLS 握手分段](docs/tls-hello-records.md)，默认不覆盖。源端实时压缩，接收端流式解包，网页或终端无需中转文件。

需要补齐目标目录缺少的文件时，在校验上传或远端网盘拉取中选择「跳过已有的同名普通文件」，或在原生命令后加 [`--on-conflict skip`](docs/native-archive-upload.md#同名文件处理)。它只按归档内相对路径判断，**不会比较或更新已有文件内容**。建议先加 `--preflight` 核对预计跳过的数量。归档仍会完整传输。

需要按内容更新时，使用 `--on-conflict overwrite-if-different`。已有普通文件内容相同就保留，不同才替换，缺少的文件会新建。若希望遇到差异就停止，使用 `--on-conflict skip-identical`。两者均可用于原生归档上传、下载并解包和[网盘间校验传输](docs/transfer-tasks.md#同名文件处理)。[预检](docs/archive-preflight.md)默认只读元数据。需要提前判断哪些同名文件会被保留时，加 `--preflight --compare-content`。正式解包仍会重新比较。

要减少重复传输，可在 tar 或其压缩变体上使用 [`--incremental` 文件级增量传输](docs/archive-incremental.md)。正式传输会重新比对同名普通文件，只打包新增和需要覆盖的文件。网页也可在服务器间校验上传和拉取时启用。

若同名大文件只有局部变动，可在 `--on-conflict overwrite-if-different` 下改用 [`--delta` 块级增量传输](docs/archive-delta.md)。支持原生归档上传、下载并解包和网页发起的服务器间任务。两端都需支持，接收端需为新文件留足暂存空间。

需要先估算流量和磁盘空间时，在普通文件 `--delta` 或归档 `--incremental`、`--delta` 命令上加 [`--preflight`](docs/delta-preflight.md)。网页的服务器间传输选择增量方式后也能预检。预检只交换计划和校验信息，正式传输会重新计算。即使只需要发送少量新数据，接收端仍可能需要暂存整个新文件。

要把不同目录的同名文件传到一起，在「批量上传」的 HTTPS 校验或 gRPC 模式，或在「下载并解压」的远端网盘模式勾选「保留目录结构」。填写源网盘上的基目录，每行输入一个源路径。命令行使用 [`--relative-to`](docs/transfer-tasks.md#保留目录结构)。

登录后在「批量上传」或「下载并解压」发起任务。服务器受理后可以关闭页面。在首页或工作区打开「后台任务」，可查看当前账号的进度和近期结果，或停止任务。刷新、断线和退出登录都不会主动停止已受理的后台任务。换设备后用同一账号登录即可重新查看。

HTTPS 与 gRPC 可交叉启动、查询和停止任务。任务结束后保留至多 24 小时，每用户最多 100 条、每实例最多 1,000 条。默认历史随实例退出而清空。在执行端启用 [`--task-history sqlite`](docs/transfer-tasks.md#任务历史与重启恢复) 可恢复记录，重启不会自动重发归档或继续解包。接收端可单独配置[回执持久化](docs/native-archive-upload.md#接收端持久化)。若校验上传显示「结果待核实」且支持核实，可在网页任务详情或用 [`netdisk task verify`](docs/transfer-tasks.md#核实上传结果) 查询原接收端。没有可靠回执时，请先检查目标文件。详见[后台任务接口与恢复说明](docs/transfer-tasks.md)。

原生命令 `netdisk task` 可以管理同一批服务器任务。例如从网页启动后，在命令行执行 `netdisk task list --server https://localhost:8443 --username user` 查看任务编号，再用 `netdisk task watch --server https://localhost:8443 --username user --task <编号>` 持续观察。在 `task list` 后加 `--watch` 可持续接收当前账号的[完整列表和变更](docs/transfer-tasks.md#持续观察任务列表)，包括其他设备新建的任务。`watch` 和 `--wait` 默认通过 [WSS 接收进度](docs/transfer-tasks.md#实时观察与断线恢复)，HTTPS 和 gRPC 控制命令共用同一条通知通道。网络环境不支持 WebSocket 时可指定 `--watch-mode poll`。

创建后台任务时可以填写名称，或在 `netdisk task upload`、`netdisk task extract` 中加 `--name "家庭照片备份"`。在「后台任务」页或用 `netdisk task rename` 修改名称，同一账号的其他设备可同步看到。网页搜索框和 `netdisk task list --search "照片"` 都可以按名称或编号筛选。详见[任务命名与搜索](docs/transfer-tasks.md#任务命名与搜索)。

「后台任务」可按当前筛选结果批量停止传输，或隐藏、恢复已结束的记录。命令行可先用 `netdisk task manage --server https://localhost:8443 --username user --action hide --all --dry-run` 预览将隐藏的成功记录。隐藏对同一账号的其他设备生效，文件和历史保留期限不变。详见[批量管理与记录整理](docs/transfer-tasks.md#批量管理与记录整理)。

使用 [服务器后台任务命令](docs/transfer-tasks.md#原生客户端)从一台网盘向另一台网盘发送目录时，数据直接在两台服务器之间传输。网页在发送端支持时优先选择 [HTTPS 校验上传](docs/transfer-tasks.md#服务器间-https-校验上传)。命令行使用 `netdisk task upload --https-mode verified`，也可选择 [gRPC 传输](docs/transfer-tasks.md#服务器间-grpc-批量上传) `--peer-protocol grpc --peer-grpc-port <接收端端口>`。两者默认不覆盖，成功后可核对归档 SHA-256 和文件数量。**命令行省略传输选项时仍使用 [HTTPS 兼容上传](docs/transfer-tasks.md#服务器间-https-校验上传)，可能覆盖同名文件。** 向原 Java 版网盘发送时，请显式选择 [HTTPS（原 Java 版）](docs/transfer-tasks.md#向原-java-版上传) 或使用 `--https-mode java`，跳过接收端不支持的能力查询。

### 文件列表、名称搜索与属性

使用 `netdisk ls` 浏览远端目录，使用 `netdisk find` 按名称搜索，使用 `netdisk stat` 查询指定路径的属性。省略 `ls` 的 `--path` 时枚举远端根目录。命令默认使用 HTTPS，均可选择 gRPC。

```powershell
netdisk ls --server https://localhost:8443 --username user
netdisk ls --server https://localhost:8443 --username user --path "D:\资料"
netdisk find --server https://localhost:8443 --username user --path "D:\资料" --name 报告 --type file --recursive
netdisk stat --server https://localhost:8443 --username user --protocol grpc --grpc-port 8444 --path "D:\资料\报告.pdf"
```

标准输出每项一行 JSON。目录按服务端枚举顺序逐批返回，仅退出码为 0 才表示完整成功。`find` 只匹配文件名或目录名，默认查当前目录，最多返回 1,000 项。截断或跳过项目时退出码为 2，统计写入标准错误。HTTPS 接口为 `POST /service/file/list`、`POST /service/file/search` 和 `POST /service/file/info`。`netdisk upload list`、`netdisk download list` 仍查询本机任务。

打包 LLVM 等包含文件别名的目录前，可用 `ls --inspect-links` 查看链接类型，用 `stat --inspect-links` 查看软链接的相对目标。`find --type symlink` 查找软链接，`find --type hardlinked` 查找拥有多个名称的普通文件。解包后，`stat --same-file-as` 可验证硬链接关系。网页可在「列表设置」中开启「显示链接信息」。[检查链接关系](docs/native-files.md#检查链接关系)和[打包时保留链接](docs/archive-links.md)可分别启用。

网页「文件管理」按服务端能力启用流式目录预览和按需刷新属性。读完并校验后全局排序，每页 100 项，可跨页选择。取消或出错时保留上次成功打开的目录。输入关键词可即时筛选整个已加载目录，旧版服务端也可用。服务器支持搜索时，勾选「包含子目录」并按回车即可递归查找。详见[远端文件查询与双协议接口](docs/native-files.md)。

点击「下载」保存普通文件或目录的 `.7z`。支持[浏览器下载与预览](docs/native-download.md#浏览器下载与预览)的服务端通过 HTTPS 正文接收路径，下载和预览地址均不含用户名、登录令牌或源路径。浏览器可为同一版本的文件请求剩余字节，能否自动恢复取决于浏览器。旧版服务端仍使用含登录信息的旧接口，请勿分享这些地址。

单选目录后，点击「获取批量下载链接」，将 `batch_download_link.txt` 导入下载工具，全部保存到同一个空目录。检查随附的 `move_path.ps1` 后可手动恢复文件名和目录结构。新链接只含编号文件名和该项的临时密钥。**持有链接即可读取对应内容**，请妥善保管文本文件，下载后可在「批量下载链接」中撤销整批链接。详见[使用方法、权限和双协议接口](docs/batch-download.md)。

在「文件管理」跨页勾选文件和目录，点击「下载压缩包」。支持 [浏览器归档下载](docs/native-archive-download.md#浏览器归档下载) 的服务端通过 HTTPS 正文接收清单，下载地址只含一次下载的编号。清单上限为 1 MiB。准备阶段可在页面取消，开始下载后请在浏览器下载管理器中查看进度或取消。

三个文件查询 RPC 均使用上述凭据，接受服务端的 UTF-8 绝对路径。Windows 也接受盘符形式（如 `D:`）。无需 URL 或 Base64 编码。普通用户和管理员均可查询服务进程有权读取的路径。请按部署需要限制服务账号的文件系统权限和监听地址。

| RPC | 请求与结果 |
| --- | --- |
| `ListFiles` | 将 `path` 设为 `root` 可枚举根目录。传入目录时仅列出直接子项，顺序由文件系统决定。普通文件返回该文件一项。空目录直接以 `OK` 结束 |
| `SearchFiles` | 按名称子串、类型和可选的递归深度搜索。流末尾返回扫描、命中、跳过计数与结束原因，详见[搜索范围与限制](docs/native-files.md#按名称搜索) |
| `GetFileInfo` | 传入文件或目录，返回 `file` 及 `is_regular_file`。后者与 HTTPS `checkFileExists` 的普通文件判定对应。虚拟路径 `root` 仅用于列表 |

`FileInfo` 提供 `file_name`、`absolute_path`、`is_directory`、`file_size` 和 `last_modified_ms`。修改时间沿用 HTTPS 的毫秒值。请用字段存在性区分零字节和大小未知。盘符根目录可报告卷容量。

列表按流返回，每批 `files` 最多 128 项，单批 Protobuf 消息不超过 256 KiB。每个服务实例最多同时持有 32 个列表游标。读取下一批前等待上一次写完成，网络等待期间释放文件工作许可。目录枚举期间发生的文件变化可能影响结果。客户端应设置截止时间，提前退出时取消调用，读至流末尾后检查最终状态。**仅 `OK` 表示列表完整**，出错后重新列举时不要拼接上次的部分结果。

空路径、相对路径和内嵌 NUL 返回 `INVALID_ARGUMENT`。路径不存在返回 `NOT_FOUND`，无权访问返回 `PERMISSION_DENIED`。工作队列或游标已满、单项超过批次限制时返回 `RESOURCE_EXHAUSTED`。

### 普通文件下载与续传

当 `download_file` 为真时，普通用户和管理员均可调用 [Transfer.DownloadFile](proto/netdisk/transfer/v1/transfer.proto)。传入服务端普通文件的 UTF-8 绝对路径和同一套 Bearer 凭据。服务账号可读取的普通文件均在此功能的访问范围内。下载目录或将多项保存到一个归档中时，请使用 `DownloadArchive` 或 HTTPS 归档接口。

每次请求至多选一个字节范围，偏移从 0 开始，终点包含在内。

| 请求字段 | 返回内容 |
| --- | --- |
| 只传 `path` | 整个文件。空文件只返回头消息 |
| `range.first = 100` | 从偏移 100 读到末尾 |
| `range.first = 0`、`range.last = 0` | 第一个字节。省略 `last` 和显式传 0 含义不同 |
| `suffix_length = 377` | 最后 377 字节，文件较短时返回整个文件 |

终点超出文件时截到末尾。反向范围或零后缀返回 `INVALID_ARGUMENT`，起点到达或越过文件末尾、对空文件指定范围返回 `OUT_OF_RANGE`。非普通文件返回 `FAILED_PRECONDITION`。

1. 第一条响应是 `header`，记录全长 `file_size`、实际起点 `offset`、本次长度 `length` 和版本 `version`。随后每条 `chunk` 含文件内的绝对偏移 `offset` 和最多 256 KiB 的非空 `data`。
2. 原生客户端对文件正文不设固定传输总时限，可主动取消。逐块核对偏移并写入临时文件。只在收到的字节连续、总数等于 `length` 且最终状态为 `OK` 时确认完成。提前 EOF 返回 `DATA_LOSS`，收尾时发现版本变化返回 `ABORTED`。
3. 中断后用原 `version` 作为 `if_version`，将新的 `range.first` 设为原 `offset` 加已确认写入的字节数。只要原请求还有字节未写，就可以续传到 `offset + length - 1`，后缀请求也按这个绝对范围恢复。若已收齐但未取得最终成功状态，请重新请求原范围。版本不符在发送头消息前返回 `FAILED_PRECONDITION`，应丢弃旧进度并重新下载。

同一次下载使用同一个打开的句柄。版本标记来自文件标识、大小和高精度修改时间，只能检测这些属性发生的变化。内容被改写而属性保持不变时，仍需独立的内容摘要来验证完整性。

下载和列表各有 32 个并发名额。名额或工作队列已满时返回 `RESOURCE_EXHAUSTED`。服务端等上一次写入完成再读下一块，网络等待期间不占用文件工作许可。客户端提前退出时应取消 RPC。下载活动期间切换工作模式返回 `busy`。

### 普通文件上传

启用 gRPC 监听后，`GetCapabilities` 返回 `upload_file = true`。已通过 Bearer 鉴权的普通用户和管理员均可上传到服务账号有写权限的目录。普通上传无需启用断点续传。仅开启普通上传不会创建 `uploads.db`。

**升级提示**　请从旧启动命令中移除 `--grpc-allow-upload`。该参数已删除，继续传入会导致启动失败。原先只读的 gRPC 部署升级后也将允许普通文件上传。请核对服务账号的目录写权限和监听范围。

[Transfer.UploadFile](proto/netdisk/transfer/v1/transfer.proto) 采用客户端流。使用同一套 Bearer 凭据。原生客户端对普通上传和续传写入不设固定传输总时限。按以下顺序发送消息。

1. 先发送一条 `header`，其中 `directory` 为服务端 UTF-8 绝对目录，`file_name` 是单个文件名，`file_size` 为必填字节数，范围为 0 至 2⁶³−1。目录不存在时创建。默认 `confirmed = false`，普通文件已存在或其他上传抢先发布时返回 `ALREADY_EXISTS`。只有允许覆盖时才传 `confirmed = true`。
2. 从 0 开始发送连续的 `chunk`。每次 `offset` 等于之前已发送的字节数，`data` 为 1 至 262144 字节。空文件跳过这一步。
3. 发送一条空的 `commit` 消息，随后半关闭发送端（C++ 同步客户端调用 `WritesDone()`）。空文件也必须提交。只有最终状态为 `OK` 且回执 `bytes_written` 等于声明长度，才可确认上传成功。

每个实例最多同时接收 32 路普通文件上传。每次写完一块再请求下一块，等待客户端期间释放文件工作许可。单块过大、并发名额或工作队列已满会返回 `RESOURCE_EXHAUSTED`。消息顺序错误、偏移不连续、长度不符、缺少提交或提交后又发送消息会返回 `INVALID_ARGUMENT`。

服务端在目标目录创建独占临时文件，收齐字节、收到提交并读到流末尾后关闭文件，再发布到目标路径。发布前发现取消、超时或写入失败时清理临时文件，保留原目标。若发布成功但客户端没有收到回执，文件可能已经生效，请先核对目标内容。重试需要从头上传，请勿自动开启覆盖。此接口只处理单个普通文件。传输目录或多个文件时可使用 `UploadArchive`。

### 普通文件块级差异传输

原生 `netdisk upload` 和 `netdisk download` 支持 [`--delta`](docs/file-delta.md)。适合更新本地和远端已经存在的同名大文件，上传需要服务端开启对应协议的续传。替换已有目标仍须 `--confirmed`。中断后按普通文件的 `resume --task` 操作，可从同一实例的另一协议继续。归档模式的 `--archive --delta` 仍使用独立的归档计划和冲突策略。

### 普通文件断点续传和幂等回执

原来的 HTTPS 上传和 gRPC `UploadFile` 仍按单次上传处理。要启用[续传接口](docs/resumable-upload.md)，在上述命令中添加 `--resumable-upload http`，或添加 `--resumable-upload both` 以允许同一用户跨协议续传。关闭 gRPC 构建时仍可启用 HTTP。**服务进程需要对可执行文件所在目录有写权限**，启用时在该目录创建或打开 `uploads.db`。它与保存用户的数据库分开。正文保存在目标目录，提交时在原目录发布。

新客户端默认采用 `STREAMING`，边发送边计算 SHA-256，在提交时提供整文件摘要。可选 `PRECOMPUTED` 适合已知完整摘要的文件。两种方式均要求逐段校验并显式提交。网页的「文件管理 → 上传文件」支持一次选择一个或多个普通文件，按顺序处理。服务端启用 HTTPS 续传后，网页自动采用 `STREAMING`，支持暂停、恢复和取消。刷新后请重新选择原文件，详见[浏览器续传说明](docs/resumable-upload.md#浏览器上传)。未启用时，新文件沿用普通上传。

上传文件夹请使用「批量上传」。网页负责提交任务和展示进度，文件读取、压缩和传输均由 exe 完成。

### 原生上传客户端

`netdisk` 同时提供服务端和原生上传入口。原有服务端命令继续可用，也可以显式使用 `netdisk serve`。使用 `netdisk upload` 启动上传客户端，可选择 HTTPS 或 gRPC。两者都通过 `--server` 指定的 HTTPS 服务登录。交互时按提示输入密码。下面的第二条命令需要客户端开启 `NETDISK_ENABLE_GRPC`，服务端启用 `--grpc-port 8444 --resumable-upload both`。

```powershell
netdisk upload --server https://localhost:8443 --username user --source "D:\资料\文档.pdf" --destination "D:\接收"
netdisk upload --server https://localhost:8443 --username user --protocol grpc --grpc-port 8444 --resume-mode required --source "D:\资料\图片.png" --destination "D:\接收"
netdisk upload list
netdisk upload resume --task "替换为本地任务的 task"
```

默认按服务能力选择续传或普通上传。`--resume-mode required` 要求续传可用。只有新建任务可以选择普通上传。`--source` 可重复指定文件，默认不覆盖。按 Ctrl+C 退出后，用 `list` 找到本机未完成的续传任务，再用 `resume` 继续。证书信任、跨协议恢复、回执和取消见[原生客户端说明](docs/resumable-upload.md#原生客户端)。

### 原生下载客户端

`netdisk download` 支持通过 HTTPS 或 gRPC 下载一个或多个普通文件。两端使用相同的文件版本，可在中断后切换协议继续。下载进度保存在客户端，无需打开服务端上传续传开关。

```powershell
netdisk download --server https://localhost:8443 --username user --source "D:\资料\报告.pdf" --destination "E:\收件"
netdisk download list
netdisk download resume --task TASK --protocol grpc --grpc-port 8444
```

默认不覆盖已有文件。按 Ctrl+C 暂停，再将示例中的 `TASK` 替换为列表中的任务 ID。已知完整文件摘要时，可用 `--sha256` 指定预期值。详见[原生下载与跨协议续传](docs/native-download.md)。

### 归档传输预检

执行 `upload --archive`、`download --archive`、`task upload` 或 `task extract` 前，可加 `--preflight` 查看源文件、链接节省量、目标冲突与可用空间。网页在文件列表或批量传输页点击「归档预检」，查看扫描阶段和计数，或点击「取消预检」。网页可按来源、严重程度和问题类型筛选，查看冲突发生在哪一级目录，复制相对路径，或导出 JSON 报告。报告包含分类计数和最多 100 条样例。原生命令把进度写入标准错误，标准输出保留最终 JSON，可按 Ctrl+C 中断。默认预检只查元数据。显式选择内容比较时，两端读取同名且同大小的非空普通文件并交换 SHA-256 摘要。两种预检都不发送文件正文，也不创建后台任务。直链和 Java 兼容模式只能检查部分内容。详见[预检结果和检查范围](docs/archive-preflight.md)。

### 归档续传

在网盘服务器启用 `--archive-resume sqlite`，接收上传还需 `--archive-receipts sqlite`。客户端给 `upload --archive` 或 `download --archive --extract` 增加 `--resume-mode required`。暂停后保留已完成的文件，恢复时重新核验并生成剩余内容。服务器间后台任务需持久化历史。详见[操作示例、适用范围和恢复规则](docs/archive-resume.md)。

### 批量压缩上传

`netdisk upload --archive` 可通过 HTTPS 或 gRPC 把多个本地文件和目录打包发送，由服务端解包到目标目录。默认使用 ZIP，保留目录层级和空目录。要保留所选项相对于本机某个目录的路径，加上 [`--relative-to`](docs/native-archive-upload.md#保留目录结构)。

```powershell
netdisk upload --server https://localhost:8443 --username user --archive --method zstd --source "D:\资料\项目" --source "D:\资料\说明.txt" --destination "E:\收件"
```

已有目录会合并，默认拒绝覆盖同名文件。`--confirmed` 允许替换同名普通文件。客户端收到并核对完整回执后才报告成功。双方支持[归档回执查询](docs/native-archive-upload.md#查询归档回执)时，最终响应丢失会触发有限次查询，不自动重传。多个文件逐个发布，中途失败可能已发布部分文件。请先检查目标再决定是否重试。默认归档为一次性传输。需要保留完整文件时可启用[归档续传](docs/archive-resume.md)。接收端启动时添加 `--archive-receipts sqlite` 可保留回执。若查询返回 `IN_DOUBT`，请按原文件清单逐项核对目标，避免直接重传覆盖。详见[批量压缩上传及双协议接口](docs/native-archive-upload.md)。

### 保留归档内文件链接

上传 LLVM 这类有多个文件别名的目录时，给接收服务加上 `--allow-archive-links`，再在上传命令加上 `--preserve-links`。发送端按文件身份识别硬链接，软链接必须指向同一归档内的文件。下面的命令默认生成 Zstandard 压缩的 tar。

```powershell
netdisk upload --server https://localhost:8443 --username user --archive --preserve-links --source "D:\LLVM\bin" --destination "E:\工具"
```

[文件链接保留](docs/archive-links.md)也可用于网盘打包下载、原生解包、服务器间校验上传及远端拉取。默认不启用。需要在不支持链接的目标上复制文件时，解包操作可另加 `--link-fallback copy`。请核对回执中的 `links`。

### 批量压缩下载

`netdisk download --archive` 可通过 HTTPS 或 gRPC 把多个文件和目录打包成一个归档，默认使用 ZIP。服务端实时生成归档，客户端直接保存，支持现有全部 23 种归档配置。加上 [`--relative-to`](docs/native-archive-download.md#保留目录结构) 可保留所选项相对于远端基目录的路径，让不同目录的同名文件进入同一归档。网页在支持此功能的递归搜索结果中默认保留目录结构。

```powershell
netdisk download --server https://localhost:8443 --username user --archive --method zstd --name backup --source "D:\资料\项目" --source "D:\资料\说明.txt" --destination "E:\下载"
```

此命令生成 `backup.tar.zst`。选中的顶层路径缺失时整个请求失败。原生归档下载没有固定的传输总时限，已通过鉴权的下载不受后续令牌过期影响。保存压缩包时中断后需重新下载。直接解包时可选择[按完整文件续传](docs/archive-resume.md)。详见[批量压缩下载及双协议接口](docs/native-archive-download.md)。

加上 `--extract` 可直接解包到本地目录。网盘路径通过 HTTPS 或 gRPC 下载，也可以直接提供一个或多个 HTTP(S) 归档链接。直链模式不需要网盘账号，和网页的“下载并解压”共用 libarchive 的内容识别逻辑。

```powershell
netdisk download --server https://localhost:8443 --username user --archive --extract --source "D:\资料\项目" --destination "E:\下载"
netdisk download --archive --extract --source "https://example.org/download?id=42" --destination "E:\下载"
```

原生客户端默认拒绝同名文件。多个链接按顺序处理，遇到错误就停止，已成功的结果保留。详见[归档格式、校验和覆盖规则](docs/native-archive-download.md#下载并解包)。

### 本机功能测试

[远端文件查询测试](tests/native_files.py) 覆盖一万条中文记录、长路径、错误和取消。启用 `--grpc` 需要 `protoc`、Python 的 `grpcio` 和 `protobuf`。`--lifecycle` 额外验证 HTTPS 游标上限和活动停机。关闭 gRPC 构建时去掉 `--grpc` 和 `--lifecycle` 及其路径，无控制台时去掉 `--signals`。

```sh
python -B tests/native_find.py build/grpc-functional/tools/netdisk/netdisk --grpc --large --signals
python -B tests/native_files.py build/grpc-functional/tools/netdisk/netdisk --grpc --signals --lifecycle build/grpc-functional/netdisk-server-test
```

在项目构建依赖外准备支持回调 Reactor 的 asio-grpc、gRPC、Protobuf 及代码生成工具、Boost.Cobalt、Python 3 和 OpenSSL 命令行。示例使用独立的单配置构建目录。

```sh
cmake -S . -B build/grpc-functional -DCMAKE_BUILD_TYPE=Release -DNETDISK_ENABLE_GRPC=ON
cmake --build build/grpc-functional --target netdisk netdisk-server-test netdisk-grpc-capabilities-test
python -B tests/grpc_capabilities.py build/grpc-functional/netdisk-grpc-capabilities-test
python -B tests/server.py build/grpc-functional/tools/netdisk/netdisk build/grpc-functional/netdisk-grpc-capabilities-test build/grpc-functional/netdisk-server-test
```

Windows 下给可执行文件路径加上 `.exe`。两个脚本均支持 `--openssl` 指定程序路径。[文件访问测试](tests/grpc_capabilities.py) 覆盖能力字段、长路径分批、慢读、过载、取消、续传、文件变更、上传顺序、并发覆盖冲突及截止时间。[集成测试](tests/server.py) 使用临时数据库、一次性证书和 IPv4 回环端口，验证真实登录、跨协议会话、HTTPS 与 gRPC 文件属性一致性、上传授权、断连清理、端口冲突回滚和活动停机。[下载对照](tests/grpc_download.py) 逐字节比较 HTTPS 与 gRPC 的结果并核对 SHA-256，临时目录需支持稀疏文件，以检查超过 4 GiB 的偏移。可加 `--off <另一个关闭 gRPC 构建的主程序路径>` 检验关闭构建对显式启用请求的拒绝。

[原生下载测试](tests/native_download.py) 使用独立任务库和本机 TLS，检查下载、暂停、跨协议恢复、文件替换、摘要不符、发布恢复及错误的 Range 响应。关闭 gRPC 构建时去掉 `--grpc`。没有控制台时去掉 `--signals`，仍会测试强制终止进程后的恢复。

```sh
python -B tests/native_download.py build/grpc-functional/tools/netdisk/netdisk --grpc --signals
```

[批量压缩下载测试](tests/native_archive_download.py) 还需要 `bsdtar`。开启 `--grpc` 时需要 PATH 中的 `protoc` 以及 Python 的 `grpcio` 和 `protobuf`，用于构造异常响应。关闭 gRPC 构建时去掉 `--grpc`。无控制台时可去掉 `--signals`。

```sh
python -B tests/native_archive_download.py build/grpc-functional/tools/netdisk/netdisk /path/to/bsdtar --grpc --signals
```

[下载并解包测试](tests/native_archive_extract.py) 同时覆盖网盘路径、HTTP(S) 直链和网页接口。需要支持 7-Zip、CPIO、ar、XAR 和 ISO9660 写入的 `bsdtar`。可选的 Java 和 libarchive 样本见[兼容性测试](docs/native-archive-download.md#兼容性测试)。

```sh
python -B tests/native_archive_extract.py build/grpc-functional/tools/netdisk/netdisk /path/to/bsdtar --grpc --signals
```

[批量压缩上传测试](tests/native_archive_upload.py) 使用本机 TLS 验证两端回执、逐文件摘要、空目录、中断、并发竞争和停机。gRPC 测试需要 `protoc`、`grpcio` 和 `protobuf`。关闭 gRPC 时去掉 `--grpc` 和 `--lifecycle` 及其路径。无控制台时去掉 `--signals`。

```sh
cmake --build build/grpc-functional --target netdisk-preflight-test
build/grpc-functional/netdisk-preflight-test
python -B tests/archive_preflight.py build/grpc-functional/tools/netdisk/netdisk --grpc --browser
python -B tests/native_archive_upload.py build/grpc-functional/tools/netdisk/netdisk --grpc --signals --lifecycle build/grpc-functional/netdisk-server-test
python -B tests/archive_content.py build/grpc-functional/tools/netdisk/netdisk --grpc
python -B tests/archive_resume.py build/grpc-functional/tools/netdisk/netdisk --grpc --browser
python -B tests/archive_incremental.py build/grpc-functional/tools/netdisk/netdisk --grpc --browser
python -B tests/archive_delta.py build/grpc-functional/tools/netdisk/netdisk --grpc --browser
python -B tests/archive_conflicts.py build/grpc-functional/tools/netdisk/netdisk --grpc --browser
python -B tests/archive_receipts.py build/grpc-functional/tools/netdisk/netdisk --grpc --history
python -B tests/archive_receipts.py build/grpc-functional/tools/netdisk/netdisk --grpc --sqlite --history
python -B tests/archive_receipt_persistence.py build/grpc-functional/tools/netdisk/netdisk --grpc --lifecycle build/grpc-functional/netdisk-server-test
python -B tests/archive_receipt_recovery.py build/grpc-functional/tools/netdisk/netdisk --grpc --browser --deadline
```

持久化测试可附加 `--previous <P21 可执行文件>` 检查普通续传库升级和回退。独立故障版的构建与恢复验证见[归档回执故障测试](docs/native-archive-upload.md#故障测试)。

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
