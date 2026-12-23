# 差异传输只读预检

在新传输命令上加 `--preflight`。查看报告后，去掉这个开关才开始传输。每次执行都重新检查源和目标。预检不会预订磁盘空间，不能锁住文件或保证稍后的写入成功。

## 适用范围

| 操作 | 选项 | 基准文件 |
| --- | --- | --- |
| 原生普通文件上传、下载 | `--delta --preflight` | 接收端已有的同名文件。替换前须加 `--confirmed` |
| 归档上传、下载并解包 | `--archive --incremental --preflight` | 整文件按内容比较。支持 `skip-identical` 或 `overwrite-if-different` |
| 归档块级增量 | `--archive --delta --preflight` | 先整文件比较，再在可替换的大文件内匹配。要求 `overwrite-if-different` |
| 服务器间上传、拉取并解包 | `task upload` 或 `task extract`，加 `--incremental` 或 `--delta` 和 `--preflight` | 与归档对应模式相同。控制端和数据端协议可独立选择 |

```powershell
$server = "https://localhost:8443"
netdisk upload --server $server --username user --source "D:\工作\image.bin" --destination "E:\备份" --delta --confirmed --preflight
netdisk download --server $server --username user --protocol grpc --grpc-port 8444 --source "E:\备份\image.bin" --destination "D:\恢复" --delta --confirmed --preflight
netdisk upload --server $server --username user --archive --method tar --source "D:\工作" --destination "E:\备份" --on-conflict overwrite-if-different --delta --preflight
netdisk download --server $server --username user --archive --extract --method tar --source "E:\备份" --destination "D:\恢复" --on-conflict skip-identical --incremental --preflight
netdisk task upload --server https://a:8443 --username user --peer https://b:8443 --peer-username user --https-mode verified --directory "E:\备份" --source "D:\工作" --method tar --on-conflict overwrite-if-different --delta --preflight
```

网页在「批量上传」或「下载并解压」中选择远端网盘、增量方式和相应策略，点击「归档预检」。等待、取消和进度通知仍使用原预检会话及 WSS。不会新增后台传输任务。网页普通文件、任意 URL、Java 兼容模式、归档链接保留和已有任务恢复不参与差异预检。增量模式自带内容比较，不能另加 `--compare-content`。预检不接受 `--wait`。

普通文件上传仍需开启对应协议的续传服务。认证、权限、代理、证书和 TLS 连接选项沿用原来的命令。预检可能完整读取两端文件，还会交换摘要、签名、文件名和匹配指令，只向可信网盘发起。不会交换文件正文、创建目标目录、写入暂存文件、登记续传记录或发放可用于写入的归档票据。

## 读懂报告

标准输出为一份 JSON，进度写入标准错误。多文件普通传输汇总在同一报告中。计数和字节使用十进制字符串。退出码 0 表示完成检查，可能含提醒。1 表示阻塞或执行失败，2 表示检查不完整。遇到旧端缺少能力、权限不足、文件变化或计划不一致时不能把缺失字段当成 0。预检命令不会自动开始全量传输。

以同名文件头部新增 1 个字节为例，若原来的 5 MiB 全部匹配，正文预计只需 1 B。接收端仍要生成一个 5 MiB + 1 B 的新文件，另有签名、指令和协议开销。

| 字段 | 口径 |
| --- | --- |
| `delta.logicalBytes` | 所选普通文件的逻辑总量 |
| `reusedFileBytes`、`reusedBlockBytes` | 直接保留的整文件和需要复制进新文件的旧块。普通文件即使全匹配也需重建 |
| `literalBytes`、`fullTransferBytes` | 采用块复用的文件需传输的新数据，以及整文件发送量 |
| `estimatedPayloadBytes` | 上述两种发送量之和，按压缩前正文计算 |
| `estimatedSavingBytes` | 逻辑总量减预计正文量。未减签名、指令及其他网络开销 |
| `signatureBytes`、`instructionBytes`、`encodedMetadataBytes` | 原始签名、指令和对应编码估算。普通上传按实际检查点拆分。归档只计计划数据页，不包括清单等控制字段 |
| `preflightExchangeBytes` | 本次主要计划请求和响应的应用层消息体合计。包括其中的签名和指令，不能重复相加。未计登录、能力查询、外层任务控制、WSS、连接和传输协议开销 |
| `sourceReadBytes`、`destinationReadBytes` | 预检匹配和摘要比较累计读取的逻辑字节，多次读取可以超过文件大小。正式传输将重新读取 |
| `fallbackFiles`、`reasons`、`downloadRanges` | 回退数量、整文件发送原因和匹配后普通下载的新数据区间数。归档缺失或尺寸不适合的文件无需尝试块匹配，计入整文件发送，未计入已尝试匹配后的回退 |

