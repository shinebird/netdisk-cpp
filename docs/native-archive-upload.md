# 原生批量压缩上传

`--limit-rate` 限制压缩后的传输量。同一归档保持一条流，`--jobs` 的并发能力仅用于普通文件。详见[传输限速与并发控制](transfer-limits.md)。

网页「批量上传」让服务器读取其本地路径并执行传输，支持[后台任务管理](transfer-tasks.md)。本文的原生上传命令由客户端读取文件，使用独立的归档上传协议。

使用 `netdisk upload --archive` 将多个本地文件和目录打包成一条流。服务端将文件解包到指定目录，保留顶层名称、子目录和空目录。普通上传继续使用 `netdisk upload`。网页的批量上传仍由 exe 处理文件与网络传输，原 HTTPS 控制接口和 WSS 进度推送保持兼容。

## 使用示例

通过 HTTPS 上传一个文件夹和一份说明，默认使用 ZIP。

```powershell
netdisk upload --server https://localhost:8443 --username user --archive --source "D:\资料\项目" --source "D:\资料\说明.txt" --destination "E:\收件"
```

完成后，服务端将出现 `E:\收件\项目\` 和 `E:\收件\说明.txt`。通过 gRPC 上传相同内容时，可选用 tar + Zstandard。

```powershell
netdisk upload --server https://localhost:8443 --username user --protocol grpc --grpc-port 8444 --archive --method zstd --level 4 --source "D:\资料\项目" --source "D:\资料\说明.txt" --destination "E:\备份"
```

两种方式均通过 `--server` 指定的 HTTPS 服务登录。普通用户和管理员沿用普通上传权限，目标受服务账号的文件系统权限约束。请按提示输入密码，自动化场景可用 `--password-stdin`。证书信任设置见[原生客户端](resumable-upload.md#原生客户端)。gRPC 需要两端构建时启用 `NETDISK_ENABLE_GRPC`，服务端开启 `--grpc-port`。

| 选项 | 行为 |
| --- | --- |
| `--source` | 可多次指定本地文件或目录。相对路径从客户端当前目录解析。重复选择同一路径会去重。默认布局下两个不同源使用同一顶层名称时拒绝上传。 |
| `--relative-to` | 指定本机基目录，保留选中项相对于该目录的路径。只适用于 `upload --archive`。 |
| `--destination` | 服务端绝对目录。按需创建缺失的目录，合并已有目录，保留未涉及的其他内容。 |
| `--method` | 默认 `zip`。选择 `tar` 仅打包，选择 `zstd` 生成压缩的 tar 流。 |
| `--codec`、`--level` | 选择方法允许的编码器与整数压缩等级，省略时使用配置默认值。 |
| `--on-conflict` | `error`（默认）、`overwrite`、`skip`、`skip-identical` 或 `overwrite-if-different`。见[同名文件处理](#同名文件处理)。 |
| `--confirmed` | 明确允许替换同名普通文件。默认拒绝覆盖，文件与目录类型冲突时始终拒绝。 |
| `--resume-mode` | `auto` 和 `off` 均发起一次实时归档。`required` 启用[完整文件检查点](archive-resume.md)，对端需显式开启。 |

发送端先检查顶层源。缺失和保留路径会导致请求失败。目录内跳过保留的临时文件和非普通文件条目。默认布局的顶层路径会先解析到真实位置，目录遍历不会跟随内部符号链接。请避免在传输中修改源树，尤其不要把同一台机器上的接收目录设在源目录内。读取普通文件时会复查大小和修改时间，目录树没有一致性快照保证。

## 保留目录结构

例如从两个项目中各上传一份同名报告和一个空目录，其他文件留在本机。

```powershell
netdisk upload --server https://localhost:8443 --username user --archive `
    --relative-to 'D:\资料' --source 'D:\资料\甲\报告.pdf' `
    --source 'D:\资料\乙\报告.pdf' --source 'D:\资料\乙\空目录' `
    --destination 'E:\收件'
