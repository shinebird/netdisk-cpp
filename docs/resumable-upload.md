# 普通文件断点续传与幂等回执

原生命令可使用 `--jobs` 和 `--limit-rate`。网页普通上传可在 1～4 个并行文件之间调整。速率与并发不会改变检查点和摘要规则。详见[传输限速与并发控制](transfer-limits.md)。

## 启用和发现

服务端默认关闭续传。仅启用 HTTPS 时使用 `--resumable-upload http`。要通过 gRPC 续传，配置 `--grpc-port`、TLS 证书和私钥，并指定 `--resumable-upload grpc` 或 `--resumable-upload both`。启动示例见 [README](../README.md)。每个协议沿用已有登录鉴权，普通用户和管理员只能操作自己名下的会话。切换协议、换连接或重新登录都不改变归属。

客户端先检查 HTTPS `GET /service/capabilities` 的 `resumableUpload` 或 gRPC `GetCapabilities` 的 `resumable_upload`。字段缺失表示不可用。仅 `crossProtocol` 为真时可在该实例的两个监听间接力。gRPC 普通上传 `UploadFile` 默认可用，即使未启用续传，`upload_file` 仍为真。

## 浏览器上传

在「文件管理」进入目标目录，点击「上传文件」选择一个或多个普通文件。每个文件有独立的目标、随机请求 ID 和回执。任务按顺序执行，暂停一项后可继续处理下一项。目标目录以选择时为准。目标重名时逐个询问，拒绝即跳过。文件夹只在「批量上传」中处理，网页发起任务并显示进度，由 exe 读取、压缩和传输。

- 服务端设置为 `--resumable-upload http` 或 `both` 时，网页根据能力响应启用续传。字段缺失或旧服务端返回 404 时，新文件走原普通上传。能力查询失败会提示刷新。已开始续传的任务不会自动改用普通上传。
- 「已发送」包括浏览器刚发出的数据。「已确认」只计算通过服务端校验的检查点。暂停不会主动放弃会话。继续前先查服务端进度，可能需要重发尚未确认的一段。取消需确认，已经发布的文件会保留。刷新前尚未开始的排队文件需要重新添加。
- 同一页面可以直接继续。刷新、重新登录或换客户端后，先使用同一账号登录，选择原文件。浏览器核对名称、长度并提示修改时间变化，然后在本地重算已确认前缀，匹配后才发送剩余字节。文件名和时间不能证明内容相同，前缀校验也无法识别尚未上传的尾部是否变化。请保留原文件。启用 `both` 时也能接续同一实例的 gRPC 会话。
- 浏览器使用同源 IndexedDB，按用户名保存任务标识、文件元数据、目标目录、确认进度和摘要，不保存文件内容、令牌或可执行的哈希内部状态。已结束记录在回执核验或取消后移除。登录和传输需要可用的浏览器存储。支持 Web Locks 时，同源同账号的多个标签页同时只有一个执行上传。其他客户端之间仍由服务端协调写入。
- 网络中断时自动重试最多三次。创建请求使用原始参数和请求 ID，写入或提交丢失响应先查状态。服务器已发布时核对回执中的 ID、字节数和完整 SHA-256。发布状态存疑时先核对目标文件，避免直接覆盖。

### 增量 SHA-256

网页按需载入同源 Worker。正常上传时一次只处理一个文件的一段，按服务端 `checkpointBytes` 读取，当前上限为 8 MiB。Worker 用 `@noble/hashes` 的 SHA-256 保存已确认前缀的增量状态。每段在副本上继续计算，服务端的结束偏移和前缀摘要同时匹配后才采用副本。分段原始缓冲区通过可转移对象交给主线程发送。网络重试可复用待确认分段，切换文件或中断计算后按需重建状态。

第一段的摘要与前缀相同。后续段用 Web Crypto 单独计算分段 SHA-256，同时继续计算前缀。缺少 Web Crypto 时使用同一个 JavaScript 库。空文件直接提交空串的 SHA-256。提交前先持久化本地完整摘要，便于刷新后接着核实回执。生产页面不依赖外部 CDN 或 WASM。

