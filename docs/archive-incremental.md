# 归档文件级增量传输

适合两端已经有大量相同文件的目录。显式开启 `--incremental` 后，网盘先比较相同相对路径的普通文件，再制作本次传输所需的 tar。默认仍发送完整归档。增量传输不会删除目标端多出的文件，也不比较其他路径下同名或同内容的文件。

本文描述版本 1。需要复用同名文件内部未改变的数据时，见[块级增量传输](archive-delta.md)。

## 使用方式

两端均需支持版本 1。示例中的客户端已信任服务端证书。自签证书可显式添加 `--tls-ca-file <PEM>`。

```powershell
netdisk upload --archive --server https://localhost:8443 --username user --source "D:\资料\项目" --destination "E:\备份" --method zstd --on-conflict overwrite-if-different --incremental
netdisk download --archive --extract --server https://localhost:8443 --username user --source "E:\备份\项目" --destination "D:\恢复" --method tar --on-conflict skip-identical --incremental --protocol grpc --grpc-port 8444
```

| 目标状态 | `skip-identical` | `overwrite-if-different` |
| --- | --- | --- |
| 缺少普通文件 | 发送并新建 | 发送并新建 |
| 同名空文件，或同名、同长度且 SHA-256 一致 | 复用目标文件 | 复用目标文件 |
| 同名但大小或内容不同 | 停止，不发送归档 | 发送整个不同的文件，校验后替换 |
| 文件与目录冲突、不可安全检查的目标 | 停止 | 停止 |

大小不同的文件不做内容比对。两端对相同大小的非空候选各读取一次，仅交换分批摘要。不同文件仍需重新读取及打包。目录项随归档传输，空目录可以保留。全部复用时仍需完成协议、归档结束块、校验和回执流程。即使只改了一个字节也会发送该文件的完整内容。源树大、相同内容少或本地网络很快时，扫描与计算摘要可能比节约的网络时间更长。