```

接收端会得到 `E:\收件\甲\报告.pdf`、`E:\收件\乙\报告.pdf` 和 `E:\收件\乙\空目录`。加上 `--protocol grpc --grpc-port 8444` 可使用 gRPC。两种协议都由发送端计算归档名。接收端只需支持原有校验上传，上传头中不携带源基目录。

- 基目录及源路径均从客户端当前工作目录解析。源必须位于基目录之下，不能包含 `..`、选择基目录本身、同时选中父目录和子项，或经过符号链接、联接点或保留路径。显式选择上限为 10,000 项，去重前计数。
- 默认选中目录会递归归档，遍历时跳过链接等非普通条目。硬链接仍按各自的文件名写入独立内容，解包不会恢复链接关系。接收端默认拒绝归档中的软、硬链接条目。若要保留同一归档内的文件链接，请显式开启[链接保留](archive-links.md)，可与相对目录结构一起使用。
- 仅为路径前缀自动创建的父目录不计入回执的 `directoryCount`。上例的文件数为 2，目录数为 1。文件确认覆盖、哈希核对及回执恢复规则与默认布局相同。
- 如果文件在另一台网盘，使用[服务器间任务](transfer-tasks.md#保留目录结构)。网页不会读取或上传浏览器所在计算机的目录。

## 进度与回执

客户端在标准错误输出 JSON 进度。因压缩长度事先未知，`size` 为 `null`，不估计剩余时间。`sourceBytes` 和 `filesProcessed` 表示源端已处理的数据，`currentFile` 是当前或最近处理的文件。压缩线程可能领先发送线程。`archiveBytes` 和 `bytesPerSecond` 按发出的归档正文统计。进入 `verifying` 时仍需等待服务端确认。

标准输出的成功回执包含 `state=COMMITTED`、协议、目录、方法、编码器、等级，以及以下字段。计数和字节数在 JSON 中使用十进制字符串。

| 字段 | 校验内容 |
| --- | --- |
| `archiveSize`、`sha256` | 完整归档正文长度及其 SHA-256，小写十六进制。包括归档尾部填充，不含 HTTP 分块和 gRPC 消息封装。 |
| `extractedSize` | 解出的所有普通文件的字节总数。 |
| `fileCount`、`directoryCount` | 普通文件数及归档中的显式目录条目数。空文件、空目录各计一项。 |

两端按归档字节增量计算摘要，服务端将其与提交值比较。客户端再次核对回执的五个值。生产路径无需为计算进度预扫描整个源树，也不会为摘要重读所有解出文件。功能测试另行重读落盘文件并逐个比对 SHA-256。

## 同名文件处理

采用 tar 系列格式并按内容比较时，可在正式传输中显式启用 [`--incremental` 文件级增量传输](archive-incremental.md)。复用的文件不进入归档，单独计入 `incremental.reused`。以下完整归档行为适用于未启用该选项时。

可先[预检](archive-preflight.md)，核对预计跳过、预计写入和阻塞项。确认后去掉 `--preflight` 执行。预检结束后发生的变化会影响实际结果。

```powershell
netdisk upload --archive --server https://localhost:8443 --username user --source "D:\资料\项目" --destination "E:\收件" --on-conflict skip --preflight
```

| 选项 | 归档中有 `项目/说明.txt`，接收目录已有同路径普通文件 |
| --- | --- |
| `--on-conflict error` 或省略 | 拒绝此次解包，发布前的冲突不写入新文件 |
| `--on-conflict overwrite` | 全部校验成功后允许替换，等同原 `--confirmed` |
| `--on-conflict skip` | 保留已有文件及修改时间，仍解包缺少的文件和目录 |
| `--on-conflict skip-identical` | 内容相同就保留。出现差异时停止，丢弃未发布的暂存文件 |
| `--on-conflict overwrite-if-different` | 内容相同就保留，内容不同才替换 |

`--confirmed` 与 `--on-conflict` 互斥。可搭配 `--relative-to`。`skip` 和两种内容比较策略均与 `--preserve-links` 互斥。目录和目录可以合并，文件与目录重名、目标是符号链接或重解析点、归档内路径重复等情况仍然失败。

**skip 只看相对路径和普通文件类型。** 即使文件大小、内容或修改时间不同也会保留原文件。它适合补齐缺失项。接收端不读取原文件正文做比较，不为跳过项创建 `.part`。仍会读取完整归档、解码每个条目并计入解包上限。网络流量、解压工作和格式需要的整包暂存不会因此省去。

接收端打开条目时记录已有目标的文件身份，发布前和处理该项时复查。目标被删除、换成另一个文件，或本来缺失的目标在发布前出现，均按冲突处理。原文件被原地编辑不一定改变身份。即使全部文件都跳过，也必须完成正常收尾和原有校验才算成功。

### 按内容比较

两种比较模式都新建缺少的文件，不删除归档外的文件。原生客户端显式指定条件覆盖即授权替换，网页还会要求确认。默认预检不读取文件正文。可加 [`--preflight --compare-content`](archive-preflight.md#内容预检) 让双方比较同大小文件的 SHA-256。检查结果后同时去掉这两个开关再执行。

```powershell
netdisk upload --archive --server https://localhost:8443 --username user --source "D:\资料\项目" --destination "E:\收件" --on-conflict overwrite-if-different --preflight
```

接收端在解包工作线程复用 64 KiB 比较缓冲。若已知条目大小不同，可以直接判定内容不同。否则逐块读取目标并比较字节，最后检查两侧是否同时结束。内容相同会保留原文件及修改时间，不创建该项的 `.part`。即使文件名、大小和修改时间都相同，也不能据此推断内容相同。

条件覆盖直到发现差异才创建暂存文件。接收端从已打开的原文件重新读取相同前缀，复制时用 SHA-256 核对已比较过的字节，然后写入出现差异的块和余下正文。末尾才出现差异时，原文件可能接近读两遍。比较可以节省相同文件的写入，不会减少完整归档的传输量。只需补齐缺失文件且允许保留不同内容时，`skip` 的读取成本更低。

比较时和发布前复查文件身份、大小、修改时间与变更时间。比较期间请避免其他程序修改目标目录。这些检查不提供文件系统快照或整批原子替换。失败时清理未发布的暂存文件，已创建的目录可能保留。若发布过程中已有文件落盘，按原部分发布规则报告。

- `DESTINATION_CONTENT_MISMATCH` 表示严格比较遇到不同内容，`DESTINATION_CHANGED` 表示检测到目标变化。HTTPS 返回 409，gRPC 返回 `ALREADY_EXISTS`。
- `DESTINATION_COMPARE_FAILED` 表示目标无法打开或比较读取失败。HTTPS 返回 403，gRPC 返回 `PERMISSION_DENIED`。读取错误不会触发覆盖。
- 上传连接在提交前中断时，支持回执的接收端可能已经记录比较失败。客户端可核对同一 ID 的明确失败结果。没有完整的本地归档摘要时，不能把查询到的成功记录视作本次上传成功。

### 统计与兼容

- `fileCount`、`extractedSize` 仍包含全部解出的普通文件和字节。选择跳过后，成功回执另有 `"skipped":{"files":"1","bytes":"377"}`，零项也返回。字节数按归档内的原始正文计算，与接收端已有文件的大小无关。上例说明少写了 377 字节的文件正文。成功时可以从总数中减去跳过数得到实际落盘的文件数及正文量。失败中的 `publishedFiles` 只计实际发布项。
- 归档 SHA-256 验证传输内容，不保证目标目录与源目录相同。丢失响应后仍按原回执 ID 查询，不能从已存在的文件反推上次上传成功。缺失跳过统计或统计越界时，发送端不接受该成功回执。
- HTTPS 能力 `archiveConflicts.version=1`、`skipExisting=true`，gRPC 对应 `archive_conflicts` 和 `skip_existing`。接收端不支持时停止，客户端不会切换到覆盖。默认及覆盖仍使用原有字段。
- HTTPS 选择跳过时用 `Netdisk-Archive-Skip-Existing-Directory` 代替 `Netdisk-Archive-Directory`，编码相同。gRPC 的 `UploadArchiveHeader` 只填 `skip_existing_directory`，不填 `directory` 或 `linked`。两种协议都不能同时确认覆盖。旧接收端因缺少必填的原目标而拒绝执行。gRPC 成功回执的 `skipped` 使用 `ArchiveSkipStats` 的两个整数。
- 两种比较策略使用 `archiveConflicts.skipIdentical` 或 `overwriteIfDifferent` 能力，gRPC 对应 `skip_identical` 和 `overwrite_if_different`。HTTPS 请求仅发送 `Netdisk-Archive-Skip-Identical-Directory` 或 `Netdisk-Archive-Overwrite-If-Different-Directory` 中的一个。gRPC 对应 `skip_identical_directory` 和 `overwrite_if_different_directory`。不再发送普通目录字段，`confirmed` 必须为假或省略。旧端缺少能力时停止。
- 比较成功的回执包含 `conflictPolicy`、`skipped`、`created`、`replaced`。后三项均含 `files` 与 `bytes`，按归档内普通文件及正文计数，三项之和分别等于 `fileCount` 与 `extractedSize`。严格比较的替换量恒为零。HTTPS 和命令行使用十进制字符串，gRPC 使用整数。缺少字段、统计不符或策略不匹配时不能认定成功。
- [冲突处理回归](../tests/archive_conflicts.py) 可加 `--browser` 验证网页，`--previous` 指向尚未支持此功能的程序。测试在本机 TLS 环境运行，使用独立的源、目标与账号。

## 发布与失败恢复

1. 服务端边接收边解包。每个需要落盘的普通文件写入其目标父目录中独占创建的 `.netdisk-upload-*.part`。目录可提前创建。7z 解包可能需要随机访问，服务端会额外暂存归档。
2. 拒绝归档内的绝对路径、父目录跳转、未经协商的链接、特殊文件、重复条目和保留名称。检查解包目录路径，避免经符号链接或 Windows 重解析点写入。单次归档正文与解出文件总量各上限 1 TiB，条目上限 100 万，条目相对路径按本机编码合计上限 64 MiB，单条上限 32,767 个本机路径字符单元。文件系统和磁盘空间仍可能施加更低限制。
3. 即使解包器提前读到归档结尾，仍等待完整正文和协议结束标志。确认所有文件关闭成功、归档摘要匹配后，先预检整批暂存文件和目标身份，再逐个复查并在同目录发布。尽量保留普通文件的修改时间。
4. **整批发布不具备事务原子性。** 发布前失败会清理本次暂存文件，保留原文件。已创建的目录可能留下。发布中途失败时，已经发布的文件保留，能返回错误时附带已发布文件数。强制终止服务进程或外部改动目录可能导致暂存文件残留。
5. Ctrl+C、断连或停机会中止传输。正文没有固定总时限，令牌过期不会打断已经通过鉴权的请求。后续新请求仍需有效令牌。归档回执独立于 `--resumable-upload`，不登记普通文件续传任务。若丢失回执、校验失败或收到部分发布错误，请先核对目标内容，再决定是否从头上传。客户端不会自动重传或开启覆盖。

## 查询归档回执

接收端声明归档回执能力后，原生客户端会为这次上传生成独立的随机 16 字节编号。请保留标准错误流中的 `receiptId`。进入 `verifying` 时，进度中还会给出 `sha256`、`archiveBytes`、`sourceBytes`、`filesProcessed` 和 `directoryCount`。最终回执中的 `receiptRecovered` 为真，表示发送端通过查询找回了结果。

**最后一次提交已经开始、响应在传输中丢失时，客户端只查回执。** 第一次立即查询，随后最多再查两次，间隔为 0.5 秒和 2 秒，整轮查询限时 10 秒。只在接收或发布尚未完成、临时通信错误等情况下继续。编号和五个校验值全部符合才报告成功。明确拒绝、完整响应校验失败、用户取消或提交前中断均不会触发自动重传。正文仍没有固定总时限。

若命令未能确认结果，请使用上传时的接收端和账号重新登录查询。以下两个命令任选一个，跨协议查询要求两个监听端口属于同一 Server 实例。

```powershell
$peer = @('--server', 'https://backup.example.com:8443', '--username', 'receiver')
$receipt = '841b615ce37b4c4886d2f3e69a468008'  # 换成上传进度中的 receiptId
netdisk upload receipt @peer --receipt-id $receipt
netdisk upload receipt @peer --receipt-id $receipt --protocol grpc --grpc-port 8444
```

独立查询成功只表示取得记录。请检查 `state`，并将 `COMMITTED` 回执的 `sha256`、`archiveSize`、`extractedSize`、`fileCount`、`directoryCount` 分别与原进度比对。独立查询没有原始归档上下文，无法替你进行这次比对。服务器间任务可使用[任务核实](transfer-tasks.md#核实上传结果)自动比对。

| 接收端状态 | 如何处理 |
| --- | --- |
| `RECEIVING` | 已登记本次上传，仍在等待或接收归档。稍后再查 |
| `PUBLISHING` | 已完成归档校验，文件尚在发布。稍后再查 |
| `COMMITTED` | 发布成功，返回完整回执 |
| `PARTIAL` | 只发布了部分文件。返回 `publishedFiles` 和 `PARTIAL_PUBLICATION`，请核对目标目录 |
| `FAILED` | 未发布文件。返回 `UPLOAD_FAILED`，可能已创建目录 |
| `IN_DOUBT` | 发布结果无法确认。返回 `PUBLICATION_UNCERTAIN`，不返回成功摘要或推测的已发布数量。请人工核对目标 |

接收端按账号和编号隔离记录，其他账号（包括管理员）查不到本账号的回执。两种存储方式均在结束后保留最多 24 小时，每账号最多 100 条、每实例最多 1,000 条。超限时淘汰最早结束的记录。进行中的记录不占历史配额。查询不会延长保留期。**查不到记录不能证明文件没有发布。** 回执描述发布当时的结果，目标文件此后可能被改动。

### 接收端持久化

在**接收端**启动命令中选择 `--archive-receipts sqlite`。HTTPS 和 gRPC 共用记录，启用任一协议即可使用。发送端无需改变上传命令。默认值 `memory` 延续原行为，重启后失去回执。

```powershell
netdisk serve --database-path users.db --http-port 8443 --grpc-port 8444 `
    --tls-cert-chain server-chain.pem --tls-private-key server-key.pem `
    --archive-receipts sqlite