## 原生客户端

使用 `cmake --build build/grpc-functional --target netdisk` 生成 `tools/netdisk/netdisk`，Windows 下加 `.exe`。`netdisk serve --help` 和 `netdisk upload --help` 分别显示服务端和上传参数。原有以服务端选项开头的命令继续有效。上传或离线查看任务时不会初始化服务端数据库和监听器。关闭 gRPC 构建仍可使用 HTTPS。该工具只接受普通文件。上传目录或归档请使用原有批量上传功能。

构建和安装只生成一个程序。旧脚本如需继续使用 `netdisk-upload upload` 或 `netdisk-upload resume` 等命令，可在同目录手动为这个程序创建名为 `netdisk-upload` 的硬链接，Windows 下保留 `.exe`。程序按启动文件名识别旧语法。升级时请确认链接仍指向新版本。

原生命令行需要复用同名旧文件中的数据时，见[普通文件块级差异传输](file-delta.md)。

### 新建任务

```powershell
$server = "https://localhost:8443"
netdisk upload --server $server --username user --source "D:\照片\一.jpg" --source "D:\照片\二.jpg" --destination "E:\来件"
netdisk upload --server $server --username user --protocol grpc --grpc-port 8444 --source "D:\视频.mp4" --destination "E:\来件" --resume-mode required
```

- `--server` 是登录用的 HTTPS 源地址，不带账号、查询或路径。`--protocol http`（默认）全程使用 HTTPS。`--protocol grpc` 通过同一主机上的 `--grpc-port` 调用 gRPC。两者均验证服务端证书和主机名。自签名证书和私有 CA 可使用 [`--tls-ca-file`](local-tls.md) 同时配置两种连接。省略时仍可在启动前将 `SSL_CERT_FILE` 和 `GRPC_DEFAULT_SSL_ROOTS_FILE_PATH` 分别指向 HTTPS 和 gRPC 信任的 PEM 根证书文件。
- 使用交互式无回显密码提示。自动化时用 `--password-stdin` 从标准输入读取一行。不要将密码写进命令行或任务文件。每次启动重新登录，单次执行中的多个文件复用登录结果。gRPC 还会复用同一登录会话的通道，每次 RPC 独立鉴权。HTTPS 在单文件内复用连接。
- 网页和原生客户端对普通上传以及续传的每段正文均不设固定传输总时限。原生客户端的登录、查询、开始、提交和放弃等控制请求仍有超时。对端长期无响应时，可主动取消。
- 登录令牌有效期为两小时，已通过鉴权的请求可在令牌到期后传完。续传的下一段、查询或提交是新请求，仍需有效令牌。登录过期后，网页使用原账号重新登录再继续，原生客户端重新调用 `resume`。
- `--source` 是本地文件，`--destination` 是服务端的绝对目录。文件按参数顺序处理，任一失败即停止，尚未开始的文件需另行提交。`--confirmed` 允许替换同名目标，作用于该命令的所有文件。恢复时沿用创建时的覆盖决定。
- `--resume-mode auto`（默认）在选定协议支持时使用 `STREAMING`。仅在能力明确缺失或旧版 HTTPS 能力接口返回 404 时，新文件自动走普通上传。`required` 要求支持续传，`off` 强制普通上传。登录、网络、摘要或回执错误不会让续传任务自动改走普通上传。
- 标准输出每个成功结果一行 JSON。续传提交返回 `COMMITTED`、`uploadId`、`sha256` 和 `committedAtMs`。普通上传返回 `UPLOADED`，无可重放的回执。标准错误包含登录提示、错误和进度，`sent` 表示发送进度，`confirmed` 表示已校验的检查点。进程成功退出码为 0，失败为 1，收到中断信号并完成收尾为 130。

### 继续、查询和取消

