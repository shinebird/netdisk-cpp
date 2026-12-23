# 普通文件块级差异传输

在原生上传或下载命令加 `--delta`。适合文件较大、目标端已有旧版本、只有部分内容改变的情况。头部插入或删除导致后续数据整体移位时，仍可找到匹配的旧块。每个文件有独立的任务和进度。加 [`--preflight`](delta-preflight.md) 可先估算正文、读取量和暂存空间，不创建任务。

## 使用

下面的示例假设已信任服务端证书。自签名证书可用 [`--tls-ca-file`](local-tls.md) 指定，出站支持[代理与握手分段](outbound-network.md)。先用测试文件检查目标路径。`--confirmed` 授权在完成校验后替换**所有列出的同名目标**。

```powershell
$server = "https://localhost:8443"
netdisk upload --server $server --username user --source "D:\工作\image.bin" --destination "E:\备份" --delta --confirmed
netdisk download --server $server --username user --protocol grpc --grpc-port 8444 --source "E:\备份\image.bin" --destination "D:\恢复" --delta --confirmed
```

- 上传要求服务端启用 `--resumable-upload http`、`grpc` 或 `both`。仅 `both` 可在同一服务实例的两种协议间接力。下载不依赖此开关，要求支持版本化下载。
- 不加 `--delta` 时保持原行为。差异模式兼容 `--resume-mode auto` 和 `required`，拒绝 `off`。目标不存在时允许正常新建，目标已存在且未指定 `--confirmed` 时拒绝替换。可重复指定 `--source`，文件依次处理。
- 需要可信的下载内容校验时，可为一个文件指定 `--sha256`。若远端提供的计划摘要与指定值不同，将停止操作。
- 普通文件与[归档块级增量](archive-delta.md)使用不同的传输流程。归档仍需 `--archive --delta --on-conflict overwrite-if-different`。本功能不改变网页普通文件上传、浏览器下载、任意 URL 或 Java 兼容传输。

## 中断与恢复

使用 Ctrl+C 暂停，查出任务编号再恢复。不要重新添加 `--delta` 或 `--confirmed`，恢复命令沿用创建时的设置。

```powershell
netdisk upload list
netdisk upload status --task TASK
netdisk upload resume --task TASK --protocol grpc --grpc-port 8444

netdisk download list
netdisk download status --task TASK
netdisk download resume --task TASK --protocol http
```

也可以用 `abort --task TASK` 放弃尚未发布的任务。若使用了 `--state-dir`，请为后续命令指定同一目录。传输期间需保持源文件、目标旧文件和暂存文件不变。指定的代理、凭据及证书信任配置需要按[连接设置](outbound-network.md)为本次命令提供。

1. 已确认偏移以**重建后的逻辑文件**为准。例如重建 8 MiB，其中 1 B 来自网络，8,388,607 B 来自旧文件，下一段从 8,388,608 开始。
2. 保留原来的 8 MiB 检查点。先同步暂存文件，再在同一 SQLite 事务中保存偏移、前缀摘要和复用统计。上传进度在服务端 `uploads.db`，下载进度在本机 `downloads.db`，分别使用 `upload_delta` 和 `download_delta` 附表。旧任务不要求存在差异记录。
3. 恢复时先检查任务和已确认前缀，再按需重新生成签名和差异计划。检查点可以位于一条复制指令或原文区间的中间。不会持久化大块签名、指令或哈希内部状态。已完成的上传沿用[幂等回执](resumable-upload.md)，已收齐的下载沿用[本地发布恢复](native-download.md)。
4. 如果源版本、已绑定的摘要、旧目标版本或暂存前缀不一致，停止并检查文件。旧端缺少能力、协议错误、校验失败时不会静默改为普通覆盖。请使用支持本功能的客户端与服务端处理未完成的差异任务。

## 匹配与资源成本

复用归档增量的 `rollsum32` 滚动匹配和 SHA-256 强校验。限同一文件的旧版本，不在其他路径上搜索。新旧文件均为 4 MiB 至 64 GiB 时可匹配，块大小 64 KiB 至 1 MiB，最多 65,536 个签名，每项 36 B。授权上传前须考虑远端可以返回旧目标的块签名。差异下载会向已登录的服务端提供本地同名旧文件的块签名，请仅对可信的网盘启用。

原文字节、原始签名和指令的估算开销至少节省约 10% 才执行块复用。下载时合并相邻区间和间隔小于 64 KiB 的变化区间，合并后再次检查收益。缺少旧文件、大小不适合、匹配收益不足或下载范围超过 256 个时，按顺序传输整个文件，仍允许续传并保留原覆盖决定。

接收端在目标目录中写出完整的新文件，需准备相应的空闲空间。复制的旧块也需要读写和校验，发送端还需为匹配扫描文件。即使新旧文件相同，也要重建并发布。节省的主要是网络流量，不能根据复用量推断磁盘用量或耗时。不要在传输期间运行会改写源文件的程序。

## 接口与结果