```

- 服务账号需要对可执行文件所在目录有写权限。归档回执与普通文件续传共用 `uploads.db`、一个 SQLite 连接和同一用户库绑定。每份数据库只允许一个运行实例使用。数据库不可用、用户库不匹配或版本不支持时启动失败。普通文件续传仍由 `--resumable-upload` 单独控制。
- 新增的 `archive_meta` 和 `archive_receipts` 独立管理版本，保留原普通上传 v1 表。归档表只保存账号编号、回执编号、参数指纹、状态、时间、计数、摘要和错误码。归档正文、目录和文件名、密码及令牌均不写入归档表。未提供回执编号的上传沿用旧流程。
- 在开始接收前登记 `RECEIVING`。归档校验通过后，先持久化 `PUBLISHING` 和预期回执，再逐文件发布。全部发布并提交 `COMMITTED` 后才回复成功。正常上传只在这三个边界记录状态，文件内容不经过数据库。
- SQLite 事务无法与多个文件的发布同时提交。下次以 `sqlite` 启动时，在监听前将中断的 `RECEIVING` 记为 `FAILED`，将中断的 `PUBLISHING` 记为 `IN_DOUBT`。后者可能已发布零个、部分或全部文件。若发布后的最终事务失败，服务尝试立即登记 `IN_DOUBT`。数据库仍不可写时，原 `PUBLISHING` 留待恢复。已确认的终态保留原到期时间。
- 恢复不会重新解包、覆盖、回滚或扫描目标树推断成功。进程异常退出可能留下暂存文件或空目录。请核对原文件清单和目标内容后再处理。切换到 `memory` 后当前实例看不到库中的归档记录，切回 `sqlite` 也不会导入内存记录。切换期间请避免复用旧编号。
- 发送端可独立启用 [`--task-history sqlite`](transfer-tasks.md#任务历史与重启恢复)。重启后重新登录，使用网页或 `netdisk task verify` 核实保留下来的待核实任务。若发送端没有记录，仍可凭回执编号用 `netdisk upload receipt` 单独查询并与保存的五项校验值核对。

### 接口约定

- HTTPS 能力 `archiveReceipts` 给出 `retentionSeconds`（86400）、`persistent`（使用 SQLite 时为真）和 `crossProtocol`（能否跨协议查询）。gRPC 使用 `archive_receipts` 和对应的下划线字段。未声明能力时沿用原归档上传流程。HTTPS 兼容上传和显式 Java 模式均不登记该回执。
- HTTPS 上传附带 `Netdisk-Archive-Receipt-Id` 请求头，值为 32 位小写十六进制。成功时响应回显 `receiptId`。用同一账号发送 `POST /service/file/upload/archive/receipt`，JSON 正文仅包含 `{"receiptId":"841b615ce37b4c4886d2f3e69a468008"}`，上限 4096 字节。响应含编号、状态、`createdAtMs`，终态另含 `finishedAtMs`，错误码使用 `errorCode`。成功回执的五个值位于顶层。
- gRPC 的 `UploadArchiveHeader.receipt_id` 及 `UploadArchiveResponse.receipt_id` 为原始 16 字节。`GetArchiveUploadReceipt` 接收 `ArchiveReceiptRequest`，返回 `ArchiveReceiptStatus`。状态使用 `ARCHIVE_` 前缀，成功时 `receipt` 为原上传响应。查询与上传使用相同鉴权。
- 已登记的编号不能再次写入。同一账号重复使用编号返回 HTTP 409 或 gRPC `ALREADY_EXISTS`，参数冲突返回 HTTP 409 或 `FAILED_PRECONDITION`。无效编号返回 400 或 `INVALID_ARGUMENT`。记录缺失返回 404 或 `NOT_FOUND`。去重仅在记录保留期间有效。

## 双协议接口

HTTPS `GET /service/capabilities` 的 `uploadArchive` 与 gRPC `GetCapabilities` 的 `upload_archive` 分别表示该协议支持此功能。原生客户端要求版本 1，按 `download` 中的 23 种共用配置核对方法、编码器及等级。旧版 `batchUploadArchive` 仅表示原网页批量上传可用。所选协议不支持时终止，避免静默更换接口。

[服务器间 HTTPS 校验上传](transfer-tasks.md#服务器间-https-校验上传)和服务器间 gRPC 上传也使用这里的接收接口。`netdisk upload --archive` 从客户端读文件，`netdisk task upload` 从执行任务的服务器读文件。只有后者需要指定 `--https-mode verified` 才能使用 HTTPS 校验上传。

### HTTPS

向 `POST /service/file/upload/archive` 发送 HTTP/1.1 请求。沿用登录后的 `username` 和 `Token`，使用以下请求头。

| 字段 | 值 |
| --- | --- |
| `Content-Type` | `application/octet-stream` |
| `Transfer-Encoding` | `chunked`。省略 `Content-Length`、`Content-Encoding`。 |
| `Expect` | 原生客户端发送 `100-continue`，收到临时响应后再开始压缩发送。 |
| `Trailer` | `Content-Digest`。摘要只放在终止块后的尾字段中。 |
| `Netdisk-Archive-Directory` | UTF-8 目录先按 `encodeURIComponent` 编码，再做标准 Base64 编码。 |
| `Netdisk-Archive-Method` | 归档方法。 |
| `Netdisk-Archive-Codec`、`Netdisk-Archive-Level` | 可选编码器和十进制等级。 |
| `Netdisk-Archive-Confirmed` | 可选 `true` 或 `false`，默认 `false`。 |

只有生产成功才写入一次零长度终止块和一个 `Content-Digest: sha-256=:<Base64>:` 尾字段。Base64 输入是原始的 32 字节 SHA-256。代理必须保留分块传输及尾字段。成功返回 HTTP 200 和 JSON 回执。格式错误返回 400，路径冲突返回 409，摘要不匹配返回 422，超过限制返回 413，工作池不可用返回 503。发生部分发布时返回 500，JSON 中包含 `state=PARTIAL` 和 `published`。

### gRPC

[Transfer.UploadArchive](../proto/netdisk/transfer/v1/transfer.proto) 使用 TLS、Bearer 鉴权和客户端流。

1. 一条 `header` 携带 `directory`（按同名策略选择上文所述的互斥目录字段）、`method`、`codec`、可选 `level` 与 `confirmed`。
2. 按顺序发送非空 `chunk`，每条最多 256 KiB，`offset` 从零按已发送归档字节数递增。
3. 一条 `commit` 携带 `archive_size` 和 32 字节原始 `sha256`。随后正常半关闭发送方向，等待最终状态和 `UploadArchiveResponse`。

缺失提交、错序或提交后继续发消息返回 `INVALID_ARGUMENT`。摘要不匹配返回 `DATA_LOSS`。未授权覆盖的同名文件返回 `ALREADY_EXISTS`，其他目标冲突可返回 `FAILED_PRECONDITION`。超出限制或队列满返回 `RESOURCE_EXHAUSTED`。部分发布返回 `INTERNAL`，错误信息包含已发布文件数。

## 调度与验证

网络收发沿用 Asio、Cobalt 与每连接或 RPC 的串行调度，gRPC 使用 Reactor。主动归档使用上传工作池，服务端流式解包使用归档池。默认最多同时执行 4 个归档任务并额外等待 8 个，与其他归档业务共享。每路接收管道为 256 KiB。HTTPS 纯 tar 发送复用 1 MiB 正文块与 1,028 KiB TLS 输出容量，其他方法使用 64 KiB 正文块。

按 [README 的构建和测试步骤](../README.md#本机功能测试) 运行 [原生归档上传测试](../tests/native_archive_upload.py)。用 `--grpc` 验证两种协议和同目标并发竞争，`--signals` 验证主动取消，`--lifecycle` 配合 gRPC 验证两路在途上传同时停机。Windows 额外通过占用第二个目的文件验证部分发布。

## 故障测试

在仓库根目录执行以下命令生成三份带暂停点的源码。输出目录必须是新目录。将生成的 `lib` 子树按相对路径覆盖到同一版本的独立源码副本，按原配置构建诊断版。恢复时使用无暂停点的正常版本。勿部署诊断可执行文件。

```sh
python -B tests/archive_receipt_crash.py --prepare build/receipt-overlay
python -B tests/archive_receipt_crash.py <正常版路径> --diagnostic <诊断版路径> --grpc
```

脚本只终止自己启动的临时接收进程。它在登记事务提交前后、正文读取、校验完成、记录发布意图、发布第一和第二个文件、全部发布、最终事务提交前后分别中断传输。正常版重新打开同一私有数据库，检查回执、目标文件数量和内容。开启 `--grpc` 时两种上传路径都由两个协议复核。此测试覆盖进程退出，未模拟整机掉电。
