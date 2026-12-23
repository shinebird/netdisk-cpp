# 归档传输预检

在执行前核对选择范围、归档布局、压缩配置、链接关系和可见的目标冲突。网页单击「归档预检」，命令行在同一条归档命令上加 `--preflight`。预检结束后，由用户决定是否正式传输。普通文件上传、下载和续传命令不接受该开关。

## 使用方法

```powershell
netdisk upload --server https://localhost:8443 --username user --archive --preflight --method tar --preserve-links --source "D:\LLVM\bin" --destination "E:\incoming"
netdisk download --server https://localhost:8443 --username user --protocol grpc --grpc-port 8444 --archive --extract --preflight --relative-to "E:\incoming" --source "E:\incoming\bin" --destination "D:\restore"
netdisk task upload --server https://a:8443 --username user --peer https://b:8443 --peer-username user --https-mode verified --directory "E:\incoming" --source "D:\LLVM\bin" --method tar --preserve-links --preflight
netdisk task extract --server https://a:8443 --username user --peer https://b:8443 --peer-username user --peer-protocol grpc --peer-grpc-port 8444 --directory "D:\restore" --source "E:\incoming\bin" --preflight
```

正常登录和 TLS 验证仍然生效。命令行的 `--protocol` 选择控制端连接，`--peer-protocol` 选择网盘之间的连接。服务器间推送和拉取复用既有的登录参数。预检不支持 `--wait`。预检后去掉 `--preflight` 才会执行正式命令。路径、选择、覆盖或链接策略变化后，请重新检查。

| 入口 | 源端检查 | 目标端检查 |
| --- | --- | --- |
| 文件页打包下载 | 网盘扫描，只回传进度与汇总 | 浏览器的保存位置未知 |
| 原生上传 | 本机扫描 | 网盘检查解包位置 |
| 原生下载保存 | 网盘扫描 | 本机检查归档文件名，压缩后大小未知 |
| 原生下载解包 | 网盘扫描 | 本机按清单检查 |
| 网页或原生服务器间推送、拉取 | 持有源文件的服务器扫描 | 解包方按清单检查 |
| 显式 Java 兼容或经代理推送 | 执行端扫描 | 不向目标发送预检请求 |
| 任意直链、服务器本地归档解包 | 不获取 URL，不读取归档 | 仅检查目标目录 |

旧网盘没有此能力时，网页保留原有传输操作。显式预检不会自动改为创建任务、申请下载票据或发送归档。对端未实现接口可返回 `INCOMPLETE`。认证失败、网络失败、无效响应等可能直接返回命令错误。

## 如何判断结果

命令行标准输出为 JSON。协议和文件系统错误可能在获得报告前终止请求。收到报告时优先级如下。

| status | 退出码 | 含义 |
| --- | --- | --- |
| `BLOCKED` | 1 | 存在确定的问题，例如目标文件未确认覆盖或链接目标未选中 |
| `INCOMPLETE` | 2 | 检查范围受限，例如旧接收端、未知归档内容或达到预算 |
| `WARNING` | 0 | 已完成请求范围，有需要用户核对的事项 |
| `READY` | 0 | 已完成请求范围且没有问题 |

必须同时查看 `sourceChecked`、`destinationChecked`、`capabilitiesChecked` 和 `spaceChecked`。文件页只请求源端预检，即使结果为 `READY`，也没有检查浏览器保存目录。目标检查不进行试写或试建链接，通常会有 `WRITE_ACCESS_UNVERIFIED`，保留链接解包还会有 `LINK_CREATION_UNVERIFIED`。`--confirmed` 将已存在的普通文件列为提醒，类型冲突仍会阻止发布。预检不会实际覆盖文件。

HTTP JSON 及原生命令行使用十进制字符串表示计数和字节数。`files` 是普通数据成员数，另列 `directories`、`hardLinks`、`symbolicLinks` 及 `skipped`。`scanned` 表示枚举计数。链接模式先建立完整的链接关系，建立失败时可能没有逐项计数。

- `logicalBytes` 按普通文件名及硬链接名累计，不展开软链接。
- `payloadBytes` 是归档写入前的文件正文字节，不含归档头、填充、压缩或 TLS。`savedBytes` 是保留硬链接减少的正文量。
- `potentialSavedBytes` 是按同一文件身份估算的硬链接总节省量，包含已节省部分。`potentialKnown` 为假时该值不完整。不同身份的相同内容不会去重。
- `fallbackBytes` 是所有链接都需要复制时的额外正文上界。`availableBytes` 来自当前可访问的目标目录或最近已存在的父目录。空间比较只提供提醒，不包含文件系统开销，也不预留磁盘空间。
- `errors` 和 `warnings` 统计检查期间发现的问题。`issues` 最多 100 项，按严重性、稳定代码和归档内相对名称给出。过长名称会省略，明细省略会设置 `truncated`。`LINK_TARGET_NOT_SELECTED` 表示目标没有作为本次归档内的文件出现，`LINK_CYCLE` 表示循环，`DESTINATION_EXISTS` 表示目标已存在。