HTTPS 能力 `fileDelta` 和 gRPC `file_delta` 的版本均为 1，分别声明上传和下载能力。所有请求使用已有鉴权。已通过鉴权的正文不因令牌到期而中断，后续请求仍需有效登录。

| HTTPS POST | gRPC | 行为 |
| --- | --- | --- |
| `/service/file/uploads/begin` | `BeginUpload` | 可选 `delta=true`，与请求 ID、用户、目标、大小及覆盖决定绑定 |
| `/service/file/uploads/delta/signatures` | `GetUploadSignatures` | 仅根据自己的上传 ID 读取已绑定旧目标的签名，每页至多 4,096 块 |
| `/service/file/uploads/delta/write` | `WriteUploadDelta` | 一次确认一段，允许只含复制指令。分段 SHA-256 覆盖重建后的完整逻辑内容 |
| `/service/file/download/delta/plan` | `PlanDeltaDownload` | 根据本地签名返回远端文件版本、长度和匹配指令，空指令表示整文件传输 |

上传沿用原查询、提交和放弃接口。差异与普通写入不能混用。签名页的 `firstBlock` 从 0 开始，按 4,096 对齐。HTTPS 使用十六进制签名，gRPC 传原始字节。HTTPS 差异写入头包含 `Upload-Id`、`Upload-Offset`、`Upload-Part-Length`、`Upload-Part-SHA256` 和 `Upload-Delta-Mode`。`copy` 模式另给出 `Upload-Source-SHA256`，`literal` 模式只允许原文。`Content-Length` 为编码后长度，每条记录先写两个大端 uint64，即旧文件偏移和长度。偏移全为 1 表示后接该长度的原文。原文每块最多 256 KiB。gRPC 顺序为 header、copy 或 literal、part_digest 和正常半关闭。

HTTPS 下载计划请求先写 UTF-8 路径与可选版本，各自前置大端 uint64 字节数，再写大端 uint64 旧文件大小和剩余的二进制签名。响应为 64 字符版本、大端 uint64 新文件大小和[差异指令流](archive-delta.md)。计划不包含文件正文。变化范围走原 HTTPS 版本化 Range 或 gRPC `DownloadFile`，逐个核验版本、起止位置、长度和传输完成状态。计划中的 SHA-256 用于核验最终重建文件。

结果 JSON 的 `delta` 包含 `version`、`fallback`、`reusedBytes`、`literalBytes` 和 `signatureBytes`。后面三项分别是已确认复用字节、新内容字节与一轮计划的原始签名大小，不含 HTTP 编码、指令、重传或 TLS 成本。进度的 `logicalBytes` 是逻辑处理量，`confirmed` 是可恢复的偏移，不能把逻辑速率当作实际网络速率。

## 验证方法

在对应的 Release 构建目录编译 `netdisk`、`netdisk-file-delta-test` 和 `netdisk-delta-test`，再从项目根目录运行。示例中的 `--previous` 指向支持归档块级增量但尚无普通文件差异能力的 P43 版本，可省略。

```powershell
build/p44/ON/netdisk-file-delta-test.exe
build/p44/ON/netdisk-delta-test.exe
python -B tests/file_delta.py build/p44/ON/tools/netdisk/netdisk.exe --grpc --previous build/p43/ON/tools/netdisk/netdisk.exe
python -B tests/file_delta.py build/p44/OFF/tools/netdisk/netdisk.exe --previous build/p43/OFF/tools/netdisk/netdisk.exe
```

脚本启动临时 TLS 服务，检查两端 SHA-256、回执与旧目标内容。覆盖头部移位、中间插入、删除与重排、短尾、空文件、回退、非法指令、重复提交、SOCKS5 与分段握手。完整测试在确认至少 8 MiB 后强制终止客户端，重启服务端后恢复，分别验证同协议和跨协议，也验证修改源文件、旧目标或暂存前缀后拒绝继续。`--quick` 可跳过中断与重启部分。

## 本机流量核对

Windows Release，服务端开启 gRPC，网络线程数为 3。每次用独立的原生客户端进程，通过本机 CONNECT 代理统计上传与下载连接的双向 TLS 字节，含登录、握手、能力查询和回执，不含 CONNECT 外层和独立短请求。计时从启动客户端到退出，含本地任务处理，结束后另行重读目标并核对回执与 SHA-256。另一路每次新建 HTTPS 连接查询能力，收到响应后等待 25 ms 再发下一条。

### 头部插入 1 B

32 MiB 随机旧文件，每次恢复旧版本后再更新。按方向分别预热普通续传和差异模式，各协议轮换 4 轮。流量与耗时取各自中位数，短请求汇总为最近秩分位数。