```powershell
netdisk upload list
$task = "替换为本地任务的 task"
netdisk upload status --task $task
netdisk upload resume --task $task --protocol grpc --grpc-port 8444
# 如决定放弃仍未发布的任务，改用以下命令
netdisk upload abort --task $task
```

`list` 离线列出本机任务，无需登录。`status` 查询服务端状态，不会发布文件。`resume` 使用任务内的服务器、账号、路径和协议，可用 `--protocol http` 或 `--protocol grpc --grpc-port 8444` 切换到同一服务实例的另一协议。跨协议需服务端启用 `both`。按 Ctrl+C 请求停止，保留最后确认的检查点。`abort` 会放弃尚未发布的服务端会话，不能撤回已发布的文件。

从浏览器或另一台机器接手时，同一用户也能用远端 `uploadId`。文件名和长度必须一致。请使用原始文件，前缀校验不能识别从未发送过的尾部变化。

```powershell
$id = "替换为服务端的 uploadId"
netdisk upload status --server $server --username user --upload-id $id
netdisk upload resume --server $server --username user --upload-id $id --source "D:\视频.mp4"
```

Windows 默认任务目录为 `%LOCALAPPDATA%\Netdisk\uploads`，其他平台为 `$XDG_STATE_HOME/netdisk/uploads` 或 `$HOME/.local/state/netdisk/uploads`。可用 `--state-dir` 指定私有目录，后续各命令使用同一目录。任务文件包含服务器、账号、原文件路径与标识、目标、请求 ID、已有上传 ID 和提交前的完整摘要。文件不包含密码、令牌、正文或可直接恢复的哈希内部状态。只从受信任的本机目录加载，避免多个进程同时操作同一任务。

- 本地任务使用同一 ID 的最多三份完整 JSON 快照。创建前写 `<task>.json`，获取上传 ID 后写 `<task>.active.json`，提交前写 `<task>.ready.json`。每份都经临时文件同步后原子发布。优先读 ready，其次 active，最后为原文件，兼容 P5.8 的单文件记录。同一 ID 只列一次。最新快照损坏时拒绝读取，避免使用过期状态。确认提交或取消后按从旧到新的顺序清理。不要用旧客户端接管新任务。
- 发送创建请求前先原子保存任务。创建回包丢失时 `status` 返回 `BEGIN_PENDING`，`resume` 重放同一请求 ID。已提交但回执丢失时，恢复先查询服务端，用保存的完整摘要核对回执，无需再发正文。普通上传在回包不明时需先核对目标。
- 恢复以服务端偏移为准。本机任务会核对文件标识、长度和修改时间。客户端顺序重读已确认前缀并验证 SHA-256，随后只发送剩余部分。遇到可重试的传输错误，最多按 0.5、1、2 秒退避重试三次，已有上传 ID 时先重新查询进度。若仍失败，保留任务供后续处理。
- C++ 调用方可链接 `Netdisk::Client`，使用 [UploadClient](../include/netdisk-cpp/client/UploadClient.hpp) 的 `login` 与 `execute`。在同一 strand 上依次等待各操作完成，同一实例不接受重叠调用。遵循 K2 架构，Cobalt 协程运行在 Asio strand 上，gRPC 使用 asio-grpc 客户端 Reactor，每个 RPC 绑定独立 strand。网络调度共用一个 `asio::io_context`，无需应用侧驱动 `GrpcContext`。文件读取、任务保存及大块 SHA-256 交给现有工作池，`--work-mode` 支持 `auto`（默认）、`dedicated`、`compact` 和 `shared`。
- 每次最多保留一个待确认段，当前上限 8 MiB。使用 OpenSSL 增量 SHA-256 的副本计算候选前缀，检查点的结束偏移和摘要均匹配后才采纳。HTTPS 以最多 1 MiB 的正文块写入，gRPC 消息最多携带 256 KiB 文件数据，等写完成再复用缓冲。每段的 gRPC 流在半关闭并收到最终状态后确认。

## 调用顺序