支持 `tar` 和由能力字段 `methods` 列出的 tar 压缩变体，支持 `--relative-to`。不能与 `--preserve-links`、外部完整归档摘要 `--sha256`、`--preflight` 或 `--compare-content` 同时使用。若想先评估，单独运行[内容预检](archive-preflight.md#内容预检)，再用相同选择和策略启动增量传输。正式传输会重新计算计划。

## 服务器间传输

```powershell
netdisk task upload --server https://localhost:8443 --username user --peer https://peer.example:8443 --peer-username user --https-mode verified --source "D:\资料\项目" --directory "E:\备份" --method tar --on-conflict overwrite-if-different --incremental --wait
netdisk task extract --server https://localhost:8443 --username user --peer https://peer.example:8443 --peer-username user --peer-protocol grpc --peer-grpc-port 8444 --source "E:\备份\项目" --directory "D:\恢复" --method tar --on-conflict skip-identical --incremental --wait
```

网页的批量上传和远端网盘拉取页可在传输设置中选择 TAR 或相应的压缩格式，选定按内容处理同名文件的策略后，勾选“文件级增量传输”。覆盖不同文件仍要确认。网页只提交任务并展示进度和回执，数据在两个网盘进程间传输。任务控制协议和数据协议可以不同，也可以[分别配置代理和握手分段](outbound-network.md)。HTTPS 兼容上传、原 Java 模式、直链、保存完整归档以及本地归档解包不提供此选项。不会自动退回到全量覆盖。

## 如何核对结果

归档大小 `archiveSize` 和 `sha256` 对应实际传输的归档，`fileCount` 和 `extractedSize` 只计实际打包的普通文件。增量回执额外返回 `incremental`，任务查询和重启后查询使用同一组统计。

| 字段 | 含义 |
| --- | --- |
| `selected` | 选择的普通文件总数和逻辑字节 |
| `reused` | 复用文件的数量和省去的原始内容字节，无需打包 |
| `transferred` | 实际发送的普通文件数量和压缩前字节 |
| `sourceRead`、`destinationRead` | 为计划比对而读的字节，不包括打包、解包和发布阶段 |
| `planSha256` | 计划标识，不能用来验证完整源目录或替代归档摘要 |

`selected = reused + transferred` 对文件数、字节数均成立。原有 `created`、`replaced`、`skipped` 描述收到的归档，复用文件不会再计入 `skipped`。例如选择 10 个文件，复用 8 个，新增和替换各 1 个，则 `fileCount` 为 2，`skipped.files` 为 0。省掉的原始字节与网络节省量会因压缩、目录项和控制消息而不同。

## 交互与失败边界

HTTPS 能力为 `archiveIncremental`，gRPC 为 `archive_incremental`。控制请求均使用现有登录身份。HTTP 在 `/service/file/archive/incremental/` 下使用 JSON POST，gRPC 由 [transfer.proto](../proto/netdisk/transfer/v1/transfer.proto) 定义。HTTP 将二进制 ID 和摘要编码为十六进制，gRPC 使用 bytes。

| HTTP | gRPC | 用途 |
| --- | --- | --- |
| `open` | `OpenArchiveIncremental` | `push` 在接收端指定目录，`pull` 在发送端指定源选择，固定策略、方法和级别 |
| `step` | `AdvanceArchiveIncremental` | 推送依次提交 `probe`、`compare`，拉取依次执行 `next`、`hash`、`decide`，直至 `done` |
| `seal` | `SealArchiveIncremental` | 校验两端计划摘要一致，签发一次性票据 |
| `status` | `GetArchiveIncrementalStatus` | 查询阶段和序号，续租 |
| `cancel` | `CancelArchiveIncremental` | 停止计划，释放未使用的票据 |

- `version` 为 1，`open` 的 `sequence` 为 0。`step` 和 `seal` 从 1 开始连续递增。同一计划同一时刻只推进一步。序号和身份均须匹配。源端只接受批内严格递增的候选索引。
- 每批至多 256 项，路径按 JSON 最坏转义成本计入 256 KiB 预算。单计划至多 100,000 项、1 TiB 普通文件，计划记账上限 64 MiB，进程累计 256 MiB。远端源计划同一账号一条、总共四条，目标计划最多八条。空闲 120 秒后失效，后续访问时回收。客户端在准备期间每 30 秒尝试续租。票据消费后进入原有传输流程，不给正文添加总时间限制。
- 计划按长度前缀依次绑定版本标记、方法、编码、级别、策略以及顺序排列的成员相对路径、类型、大小、动作和候选摘要。`D/C/R/S` 分别代表目录、新建、替换、复用。两端本地绝对路径和文件版本不会随清单发送。
- HTTPS 上传使用 `Netdisk-Archive-Incremental` 请求头，下载使用 JSON 的 `incremental` 对象。gRPC 上传头和下载请求使用 `incremental`。票据包含 `planId`、`ticket` 和 `planSha256`。后台任务用 `incrementalDestination`（gRPC 为 `incremental`）携带 `directory` 和 `policy`。请求不附带旧式目标目录或下载选择，旧端无法按普通传输执行。
- 发送端检查源版本，接收端核对成员顺序、类型、长度、已比对的文件摘要及目标版本。失败后丢弃未发布的暂存文件，重新执行会建立新计划。沿用逐文件发布语义，不能保证任意外部写入下的整树原子性。计划只保存在内存。重启后不能恢复未完成的计划，启用 SQLite 后可恢复已保存的回执和任务历史。若回执丢失，先按原回执编号查询。

## 正文用量对照

`--coverage` 用 10 个各 256 KiB + 377 B 的文件和一个目录测试未压缩 tar。以下为 Windows 本机 TLS 回环记录。HTTPS、gRPC 的原生上传和下载并解包得到相同的归档大小。

| 目标端已有相同文件 | 实际发送文件 | tar 正文字节 |
| ---: | ---: | ---: |
| 0 | 10 | 2,633,216 |
| 1 | 9 | 2,370,048 |
| 5 | 5 | 1,317,376 |
| 9 | 1 | 264,704 |
| 10 | 0 | 1,536 |

原完整归档为 2,633,216 字节。全部复用时仍保留一个目录项和结束块。数字不含计划交互、协议头或 TLS 开销，无法据此推算端到端用时。`--expiry` 另等候 123 秒，检查空闲计划失效和续租。

## 回归

```powershell
python -B tests/archive_incremental.py build/p41/ON/tools/netdisk/netdisk.exe --grpc --browser --coverage --expiry --previous build/p40/ON/tools/netdisk/netdisk.exe
python -B tests/archive_incremental.py build/p41/OFF/tools/netdisk/netdisk.exe
```
