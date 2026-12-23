# 归档块级增量传输

`--delta` 适合两端已经有同一大文件、只插入或修改了一小段的情况。它包含[文件级增量](archive-incremental.md)的整文件比较。相同文件直接复用，符合条件的替换文件再比较内部数据块。即使在文件开头插入了一个字节，后面的块也能在新位置匹配。操作不会删除目标目录中多出的文件。

只在显式选择 `--on-conflict overwrite-if-different` 时启用。未指定增量选项仍走完整归档。单独使用 `--incremental` 保留版本 1 行为。签名和扫描会消耗磁盘带宽及 CPU，局域网、大量小文件或重新压缩后内容完全不同的文件未必适合块级比较。

## 使用

示例假设已信任服务端证书。私有证书可用 `--tls-ca-file`，代理和 TLS 握手分段选项与普通归档传输相同。

```powershell
netdisk upload --archive --server https://localhost:8443 --username user --source "D:\项目" --destination "E:\备份" --method zstd --on-conflict overwrite-if-different --delta
netdisk download --archive --extract --server https://localhost:8443 --username user --source "E:\备份\项目" --destination "D:\恢复" --method tar --on-conflict overwrite-if-different --delta --protocol grpc --grpc-port 8444
```

单个文件也用 `--archive`。下载必须直接解包，因为差异归档只有变化的数据和常规整文件，脱离接收端旧文件和计划不能独立还原。若只传普通文件且需要断点续传，可使用独立的[普通文件块级差异传输](file-delta.md)。任意 URL 下载不参与协商。

```powershell
netdisk task upload --server https://localhost:8443 --username user --peer https://peer.example:8443 --peer-username user --https-mode verified --source "D:\项目" --directory "E:\备份" --method tar --on-conflict overwrite-if-different --delta --wait
netdisk task extract --server https://localhost:8443 --username user --peer https://peer.example:8443 --peer-username user --peer-protocol grpc --peer-grpc-port 8444 --source "E:\备份\项目" --directory "D:\恢复" --method tar --on-conflict overwrite-if-different --delta --wait
```

网页在批量上传或下载并解包时，选择支持校验的网盘传输、tar 或其压缩变体、内容不同则覆盖，再选“块级增量传输”。由服务程序扫描、协商和传输，浏览器负责发起任务和显示进度。控制协议和对端数据协议可分别选择 HTTPS 或 gRPC。服务器间 HTTPS 上传需要校验模式。

- 两端必须支持该扩展。仅支持文件级增量的旧端会在发送归档正文前报错。需要兼容时明确改用 `--incremental` 或完整传输。Java 兼容模式不能使用块级增量。
- 支持 `--relative-to`。不能同时使用链接保留、指定归档 SHA-256 或 `--compare-content`。加 [`--preflight`](delta-preflight.md) 可只计算块复用量、正文和暂存空间。
- 只复用同一相对路径的普通文件。新文件整份传输，同名但类型冲突时停止。空目录仍会创建。不会从其他文件、其他任务或历史版本中寻找可复用块。

## 逐文件决策

1. 先走文件级比较。同名同长度的非空文件比较 SHA-256，相同则直接复用。仅当需要替换且新旧大小均在 4 MiB 至 64 GiB 之间（含端点）才交换块签名。
2. 接收端按旧文件长度选择块大小。从 64 KiB 起按两倍增长，最多 1 MiB，使签名数不超过 65,536。每块发 4 字节 `rollsum32` 与 32 字节 SHA-256。最后一块可短于块长。
3. 发送端在新文件上滑动窗口。弱校验命中后再核对 SHA-256，确认后优先合并相邻的旧文件区间。旧文件短尾在新文件结尾尝试匹配。未匹配部分按新文件顺序记为原文字节。
4. 至少复用一块，且原文字节、原始签名和编码指令合计不超过新文件长度减去其十分之一（向下取整）时，才采用块复用。这个估算不包含压缩、Base64、协议及 TLS 开销。收益不足时，该文件仍按正常替换流程整份打包。
5. 单文件最多 131,072 条指令，候选窗口的强校验字节预算为新文件长度的 4 倍。计划累计为块指令预留的上限为 16 MiB。超过这些匹配预算时可回到整文件。版本 2 在首次计划记账时另计 16 MiB 工作空间，沿用单计划 64 MiB 和进程累计 256 MiB 的记账限制。硬限制超出、无效指令、文件版本变化或校验错误会中止传输。