| 方向 | 模式 | TLS 总量 B | 耗时 s | 短请求数 | P95 / P99 ms |
| --- | --- | ---: | ---: | ---: | ---: |
| 上传 HTTPS | 普通 | 33,623,567 | 1.212 | 168 | 20.18 / 31.36 |
| 上传 HTTPS | 差异 | 65,851 | 0.440 | 59 | 35.40 / 38.23 |
| 上传 gRPC | 普通 | 33,628,170 | 1.550 | 188 | 23.48 / 147.90 |
| 上传 gRPC | 差异 | 43,047 | 0.587 | 64 | 148.54 / 173.50 |
| 下载 HTTPS | 普通 | 33,610,376 | 1.959 | 259 | 22.48 / 27.88 |
| 下载 HTTPS | 差异 | 40,473 | 0.473 | 65 | 31.55 / 39.63 |
| 下载 gRPC | 普通 | 33,621,990 | 1.072 | 147 | 27.32 / 128.90 |
| 下载 gRPC | 差异 | 31,734 | 0.610 | 63 | 107.00 / 146.97 |

1 GiB 旧文件的头部插入样本只传 1 B 新正文。每轮原始签名 589,824 B，分 4 页生成。HTTPS 上传以十六进制返回签名，每个指令头 16 B，按 256 KiB 消息与 8 MiB 检查点切分后共 4,098 个指令头。下载计划含 32 B 摘要和两条指令，共 64 B。gRPC 的消息封装计入总流量。

| 方向 | TLS 总量 B | 耗时 s | 逻辑 MiB/s | 客户端 / 服务端 CPU 秒 | 客户端 / 服务端峰值工作集 MiB | 短请求数 | P95 / P99 ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 上传 HTTPS | 1,476,788 | 7.20 | 142.2 | 3.44 / 183.36 | 46.4 / 73.9 | 228 | 5.40 / 44.59 |
| 上传 gRPC | 933,516 | 7.95 | 128.7 | 5.17 / 207.89 | 63.5 / 79.3 | 276 | 4.07 / 4.86 |
| 下载 HTTPS | 612,638 | 5.24 | 195.6 | 8.06 / 97.64 | 35.7 / 79.0 | 159 | 20.64 / 78.07 |
| 下载 gRPC | 604,209 | 4.93 | 207.8 | 8.72 / 89.12 | 51.3 / 86.1 | 151 | 8.75 / 122.51 |

CPU 为进程所有线程累计，服务端含探测请求。工作集取采样峰值。大文件各组合只测一次，未隔离主机负载。服务端累计 CPU 很高，短请求存在长尾。此处只确认数据正确性和流量规模，协议间的耗时差异需要独立复测。

### 变化分布与恢复

前 3 项替换连续前缀。零散修改为每 MiB 改 1 B。表内均为单次双向 TLS 总量，单位 MiB。

| 新旧版本差异 | 上传 HTTPS | 上传 gRPC | 下载 HTTPS | 下载 gRPC |
| --- | ---: | ---: | ---: | ---: |
| 256 MiB 改 1% | 2.93 | 2.80 | 2.73 | 2.72 |
| 256 MiB 改 10% | 26.02 | 25.89 | 25.82 | 25.82 |
| 256 MiB 改 50% | 128.54 | 128.42 | 128.33 | 128.37 |
| 1 GiB 追加 1 MiB + 377 B | 2.41 | 1.89 | 1.59 | 1.58 |
| 1 GiB 零散修改 | 65.51 | 65.03 | 1,025.99 | 1,026.31 |
| 1 GiB 全部替换 | 1,026.76 | 1,026.38 | 1,025.96 | 1,026.29 |

零散修改时，上传发送 64 MiB 新内容。下载变化范围超过 256 个，按策略回退到全量。两个方向在版本完全无关时均全量传输，且已经发生扫描和签名成本。HTTPS 零散下载首轮有一次独立短请求因 Windows 端口占用（10048）中止，正文和摘要正确。该格采用同条件单独复测值。

中断样本同样在 1 GiB 旧文件头部插入 1 B。客户端报告至少确认 512 MiB 后终止进程，确认旧文件未变，再用同一协议恢复。下表只统计恢复命令，包含前缀核验、重新规划和最终发布。

| 方向 | 恢复耗时 s | 恢复 TLS 流量 B |
| --- | ---: | ---: |
| 上传 HTTPS | 5.41 | 1,340,467 |
| 上传 gRPC | 5.58 | 770,226 |
| 下载 HTTPS | 3.91 | 606,953 |
| 下载 gRPC | 3.87 | 603,349 |

1 GiB 移位样本仍需完整重建。下表为 Windows 进程 I/O 计数差值，单位 MiB，包含任务记录等附加开销，无法据此推算物理磁盘读写量。

| 方向 | 客户端读 / 写 | 服务端读 / 写 |
| --- | ---: | ---: |
| 上传 HTTPS | 2048.0 / 0.0 | 2048.0 / 1028.3 |
| 上传 gRPC | 2048.0 / 0.0 | 2048.0 / 1028.2 |
| 下载 HTTPS | 2048.1 / 1028.3 | 1024.0 / 0.0 |
| 下载 gRPC | 2048.1 / 1028.3 | 1024.0 / 0.0 |
