# 批量下载链接

选定一个目录后，网页可以生成给外部下载工具使用的文本清单。工具可逐个下载、并发分段或续传。需要把多个文件和目录打成一个包时，请使用[下载压缩包](native-archive-download.md#浏览器归档下载)。

## 在网页上使用

1. 打开「文件管理」，单选一个目录，点击「获取批量下载链接」。浏览器会保存 UTF-8 文本文件 `batch_download_link.txt`，每行一个 HTTPS 地址。
2. 将文本导入下载工具。给每个任务使用独立的空目录，保持默认文件名，关闭自动改名。请保留所有编号文件和最后一项 `move_path.ps1`。建议将链接文本保存在该目录外。
3. 确认全部下载成功，核对脚本内容和来源后，按需在下载目录手动运行 `pwsh -NoProfile -File ./move_path.ps1`。脚本以自身所在目录为根，恢复原目录内的相对路径，包括空目录。网页不会自动运行脚本。
4. 回到网页的「批量下载链接」，点击「查看有效任务」或「刷新任务」，找到相应路径、任务编号和到期时间，点击「撤销链接」。下载结束后请清理不再需要的链接文本和工具中的任务记录。

例如，使用已信任服务器证书的 aria2 下载。以下目录仅供本次任务使用。续传时应使用原任务的文本和目录。

```powershell
aria2c --continue=true --auto-file-renaming=false --allow-overwrite=false --dir=./received --input-file=./batch_download_link.txt
```

**每个地址都带有可直接读取该项的密钥。** 不要分享链接、文本文件或包含完整地址的日志。服务端请求日志省略查询串。使用反向代理或外部工具时也应避免记录查询串。映射脚本包含相对文件名和大小，需一并妥善保管。

### 重新保存、取消和到期

- 当前页面在内存中保留最近一次成功生成的文本，可点击「保存链接文件」再次保存。刷新或离开页面后，任务列表只能查看和撤销，无法取回原密钥。丢失文本后请撤销旧任务再生成。
- 「取消生成」会停止导出。如果创建结果稍后到达，页面会尝试撤销它。提前关闭页面、连接中断或撤销失败时，服务端可能已有有效任务，请重新登录查看并撤销。已交给下载工具的请求请在工具中管理。
- 新链接最晚在创建时所用的登录令牌到期时失效。令牌从登录起有效两小时，创建任务不会延长它。[退出签发链接的会话](session-management.md)、会话被淘汰、任务被撤销或服务重启后，新请求也会失败。已经通过验证并开始发送的正文可在过期或撤销后传完。下一段 Range 需要重新验证。
- 重新创建任务会重新扫描目录。编号与旧任务可能不同，请使用新的空目录，避免续接到另一份文件。

### 编号与恢复

服务端生成一次清单，按 UTF-8 相对路径排序。普通文件从 1 开始连续编号。没有扩展名的文件只使用编号，无法直接用作下载名称的扩展名改为 `.bin`。目录不占编号。空目录任务也会提供恢复脚本。后续增加文件不会改变已有编号。

脚本用固定代码读取 Base64 编码的 JSON 数据，路径作为数据处理。它先检查编号文件是否齐全、长度是否匹配、目标是否冲突，再把编号文件临时移入同目录下的随机子目录，最后还原目录和文件。这样可处理原始文件名与编号重合的情况。脚本不覆盖已有目标。如果原目录顶层也有 `move_path.ps1`，请先把下载的恢复脚本改为其他未占用的名字并使用新名字运行。

脚本仅检查长度，不计算文件摘要。移动过程可能部分完成。发生错误时请保留现场，根据警告中的临时目录检查剩余文件。

## 双协议任务管理

使用 [HTTPS 登录](../README.md#登录与-grpc-文件访问)。普通用户和管理员均可为服务账号可读取的目录创建任务，只可管理本人的任务。HTTPS 与 gRPC 共用同一 Server 实例中的任务。关闭 gRPC 时 HTTPS 功能仍可使用。

HTTPS 的 `GET /service/capabilities` 返回 `batchDownloadLinks`，gRPC 的 [Transfer.GetCapabilities](../proto/netdisk/transfer/v1/transfer.proto) 返回 `batch_download_links`。HTTPS 管理请求使用 `POST /service/file/batchDownload/` 加下表中的操作名，请求头包含 `username`、`Token` 和 `Content-Type: application/json`。JSON 正文最多 256 KiB，不接收查询参数。gRPC 使用 `authorization: Bearer <Token>`。

| 操作 | HTTPS 请求正文 | gRPC 方法 | 成功结果 |
| --- | --- | --- | --- |
| `create` | `{"path":"D:\\资料"}` | `CreateBatchDownloadLinks` | 任务信息和有序的 `items` |
| `list` | `{}` | `ListBatchDownloadLinks` | `batches` 数组，只有任务信息 |
| `revoke` | `{"batchId":"<任务编号>"}` | `RevokeBatchDownloadLinks` | 空对象或空消息 |

HTTPS 创建响应的顶层字段为 `batchId`、`path`、`expiresAtMs`、`fileCount`、`directoryCount`、`totalBytes` 和 `items`。到期时间使用 Unix 毫秒，字节总数使用十进制字符串。gRPC 创建响应把任务信息放在 `batch` 中，字段采用下划线命名，`total_bytes` 为 uint64。目录数不计所选根目录，文件数和字节数不计脚本。

每个 `items` 元素只含 `name` 和 `key`。客户端使用原服务的 **HTTPS 地址和端口** 拼接下载地址。网页使用当前页面的源。密钥由 16 个随机字节编码为 32 位小写十六进制，服务端任务表只保留密钥摘要。任务编号不能用来获取文件。

```text
GET  /service/file/batchDownload/item/{name}?key={key}
HEAD /service/file/batchDownload/item/{name}?key={key}
```

文件和脚本支持 HEAD、完整 GET 和单段 Range，可并发发起多次请求。每次请求校验条目名、密钥、原登录会话和权限。文件版本根据文件标识、大小和修改时间检查，不保留正文副本。客户端可使用响应的 `ETag` 作为 `If-Range` 条件。版本变化或条件不符返回 412，源文件已删除返回 404。无效范围返回 416。为兼容 aria2 的首次请求，零字节文件收到 `Range: bytes=0-` 时返回 200 和空正文。

### 限制与错误

- 只接受绝对目录。拒绝符号链接、Windows 重解析点和不受支持的文件类型。枚举时排除服务内部保留的临时路径。
- 单任务最多 10,000 个文件和子目录合计，清单估算上限 16 MiB。每个用户最多 4 个任务，实例最多 64 个。实例清单总预算 128 MiB，生成期间每个任务先预留 16 MiB。预算用于限制清单规模，实际进程内存还包括连接、序列化及传输缓冲。
- 管理请求参数错误返回 400，未登录返回 401，权限不足返回 403。不存在或不属于当前用户的任务返回 404。超出单任务限制返回 413，任务或内存配额不足返回 429。对应 gRPC 状态为 `INVALID_ARGUMENT`、`UNAUTHENTICATED`、`PERMISSION_DENIED`、`NOT_FOUND` 和 `RESOURCE_EXHAUSTED`。
- 失效的下载密钥返回 401。外部工具无需保存登录令牌或浏览器 Cookie。创建失败后不会把已枚举的部分文件作为成功清单返回。

## 旧版兼容与回归

原 Java 服务端和未声明此能力的旧 C++ 服务端沿用 `GET /service/file/batchDownload` 及 `movePath=true`。网页提示旧版地址包含登录信息。新版接口失败时不会自动回退。C++ 的旧接口也只给普通文件编号，并对两次枚举使用相同排序。旧接口生成文本和脚本时分别读取目录，期间改动目录仍可能导致映射不一致。

[协议测试](../tests/batch_download.py) 在临时目录使用回环 TLS、临时用户及测试文件。基础测试需要 Python 和 OpenSSL。开启 gRPC 时还需要 protoc、grpcio 和 protobuf。`--external` 使用 aria2c、curl 和 PowerShell，仅运行本轮测试生成的脚本。`--stress` 检查目录链接、万项边界和全局配额，Windows 下使用 PowerShell 创建测试目录联接。可用 `NETDISK_PWSH` 指定 pwsh 路径。

```powershell
python -B tests/batch_download.py build/p14/ON/tools/netdisk/netdisk.exe --grpc --external --stress --lifecycle build/p14/ON/netdisk-server-test.exe
python -B tests/batch_download.py build/p14/OFF/tools/netdisk/netdisk.exe --external --stress
python -B tests/browser_file_ui.py build/p14/ON/tools/netdisk/netdisk.exe --grpc
python -B tests/browser_files.py build/p14/OFF/tools/netdisk/netdisk.exe
```

网页测试需先在 `frontend` 运行 `npm ci` 和 `npm run publish`，重新构建后使用 Node.js 24 和 Edge。旧版接口由受控响应模拟。协议测试的 `--short-token` 仅用于已将登录寿命缩至五秒的独立测试程序。
