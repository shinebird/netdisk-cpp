# 普通文件断点续传与幂等回执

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
