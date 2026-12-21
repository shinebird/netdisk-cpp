# 服务器后台传输任务

## 在网页上使用

1. 在「批量上传」输入目标服务器、目标账号、源路径和保存路径，或在「下载并解压」输入 HTTP(S) 直链或本地归档路径及保存路径。源文件必须能由执行任务的服务器读取。上传目录时由服务器负责遍历、压缩和发送。
2. 等网页显示「服务器已受理」后即可关闭页面。受理只代表任务已登记。首页或工作区的「后台任务」可以查看排队、运行和结束状态。上传及解包页也显示最近五条同类任务。
3. 可以按类型、状态筛选，展开「任务详情」查看完整编号、时间和处理量。点击「查看实时进度」可切换当前关注的任务。WebSocket 暂不可用时网页会定期查询 HTTPS 列表。
4. 需要中止时点击「停止传输」并确认，等待最终状态。停止不会回滚已写入的文件。下载中断、解包失败或上传失败后，先检查目标目录中的完整及部分文件，再决定是否重新发起。

**只有同一账号可管理任务。** 普通用户和管理员均遵循此规则。[退出登录](session-management.md)会关闭关联进度连接，已受理的任务继续执行。在其他标签页或设备上登录同一账号即可重新查看。目标服务器仍然独立校验它收到的请求。

**恢复范围限于当前 Server 实例。** 每项任务都在内存中运行。服务端关闭时停止受理并请求取消后台任务，重启后不保留任务。结束记录最多保留 24 小时，每用户最多 100 条、每实例最多 1,000 条，超限先淘汰最早结束的记录。运行和等待中的任务不占历史配额。历史记录只保留任务编号、类型、状态、时间、进度及错误码，进度可能包含归档内文件名。原始下载 URL、目标登录令牌和代理凭据不会放入历史记录或进度消息。

普通文件续传、浏览器保存文件、原生客户端本地任务和批量下载链接仍按各自的接口管理。后台归档任务不支持暂停后按归档字节偏移续传。

## 双协议控制接口