例如普通文件 A 为 10 MiB，B 是 A 的硬链接，C 是指向 A 的相对软链接。启用链接保留后，逻辑大小为 20 MiB，打包前数据为 10 MiB，硬链接节省 10 MiB。若两种链接均须复制，最多再写入 20 MiB。实际节省请核对[归档回执](archive-links.md)。

## 接口与边界

已登录普通用户与管理员可请求。能力 `archivePreflight` 或 `archive_preflight` 的版本为 1。HTTP 均使用 POST 和 JSON 请求，gRPC 见 [transfer.proto](../proto/netdisk/transfer/v1/transfer.proto)。

| HTTPS | gRPC | 说明 |
| --- | --- | --- |
| `/service/file/archive/preflight/source` | `PreflightArchiveSource` | `selection` 复用归档下载参数，`includeManifest` 默认关闭。按 NDJSON 或服务端流返回进度，最后一条为 `summary` |
| `/service/file/archive/preflight/destination` | `PreflightArchiveDestination` | 独立检查一批相对名称，含 `directory`、`method`、`codec`、可选 `level`、`links`（off/error/copy）、`confirmed`、`entries`。空批检查根目录和能力 |
| `/service/transfer/preflight/upload` | `PreflightBatchUpload` | 复用后台上传参数，省略任务 ID |
| `/service/transfer/preflight/extract` | `PreflightDownloadAndExtract` | 复用后台拉取或解包参数，省略任务 ID |

源端示例请求如下。

```json
{"selection":{"paths":["D:\\LLVM\\bin"],"method":"tar","preserveLinks":true},"includeManifest":false}
```

仅需检查解包目标时才传输清单。清单项为相对名称 `name`、类型 `kind`、字节数 `size` 和相对链接目标 `target`。消费者每次处理一批，等待目标检查后再继续取数。没有完成汇总或流异常结束均不能作为成功。目标端不执行链接操作。使用临时会话时，可在同一网盘和账号下经另一协议查询或取消。无法从部分清单恢复扫描。

每次至多选择 10,000 项，最多枚举 1,000,000 项。清单每批上限 256 项、256 KiB，HTTP 请求上限 1 MiB。每个服务实例同时最多有 4 个源扫描或服务器间检查，每个账号 1 个，另有 8 个目标检查名额。文件操作交给有界工作池，等待网络时不占文件工作许可。保留链接需要沿用完整的有界链接索引，生成首批前可能需要遍历整个选择范围。

预检只查元数据并尝试打开普通文件，不读文件正文，不计算内容摘要，不执行压缩或解包，不创建目标目录、暂存文件、归档票据、任务历史或上传回执。登录和常规服务运行仍可能访问账户库。取消或断开可停止等待，已经开始的文件操作可能继续到下一次取消检查。正式传输按当时的权限、文件身份、链接关系和目标状态重新检查。磁盘余量变化、链接创建权限、文件中途变化和内容损坏均可能导致正式传输失败。

## 查看进度和取消

网页选择「归档预检」后显示当前阶段、已枚举、已扫描和目标已核对的条目数。枚举包含建立链接索引时发现的项目。扫描按源端逐项检查计数。核对数来自消费清单的目标端。三个数字可能不同，无需相加。检查结果以原请求最后的完整报告为准。扫描前无法得知整棵目录树的项目总数，界面只显示经过时间和平均处理速度，不估算剩余时间。

选择「取消预检」后，网页会停止读取原响应，另发取消请求并核对终态。即使还在等待预约响应，网页拿到 ID 后也只会取消这一次预约。更改选择或传输设置会清空旧结果，尽力取消上一次检查。网络断开、令牌过期、远端无法确认或对端只支持旧接口时，请留意页面提示。重新预检前可能需要等待原操作退出。断开 WSS 不会取消预检。

原生 `--preflight` 的最终报告和退出码保持不变。进度行写入标准错误，`type` 为 `preflight`，附有 `elapsedMs`，可计算时还会提供 `entriesPerSecond`。按 Ctrl+C 退出码为 130。原生上传在本机枚举源文件，只向目标发送受限的清单批次。本机进度没有远端会话 ID。服务器间拉取由发起端转发源端进度，在取消时使用独立的短控制请求联系对端。目标批次中断、旧端不支持确认或收不到终态时，`remoteUnconfirmed` 为真表示无法确认远端已经停止。

### 临时会话协议