HTTPS 路径均以 `/service/file/uploads/` 开头，使用 POST。沿用 `username` 与 `Token` 请求头。除正文写入外，传入 UTF-8 JSON 对象，控制正文上限 64 KiB。ID 和 SHA-256 各用 32 和 64 个十六进制字符，大小和偏移用十进制字符串。gRPC 使用 [transfer.proto](../proto/netdisk/transfer/v1/transfer.proto)，ID 和摘要分别为 16、32 字节原始值，大小和偏移为 uint64。

| HTTPS 后缀 | gRPC | 用途 |
|---|---|---|
| `begin` | `BeginUpload` | 指定用户生成的 requestId、绝对目录 directory、单个文件名 fileName 和总字节数 fileSize。gRPC 文件属性放在 file 子消息中 |
| `status` | `GetUploadStatus` | 以 uploadId 查询已确认的 committedOffset、prefixSha256、状态、到期时间和已有回执 |
| `list` | `ListUploads` | 可选 state、afterId 和 limit。默认 32 条，最多 128 条，按创建时间和 ID 倒序，下一页使用 nextId |
| `write` | `WriteUpload` | 从已确认偏移顺序追加数据和分段摘要。最长一段 8 MiB |
| `commit` | `CommitUpload` | 提交 uploadId 和完整文件的 sha256，成功返回原始回执 |
| `abort` | `AbortUpload` | 以 uploadId 放弃未发布会话。先关闭仍在写入的连接，再重试取消 |

以 HTTPS 创建一个 377 字节文件为例。

```json
{"requestId":"be8ff0ac63c245fa80a209cb4cca4914","directory":"D:/incoming","fileName":"示例.bin","fileSize":"377"}
```

1. 每个新任务生成独立的随机 requestId。重试创建时原样发送，参数不同会冲突。保存返回的 uploadId。默认 `confirmed=false`，重名时拒绝创建。只有明确允许替换时才设为 true。若当时的目标发生变化，提交会失败。
2. 默认 `digestMode=STREAMING`，创建时省略 sha256。发送中增量计算整文件摘要。若已持有整文件 SHA-256，可用 `PRECOMPUTED` 并在创建时传入，提交时可以省略。分段摘要不能拼成整文件摘要。
3. HTTPS 每次写入一段二进制正文。使用 `Upload-Id`、`Upload-Offset`、`Upload-Part-SHA256` 请求头。发送 Content-Length 或使用分块编码并附加 `Upload-Part-Length`。可使用 `Expect: 100-continue`。超时后先查询进度。
4. gRPC 首条发送带 upload_id 和显式 offset 的 header。每个非空 chunk 给出连续的绝对偏移和至多 256 KiB 的数据。每段结束发送 part_digest，包含该段起点、长度和 SHA-256。可在同一条流中继续下一段，最后半关闭。只保留校验成功的完整分段。
5. 恢复前核对本地文件长度和已确认前缀摘要。客户端可以保留增量哈希状态，若丢失则从头重算本地已确认前缀。续传从 committedOffset 开始，不跳过未确认的尾部。`READY` 表示数据齐全，空文件直接进入该状态。
6. 显式提交。回执含 uploadId、bytesWritten、sha256 和 committedAtMs。回执丢失时用同一 uploadId 和摘要重试，或查询已提交状态。服务端返回历史回执，不再次发布。回执仅代表当时的成功，不保证目标内容此后没有变化。

## 文件与恢复边界