压缩率、归档结构、TLS 和重试开销没有固定比例，报告不预测线上总流量或耗时。[普通文件匹配](file-delta.md)和[归档匹配](archive-delta.md)复用正式流程的大小、签名、收益和指令上限。普通下载还会合并接近的区间，超过 256 个区间会整文件回退。

### 目标端空间

`storage.plannedWriteBytes` 等于逻辑总量减整文件保留量，`largestStagingBytes` 是最大一个新文件。`minimumFreeBytes` 是按顺序发布时估算的额外空间峰值。先放入新文件，成功发布后才考虑旧文件的释放。归档中多硬链接或链接数不明的文件不计释放，独立普通文件请求之间也不提前扣减。`replacedBytes` 仅表示被替换的旧文件逻辑长度。

`conservativeFreeBytes` 按全部待写文件计算，不计任何旧文件释放，建议至少按这个值另留余量。`availableBytes` 来自目标目录或最近的已有父目录。跨卷归档按 `storage.volumes` 分别检查，不合并可用空间。空间未知、估算不足或未验证写权限会给出提醒。文件系统分配单位、稀疏文件、压缩、配额、快照、并发写入和其他进程持有的文件都可能影响最终结果。

## 协议和生命周期

- 能力为 `deltaPreflight` / `delta_preflight` 版本 1，按方向声明。普通上传的 HTTPS POST 路径为 `/service/file/uploads/delta/preflight` 和其下的 `/signatures`，gRPC 为 `PreflightDeltaUpload`、`GetPreflightUploadSignatures`。随机 ID 仅绑定当前用户的内存预检状态，与上传 ID 隔离。每用户最多 1 个，服务实例最多 8 个，空闲租期 120 秒。按顺序取签名，支持续期、完成和取消。完成时复核原目标版本。
- 普通下载沿用 `/service/file/download/delta/plan`，HTTPS 以 `Netdisk-Delta-Preflight` 请求头值 1 选择扩展回复。gRPC 沿用 `PlanDeltaDownload` 的新增字段。不会发起正文下载。
- 归档在 `/service/file/archive/incremental/` 下用 `preflight/open` 和 `preflight/finish`，gRPC 用 `OpenIncrementalPreflight` 和 `FinishIncrementalPreflight`。复用计划分页、序号、保活和取消。双方核对计划摘要后释放状态。预检计划不能调用正式封存接口。
- 原有[归档元数据和内容预检](archive-preflight.md)与正式传输不需要新选项。未选差异模式时保持原有行为。

## 回归验证

分别用启用和关闭 gRPC 的 Release 程序测试。关闭时去掉 `--grpc`。普通文件可加 `--previous <旧版可执行文件>` 检查缺少能力的对端。网页验证在归档脚本加 `--browser`，使用仓库统一的 Edge 启动配置。在 `tests/archive_delta.py` 加 `--coverage` 可用 1 GiB 基准文件核对四页签名、估算和正式传输结果。

```powershell
python -B tests/file_delta_preflight.py $exe --grpc
python -B tests/archive_incremental.py $exe --grpc
python -B tests/archive_delta.py $exe --grpc
python -B tests/file_delta.py $exe --grpc
python -B tests/archive_preflight.py $exe --grpc
python -B tests/preflight_sessions.py $exe --grpc
```