新增能力 `archivePreflight.sessionVersion = 1`、`progressWebSocket` 与 `cancellation`。gRPC 字段为 `session_version`、`progress_web_socket` 和 `cancellation`。原预检接口版本仍为 1。旧客户端可直接发送原请求。新网页遇到仅支持原预检的网盘会保留原有的流式计数或等待最终结果。新原生端在旧服务未实现预约接口时回退，已启动的预检不会自动重发。

| HTTPS POST | gRPC | 操作 |
| --- | --- | --- |
| `/service/file/archive/preflight/open` | `OpenArchivePreflight` | `{"kind":"source"}` 预约一次操作 |
| `/service/file/archive/preflight/status` | `GetArchivePreflightStatus` | `{"preflightId":"…"}` 获取最新快照 |
| `/service/file/archive/preflight/cancel` | `CancelArchivePreflight` | 同一 ID 可重复取消，终态保持不变 |

1. 用 `source`、`destination`、`upload` 或 `extract` 预约源扫描、单批目标检查、服务器间推送或拉取检查。预约只接收操作种类。HTTP ID 为 32 位小写十六进制，gRPC 引用和快照的 `preflight_id` 为 16 字节。
2. 在对应的原预检请求中加入 `Netdisk-Preflight-Id` 头或 gRPC `netdisk-preflight-id` 元数据，两者都使用十六进制文本。ID 只能由同一账号在同一实例上绑定一次。所有接口仍需正常鉴权。格式错误、找不到或不属于当前账号、种类不匹配或已被使用分别返回 HTTP 400、404、409，对应 gRPC INVALID_ARGUMENT、NOT_FOUND、FAILED_PRECONDITION。名额耗尽返回 HTTP 503 或 gRPC RESOURCE_EXHAUSTED。
3. 需要通知时，使用现有任务列表 WSS `/webSocket/transferTasks/websocket`，第一条消息为 `{"action":"subscribePreflight","version":1,"preflightId":"…"}`。浏览器沿用票据认证并加上 `username`。每个连接只订阅一次。首帧为当前快照，后续每约 500 ms 检查变化，空闲约 10 秒发心跳。单账号最多 4 个预检订阅，实例上限 64 个。重连只取最新状态。WSS 不可用时可低频查询状态。网盘间仅给出 gRPC 端口时直接查询 gRPC 状态。
4. `type=preflight` 的通知和状态响应具有相同的进度字段。按 ID 和递增的 `sequence` 忽略旧帧，允许中间序号跳过。`phase` 依次可能出现 `preparing`、`indexing_links`、`resolving_links`、`enumerating`、`checking_destination`、`finalizing`，源扫描与目标检查可能交替。`enumerated`、`scanned`、`checked`、文件与链接计数、字节数和问题数使用十进制字符串，gRPC 为 uint64。快照不包含路径、登录凭据、清单或具体问题。
5. `RESERVED` 在 30 秒内可启动，每账号最多 2 个，实例最多 64 个，不占扫描名额。启动后为 `RUNNING`，不设扫描总时限。取消中的 `CANCELLING` 仍可能等待正在执行的文件系统调用。收到 `CANCELLED`、`FAILED` 或 `COMPLETED` 时，该实例的预检名额已释放。正常检查发现冲突也会进入 `COMPLETED`，业务结论仍为 `BLOCKED`。终态快照保留约 30 秒，按访问清理，超过 256 条优先淘汰最早结束的记录。服务重启后失效。

预检没有独立的后台执行任务，状态查询不能取回最终报告。即使快照显示 `COMPLETED`，原响应中途丢失时也应重新预检。预检 ID 不可用于开始、恢复或停止正式传输。

## 验证

使用独立临时账户、测试证书和本机回环。测试目录所在卷需要支持硬链接和文件软链接。

```powershell
python -B tests/archive_preflight.py build/p36/ON/tools/netdisk/netdisk.exe --grpc --browser
python -B tests/archive_preflight.py build/p36/OFF/tools/netdisk/netdisk.exe --browser
python -B tests/preflight_sessions.py build/p36/ON/tools/netdisk/netdisk.exe --grpc --signals --expiry --lifecycle build/p36/ON/netdisk-server-test.exe --p35 build/p35/ON/tools/netdisk/netdisk.exe
python -B tests/preflight_sessions.py build/p36/OFF/tools/netdisk/netdisk.exe --signals
python -B tests/preflight_sessions.py build/p36/ON/tools/netdisk/netdisk.exe --grpc --large --signals
```

可附加 `--previous <旧版程序>` 验证旧端不会意外启动传输。指定 `--llvm-bin <目录>` 可用指向 `clang.exe` 的四个相对软链接核对数据量与复制上界，测试只检查该目录的元数据。测试中的实际上传和解包使用临时目录内自行生成的样本。