- `--archive-receipts sqlite` 允许[归档上传回执](native-archive-upload.md#接收端持久化)与普通续传共用数据库，两者开关、表和恢复规则独立。只启用归档回执时不会开放普通文件续传接口。两者均关闭持久化时无需创建 `uploads.db`。
- 服务端在可执行文件同目录打开 `uploads.db`。启动工作目录不影响位置。SQLite 可能产生事务日志。每份库仅由一个实例持有，绑定用户库的实际路径和文件标识。目录不可写、用户库被替换或状态版本不兼容时应检查启动错误。部署时保留数据库和相应临时文件，并限制服务账号的目录权限。
- 正文只写入目标目录中的 `.netdisk-upload-<id>.part`。每段先校验、同步文件，再以 SQLite 事务推进偏移。单个会话同时只有一个写入者。掉线后下次写入丢弃未确认尾部。正常连续上传沿用内存中的增量 SHA-256 状态。重启后首次续写或提交需要重读已确认前缀恢复校验，文件元数据变更也会触发复查。选择 `--upload-verification readback` 会在提交前强制重读文件。
- `OPEN` 可续写，`WRITING` 表示写入权已占用。`VERIFYING` 时 verifiedBytes 代表本次复核进度，续写仍以 committedOffset 为准。发布先记录 `PUBLISHING`，同目录发布成功后将 `COMMITTED` 与回执一同提交。进程在两步间退出时，下次启动根据目标和临时文件标识、长度及摘要核对。无法判断则保留 `IN_DOUBT`，需人工核对，禁止盲目重传覆盖。
- 每用户最多同时保有 8 个未完成会话、合计声明 64 GiB。全实例最多 64 个、256 GiB。续传写入最多 32 路，与同时启用的 gRPC 普通上传共用名额。按最后成功检查点保留 24 小时，已提交回执保留 7 天。启动、创建及周期清理跳过活动任务。已放弃和过期会话分别标为 `ABORTED` 和 `EXPIRED`。
- 其他用户的 ID 按不存在处理。参数无效返回 HTTP 400，偏移、写入权或目标冲突返回 409，过期返回 410，摘要不符返回 422，配额不足返回 429。gRPC 使用 INVALID_ARGUMENT、FAILED_PRECONDITION、ABORTED、ALREADY_EXISTS、DATA_LOSS、RESOURCE_EXHAUSTED 等对应状态。网络失败不能证明发布失败。

## 本机验证

前端使用支持 TypeScript 类型擦除的 Node.js 24 验证。先在 `frontend` 执行 `npm ci` 和 `npm run publish`，重新构建可执行文件后从仓库根目录运行以下命令。浏览器测试默认使用 Edge，也可指定 Playwright 已安装的 `NETDISK_BROWSER_CHANNEL=chromium`。脚本生成私有测试账号和本机 TLS 证书，`--legacy` 关闭续传并运行原网页及批量传输回归。

```powershell
node frontend/tests/upload-hash.mjs
python -B tests/browser_upload.py build/https/tools/netdisk/netdisk.exe
python -B tests/browser_upload.py build/https/tools/netdisk/netdisk.exe --legacy
```

在 [功能测试](../README.md) 的环境中运行。脚本将程序和同目录 DLL 复制到临时位置，用不同的工作目录、临时用户库和回环 TLS 证书。加上 `--grpc` 时使用 PATH 中的 protoc 读取协议描述，并使用 Python 环境的 grpcio 和 protobuf，不需要额外生成客户端源码。

```powershell
python -B tests/resumable_upload.py build/https/tools/netdisk/netdisk.exe --lifecycle build/https/netdisk-server-test.exe
python -B tests/resumable_upload.py build/grpc-functional/tools/netdisk/netdisk.exe --grpc --lifecycle build/grpc-functional/netdisk-server-test.exe
```

[原生客户端测试](../tests/native_upload.py) 使用真实登录和两个独立进程。检查点确认后强制结束客户端并重启服务端，双向验证跨协议恢复。另用任务文件重现创建和提交回包丢失后的本地状态。测试会核对目标字节和摘要，使用临时目录，不依赖已安装的用户数据库。可附加 `--signals` 验证受控暂停和退出码。Windows 上需要控制台，并向独立的客户端进程组发送 Ctrl+Break。

```powershell
python -B tests/native_upload.py build/https/tools/netdisk/netdisk.exe
python -B tests/native_upload.py build/grpc-functional/tools/netdisk/netdisk.exe --grpc
```