## 协商与发布

两端继续发布文件级能力 `archiveIncremental` 版本 1。另用 HTTPS 的 `archiveDelta` 或 gRPC 的 `archive_delta` 声明块协议版本 1、所需计划版本 2、算法及方向。后台任务通过 `deltaDestination`（gRPC 为 `delta`）显式提交目录和策略。沿用现有鉴权、计划所有者、连续序号、租期和一次性票据。协议使用本项目的归档和回执语义，不能直接连接 rsync 服务。

- 复用 [open、step、seal、status、cancel](archive-incremental.md#交互与失败边界)，计划 `version=2`。完成清单和整文件决策后，按清单顺序用 `delta-probe` 请求旧文件签名，`signature` 传回索引、旧长度和签名页，`delta-plan` 传递指令页，`delta-confirm` 完成确认。计划摘要绑定版本、清单、决策、文件索引、旧长度、块大小、签名与指令内容。
- 每页原始数据至多 147,456 字节，即 4,096 条签名。HTTPS 使用 Base64，gRPC 使用 bytes。整数用大端序。指令流以新文件的 32 字节 SHA-256 开头，后接若干组 64 位偏移和 64 位非零长度。偏移全为 1 表示从归档顺序取原文，其余表示从本文件旧版本复制块对齐区间，允许到达旧文件短尾。放弃匹配时仅返回本次扫描读取字节数的十进制文本。
- 差异成员的 tar 长度等于原文长度，纯重排或删除整块时可为零。接收端验证复制范围、总长度、成员顺序和文件版本，边重建边计算新文件 SHA-256。完整正文和归档校验仍须通过。归档回执的 `archiveSize` 和归档摘要描述实际传输的归档。
- 在目标侧暂存完整新文件，不原地覆盖旧文件，不额外生成补丁文件。磁盘需容得下待发布的新文件。失败清理未发布的暂存内容。沿用逐文件发布，不能保证整个目录一起提交或回滚。断开后重新发起会生成新计划。丢失回执时先核实已有结果。
- WSS 复用任务通知，活动阶段可带 `deltaPhase`。签名、指令和未完成的计划仅保留在内存。启用 SQLite 后，回执和任务历史分别通过 `archive_receipt_delta` 和 `transfer_task_delta` 保存统计。旧记录保持原样。

## 读取统计

`incremental.selected`、`reused`、`transferred` 继续表示逻辑文件和字节，整文件复用计入 `reused`，块级重建的文件按完整新长度计入 `transferred`。`sourceRead` 和 `destinationRead` 包含整文件比对和额外的块扫描，不含打包、重建等后续 I/O。

| `incremental.delta` 字段 | 含义 |
| --- | --- |
| `patchedFiles` | 使用块复用重建的文件数 |
| `reusedBlocks`、`reusedBytes` | 从旧文件复制的块数和字节数，含重复使用 |
| `literalBytes` | 块级重建文件所需的原文字节，不含整份发送的文件 |
| `signatureBytes`、`instructionBytes` | 原始签名与采用的指令流大小，均不含协议封装 |
| `fallbackFiles` | 已尝试匹配又改为整份发送的文件数，不含过小、新建等未尝试的文件 |

## 本机验证记录

Windows Release，原生客户端经本机 HTTP CONNECT 代理向网盘上传未压缩 tar。旧文件为随机字节，新文件在头部插入 1 B。每次都恢复同一个旧版本，计时包括启动客户端、登录、协商、传输和结束，计时后独立校验目标 SHA-256。双向流量为代理隧道转发的字节总数，包含 TLS 握手、控制请求和回执，不包含 CONNECT 协商、TCP/IP 头和独立探测流量。归档正文仅占其中一部分。

32 MiB 每种方式预热一次，随后交替先后测三次，表中为中位数。1 GiB 每协议仅测一次块级传输。CPU 秒为各进程所有线程累计，含服务端处理探测请求的成本。工作集为进程采样峰值，可能漏掉瞬时峰值。

| 旧文件 | 协议与模式 | tar 正文 B | 双向流量 B | 耗时 s | 客户端 / 服务端 CPU 秒 | 客户端 / 服务端工作集 MiB |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| 32 MiB | HTTPS 文件级 | 33,556,480 | 33,632,444 | 0.562 | 4.203 / 10.188 | 39.3 / 59.8 |
| 32 MiB | HTTPS 块级 | 2,048 | 59,578 | 0.303 | 3.812 / 3.547 | 37.9 / 60.3 |
| 32 MiB | gRPC 文件级 | 33,556,480 | 33,632,794 | 1.332 | 8.781 / 20.297 | 56.2 / 108.5 |
| 32 MiB | gRPC 块级 | 2,048 | 41,815 | 0.449 | 5.484 / 4.359 | 53.9 / 107.3 |
| 1 GiB | HTTPS 块级 | 2,048 | 825,358 | 3.530 | 3.516 / 89.250 | 38.0 / 105.4 |
| 1 GiB | gRPC 块级 | 2,048 | 616,491 | 3.418 | 7.969 / 78.312 | 55.9 / 106.9 |

1 GiB 样本共复用 16,384 个块，原文字节为 1 B，原始签名为 589,824 B，指令流为 64 B。接收端仍需读旧文件并写完整新文件。不要把 1 B 当成实际网络用量，或将逻辑文件大小除以耗时作为实测网络带宽。

传输过程中另起 HTTPS 连接请求 `/service/capabilities`，每次返回后等待 25 ms 再发下一次。下表合并各档计分轮的短请求，按最近秩计算。因传输用时不同，各档覆盖的请求数不同。

| 旧文件 | 协议与模式 | 请求数 | P95 ms | P99 ms |
| --- | --- | ---: | ---: | ---: |
| 32 MiB | HTTPS 文件级 | 69 | 8.82 | 17.96 |
| 32 MiB | HTTPS 块级 | 30 | 22.32 | 33.17 |
| 32 MiB | gRPC 文件级 | 121 | 9.34 | 154.37 |
| 32 MiB | gRPC 块级 | 31 | 169.85 | 174.78 |
| 1 GiB | HTTPS 块级 | 115 | 4.94 | 5.55 |
| 1 GiB | gRPC 块级 | 112 | 4.44 | 12.77 |

32 MiB 的块级混跑中有明显长停顿，尤其是 gRPC 传输时的 HTTPS 探测。样本少，主机负载未隔离，不能据此归因于匹配算法或宣称短请求性能稳定。该记录只验证特定改动下的流量收益和重建正确性，不外推到公网、并发或低速对端。

## 回归

```powershell
build/p43/ON/netdisk-delta-test.exe
python -B tests/archive_delta.py build/p43/ON/tools/netdisk/netdisk.exe --grpc --browser --previous build/p42/ON/tools/netdisk/netdisk.exe
python -B tests/archive_delta.py build/p43/OFF/tools/netdisk/netdisk.exe --previous build/p42/OFF/tools/netdisk/netdisk.exe
```

`--previous` 指定仅支持文件级增量的旧版本，可省略。`--browser` 使用项目现有的浏览器测试入口。常规回归使用临时目录，覆盖插入、删除、重排、短尾、整文件回退、混合目录、非法指令、错误正文、目标变化、取消、票据复用、代理、服务器间任务和重启后的查询。可选的 `--coverage` 另生成 1 GiB 的旧文件和头部插入 1 B 的新版本，验证四页签名、指令长度和最终文件 SHA-256。测试需要至少约 3 GiB 可用临时空间。