使用 [HTTPS 登录](../README.md#登录与-grpc-文件访问)后的 `username` 和 `Token` 请求头，或 gRPC TLS 通道的 `authorization` 元数据 `Bearer <Token>`。HTTPS 使用 POST 和 JSON 正文。接口定义见 [transfer.proto](../proto/netdisk/transfer/v1/transfer.proto)。

| 操作 | HTTPS | gRPC |
| --- | --- | --- |
| 下载并解包 | `/service/transfer/extract` | `StartDownloadAndExtract` |
| 批量压缩上传 | `/service/transfer/upload` | `StartBatchUpload` |
| 列出本账号的任务 | `/service/transfer/list` | `ListTransferTasks` |
| 读取快照 | `/service/transfer/status` | `GetTransferTask` |
| 请求停止 | `/service/transfer/stop` | `StopTransferTask` |

- 通过能力查询检查 `transferTasks`、`backgroundExtraction`、`backgroundBatchUpload`。gRPC 分别对应 `transfer_tasks`、`background_extraction`、`background_batch_upload`。关闭 gRPC 时 HTTPS 仍可用。
- 每次新建任务由调用方生成随机 16 字节编号。HTTPS 传 32 位小写十六进制 `taskId`，gRPC 传 16 字节原值 `task_id`。两种协议可交叉使用。启动请求上限为 1 MiB。
- 启动成功返回 HTTP 202 或 gRPC OK 和排队快照。同一账号的任务记录还在时，重复启动相同编号返回 HTTP 409 或 `ALREADY_EXISTS`。请求超时或未收到受理回执时先按原编号查询，不要用新编号或旧接口自动重试。记录过期、被淘汰或服务器重启后，任务编号不再提供去重保证。
- 列表请求使用空对象 `{}`，返回 `tasks` 数组，按受理顺序由新到旧排列。查询和停止请求只传 `taskId`，例如 `{"taskId":"841b615ce37b4c4886d2f3e69a468008"}`。停止已结束的任务返回原结果。
- 默认每个方向最多两个执行、四个额外等待。旧同步请求也会使用相同的工作池。若工作池在任务登记后已满，任务可转为 `FAILED` 并报告 `BUSY`。

### 下载并解包

```json
{
  "taskId": "841b615ce37b4c4886d2f3e69a468008",
  "source": "https://example.com/archive.tar.zst",
  "destination": "D:\\Downloads\\Archive"
}
```

`source` 也可填写服务器上的归档绝对路径。`destination` 是执行解包的服务器上的绝对目录。沿用[归档自动识别](native-archive-download.md)和现有网页解包行为。

### 批量上传

```json
{
  "taskId": "335e0632c8554696b5b52235f61891b4",
  "host": "peer.example.com:8443",
  "username": "peer-user",
  "token": "<目标服务器登录令牌>",
  "paths": ["D:\\Source\\照片", "D:\\Source\\清单.txt"],
  "destination": "E:\\Imports",
  "method": "tar",
  "codec": "",
  "level": 0
}
```

请求头验证发起任务的账号，正文的 `username` 和 `token` 用于目标服务器。`host` 只填主机及可选端口，`paths` 使用源服务器上的绝对路径，`destination` 是目标服务器的保存目录。按双方支持的压缩格式选择 `method`、`codec` 和 `level`。请勿将令牌写入命令行、URL 或日志。

两个启动接口可选用 `proxy` 对象，如 `{"type":"http","host":"127.0.0.1","port":8080}`。类型为 `socks5` 时还可同时提供代理 `username` 和 `password`。直连时省略整个对象。

gRPC 和 HTTPS 均可控制任务。批量上传的服务器间数据连接仍使用兼容原 Java 版的 HTTPS 归档接口。目标端进度回执可能缺失，不代表上传完成。最终结果取决于正文发送和目标响应。

## 状态与进度

| 状态 | 含义 |
| --- | --- |
| `QUEUED` | 等待工作许可 |
| `RUNNING` | 已获许可，正在处理文件或传输 |
| `STOPPING` | 已请求停止，等待执行方收尾 |
| `SUCCEEDED` | 工作已完成 |
| `FAILED` | 执行失败，请检查错误码及目标内容 |
| `STOPPED` | 已停止，可能保留部分结果 |
| `UNCERTAIN` | 已尝试发送上传终止块但未取得可靠的最终回执，请核对目标内容 |

停止与完成可能同时发生。若操作已经成功完成，仍以实际完成结果为准。错误码包括 `UPLOAD_FAILED`、`PEER_REJECTED`、`EXTRACTION_FAILED`、`RECEIPT_UNKNOWN`、`BUSY` 和 `INTERNAL`。

快照包含 `taskId`、`kind`、`state`、`createdAtMs`、可选的 `startedAtMs`、`finishedAtMs`、`errorCode` 和 `progress`。时间为 Unix 毫秒。HTTPS 字节数用十进制字符串表示，gRPC 用 uint64。

| 进度字段 | 批量上传 | 下载并解包 |
| --- | --- | --- |
| `transferredBytes` | 已发送的归档正文 | 已接收的归档正文，本地解包时为零 |
| `processedBytes` | 已读取的原始文件数据 | 已写入的解包数据 |
| `processedFiles` | 已处理的普通文件数 | 已完成解包的普通文件数 |
| `currentFile`、`currentFileBytes` | 当前或最近处理的文件及字节数 | 同左 |
| `currentFileSize`、`totalFiles` | 已知时返回 | 已知时返回 |
| `receivedFiles` | 对端报告的接收进度，有回执时返回 | 省略 |

网络速度由相邻快照的传输字节增量和经过时间估算。进度条表示当前文件，大小未知时不估计完成百分比。

使用原有的 `/webSocket/downloadAndExtract` 或 `/webSocket/batchUploadFiles` SockJS 通道。浏览器先用 `POST /service/websocket/ticket` 获取票据，连接后发送只含 `taskId` 的 JSON 指令。每个连接可独立关注一项任务。重连后需重新关联。不存在、类型不符或不属于当前账号的任务均返回 `NOT_FOUND`。原生 WebSocket 也可在相应路径后追加 `/websocket`。

| 控制请求异常 | HTTPS | gRPC |
| --- | --- | --- |
| 参数不合法 | 400 | `INVALID_ARGUMENT` |
| 登录失效 | 401 | `UNAUTHENTICATED` |
| 任务不存在或无权访问 | 404 | `NOT_FOUND` |
| 编号重复 | 409 | `ALREADY_EXISTS` |
| 队列已满 | 429 | `RESOURCE_EXHAUSTED` |
| 正在停机 | 503 | `UNAVAILABLE` |

旧网页仍可使用 `/service/util/downloadAndExtract`、`/service/util/batchUploadFiles`、`/service/util/stopTransfer` 以及原数字会话编号。旧同步传输不登记为新后台任务。连接未声明后台能力的服务时，网页沿用同步控制流程。

## 本机验证

按 [本机功能测试](../README.md#本机功能测试)构建主程序与生命周期测试程序。Windows 下为可执行文件加上 `.exe`。测试只使用回环监听、临时数据库、归档和 TLS 证书。

```sh
python -B tests/transfer_tasks.py build/grpc-functional/tools/netdisk/netdisk --grpc --browser --history --lifecycle build/grpc-functional/netdisk-server-test
```

关闭 gRPC 时去掉 `--grpc`。浏览器测试需要前端测试依赖和 Edge。`--global-history` 可额外验证 11 个账号合计最多 1,000 条历史记录。`--short-history` 仅用于将历史保留期改成 3 秒的隔离测试程序。新接口测试见 [transfer_tasks.py](../tests/transfer_tasks.py)，网页恢复测试见 [transfer-tasks.mjs](../frontend/tests/transfer-tasks.mjs)。
