# 原生批量压缩下载

原生归档下载及直链解包可指定 `--limit-rate`，按接收的归档正文控制速率。详见[传输限速与并发控制](transfer-limits.md)。

要让服务器从 HTTP(S) 直链下载并解包，或解包服务器上的归档，可在网页「下载并解压」提交[后台任务](transfer-tasks.md)。本文的原生命令在客户端保存或解包。

使用 `netdisk download --archive` 将一组远端文件和目录保存为**一个本地归档文件**。服务端边读取边压缩，客户端直接写入目标目录中的暂存文件。服务端无需先生成完整归档。默认只保存归档。需要直接解包时加上 [`--extract`](#下载并解包)。

## 使用示例

默认通过 HTTPS 下载，生成 `E:\收件\files.zip`。

```powershell
netdisk download --server https://localhost:8443 --username user --archive --source "D:\资料\项目" --source "D:\资料\说明.txt" --destination "E:\收件"
```

通过 gRPC 下载相同内容，生成 `E:\收件\backup.tar.zst`。

```powershell
netdisk download --server https://localhost:8443 --username user --protocol grpc --grpc-port 8444 --archive --method zstd --level 4 --name backup --source "D:\资料\项目" --source "D:\资料\说明.txt" --destination "E:\收件"
```

两种协议均通过 `--server` 指定的 HTTPS 服务登录。普通用户和管理员拥有与普通下载一致的访问权限。gRPC 需要启用对应的构建选项和服务端监听。密码输入和证书信任设置见[原生普通文件下载](native-download.md)。

| 选项 | 行为 |
| --- | --- |
| `--archive` | 启用实时归档。省略时仍按普通文件逐个下载。 |
| `--source` | 指定一个远端绝对路径，可重复使用。文件和目录可以混选。 |
| `--relative-to` | 指定远端基目录，保留每个选中项相对该目录的路径。可配合 `--extract` 使用，仅适用于网盘归档。 |
| `--destination` | 指定本地目录。请与本机下载任务库目录分开。 |
| `--name` | 归档基础名称，默认 `files`。只接受单个名称，不带目录。客户端自动追加所选格式的扩展名。 |
| `--method` | 默认 `zip`。`tar` 表示仅打包，`zstd` 生成 `.tar.zst`。 |
| `--codec` | 选择归档方法支持的编码器。例如 `--method zip --codec store`。 |
| `--level` | 使用该方法和编码器支持的整数等级。省略时使用配置的默认值。 |
| `--on-conflict` | 仅 `--archive --extract` 支持。可选 `error`（默认）、`overwrite`、`skip`、`skip-identical` 或 `overwrite-if-different`，与 `--confirmed` 互斥。 |
| `--confirmed` | 允许在接收及校验成功后替换同名普通文件。默认拒绝重名。 |
| `--sha256` | 预期的完整归档字节流 SHA-256，64 位十六进制。多个源也只指定一个值。 |

可选配置与服务端能力查询的 `download` 列表一致。文件排列顺序、修改时间、压缩选项等都会影响归档摘要。校验两次生成的归档是否包含相同文件时，建议分别解包并比较目录结构和每个文件的 SHA-256。

## 保留目录结构

例如，两个项目各有一份 `报告.pdf`，可将共同的上级目录指定为基目录。

```powershell
netdisk download --server https://localhost:8443 --username user --archive --relative-to "D:\资料" --source "D:\资料\项目A\报告.pdf" --source "D:\资料\项目B\报告.pdf" --destination "E:\收件"
```

归档中会有 `项目A/报告.pdf` 和 `项目B/报告.pdf`。加上 `--protocol grpc --grpc-port 8444` 可使用相同布局从 gRPC 下载。加上 `--extract` 可将这两个相对路径直接还原到本地目录。省略 `--relative-to` 时沿用原有顶层布局。

- 基目录须是服务端存在的绝对目录。每个源都须是其下级的绝对路径。不能选基目录本身、其他盘符、同前缀的相邻目录或带 `..` 的路径。Windows 支持混用两种路径分隔符。
- 选中文件只打包该文件。选中目录包含完整可归档子树和空目录。重复选择同一项只归档一次。同时选中父目录及其子项会被拒绝，调整选择后重试。
- 默认显式路径不得经过符号链接、Windows 联接点等重解析点或受保护的暂存路径。遍历目录时跳过这些项目。准备及传输时会检查来源，文件系统仍可能在遍历时发生变化。
- 新客户端先查服务端能力，再核对响应声明。缺少相应能力或声明时会失败，保留原目标。可手动去掉该选项使用旧布局，此时需自行处理同名冲突。HTTP(S) 直链的归档结构由来源决定，不接受 `--relative-to`。

相同的目录选择规则也用于[原生归档上传](native-archive-upload.md#保留目录结构)及[服务器间推送和拉取](transfer-tasks.md#保留目录结构)。`--relative-to` 总是指读取原始文件的一端。

网盘打包支持可选的[文件链接保留](archive-links.md)。开启后可以显式选择文件软链接及其目标，仍不接受路径中间的链接。直链模式始终拒绝链接条目。

## 保存归档时的文件选择与结束条件

- 默认布局下，每个选中目录保留顶层名称，包括其下的空目录。相同顶层名称指向同一来源时只打包一次，指向不同来源时拒绝请求。Windows 顶层名称比较忽略大小写。
- 任一选中的顶层路径不存在、类型不支持或无权访问时，整个请求失败。目录遍历沿用现有归档规则，排除归档临时目录和受保护的暂存文件。实时遍历不创建文件系统快照。
- 标准错误流的进度 JSON 包含 `received` 和 `bytesPerSecond`，`size` 为 `null`，不显示预计完成时间。标准输出成功后给出一行 JSON，含 `state`、`protocol`、`sources`、`path`、`method`、`codec`、`level`、`fileSize` 和 `sha256`。`fileSize` 为归档总字节数的十进制字符串。
- 只有收到完整响应、可选摘要匹配并成功同步文件后，客户端才在目标目录发布归档。正常取消、传输失败和写入失败会清理本次暂存文件。强制结束进程或断电可能遗留 `.netdisk-download-*.part`，请先确认文件归属再清理。
- 登录令牌有效期为两小时。服务端在收到每次 HTTPS 请求或 gRPC 调用时鉴权。已通过鉴权的归档下载可以跨过令牌到期时间，原生客户端不设归档传输总时限。过期后重新发起请求需要重新登录。
- 按 Ctrl+C 取消。断连、服务停机或读写失败仍可能中断传输。归档流没有稳定的续传偏移，`--resume-mode auto` 和 `off` 均为一次性下载。只保存归档时 `required` 会报错。这类下载不写入 `downloads.db`，不支持 `list`、`status`、`resume` 或 `abort`。重试请重新执行完整命令。

## 下载并解包

本地解包支持[同名文件处理](native-archive-upload.md#同名文件处理)，包括从网盘通过 HTTPS 或 gRPC 下载，以及从 HTTP(S) 直链下载。由本地接收端决定是否跳过，无需源服务器识别此选项。仅保存压缩包、普通单文件下载和网页直链解包沿用原有行为。

```powershell
netdisk download --archive --extract --source "https://example.org/data.tar.zst" --destination "D:\资料" --on-conflict skip
```

选择 `--on-conflict skip-identical` 可在本地发现内容不同时停止。使用 `--on-conflict overwrite-if-different` 只替换不同的普通文件。两种模式均保留相同的文件并新建缺失项，成功时返回 `skipped`、`created` 和 `replaced`。比较进度中的 `comparedBytes` 是目标正文参与比较的字节数，不含前缀复制时的重读。从网盘下载并解包时，可用 [`--preflight --compare-content`](archive-preflight.md#内容预检) 核对远端文件与本地目标。去掉两个开关才会下载。直链和保存归档不支持内容预检。

即使全部跳过也要读完整个响应。有可信的归档摘要时建议加 `--sha256`。未提供预期摘要时，计算出的摘要仅供事后核对。成功结果中 `skipped.files` 和 `skipped.bytes` 是本地保留的文件数和对应的源正文大小。

### 从网盘下载

采用 tar 系列格式并按内容比较时，可在正式传输中显式启用 [`--incremental` 文件级增量传输](archive-incremental.md)。复用的文件不进入归档，单独计入 `incremental.reused`。以下完整归档行为适用于未启用该选项时。

```powershell
netdisk download --archive --extract --server https://localhost:8443 --username user --protocol grpc --grpc-port 8444 --method zstd --source "D:\资料\项目" --source "D:\资料\说明.txt" --destination "E:\收件"
```

去掉 `--protocol grpc --grpc-port 8444` 即使用 HTTPS。一次请求选中的全部网盘路径生成同一份归档，客户端在本地解包，保留顶层目录和空目录。两种协议沿用现有登录、能力、归档配置和结束条件。解包时不能指定 `--name`。网盘直接解包可显式选择[按完整文件续传](archive-resume.md)。

### 从 HTTP(S) 直链下载

```powershell
netdisk download --archive --extract --source "https://example.org/download?id=42" --source "http://localhost:8080/files/data.tar.gz" --destination "E:\收件"
```

每个链接必须能通过 GET 直接返回归档内容。多个链接按命令行顺序解到同一目录。任一失败时停止后续任务，先前成功的归档及其回执保留。单个链接可以用 `--sha256` 校验完整归档。多个链接不能共用一个摘要。

- 直链不经过网盘登录，不发送网盘账号、Token 或 Cookie。不要混用远端文件路径、登录选项、gRPC 或压缩参数。URL 中不能包含用户名和密码。支持带查询参数的签名链接，片段不会发给服务器。进度和回执使用序号，命令行历史仍可能保存链接。
- 原生客户端直接连接目标，HTTPS 验证证书。支持相对和绝对重定向，跟随 301、302、303、307、308 最多 10 次，每次重新检查协议与地址。允许 HTTP 和 HTTPS 之间跳转。需要保密时请使用全程 HTTPS 的链接。
- 接受完整的定长正文、正常结束的分块正文或按连接关闭定界的正文。拒绝 206、带 `Content-Range` 的响应、未收齐的定长正文和缺少结束块的分块正文。不会把登录页或一般文本当作文件解出。

### 归档识别和网页兼容

网盘生成的归档仍按请求和服务端声明核对。直链和网页解包由 libarchive 根据内容识别，文件名后缀和 HTTP Content-Type 不决定格式。可识别 ZIP（含 ZIP64）、tar、7-Zip、RAR、RAR5、CAB、CPIO、ar、LHA、XAR 和 ISO9660，以及当前库支持的压缩过滤器。不会启用 raw 和 mtree。识别范围与网盘可以**生成**的 23 种配置分开维护。

原 Java 版生成的 ZIP64、普通 tar、gzip、bzip2、xz、Zstandard 压缩的 tar 均可通过直链解包。网络 tar 头按 UTF-8 解释文件名，保留中文。实际可读范围取决于所加载的 libarchive、压缩编码和输入是否需要随机访问。7-Zip 先写入私有临时文件再解包，其他直链采用流式读取。需要额外卷、密码或特定随机访问方式的归档可能无法解包。

网页仍通过 `POST /service/util/downloadAndExtract` 提交 `URL`、`outPath`、`sessionID`，沿用原有代理和 WebSocket 进度。网页任务由运行服务的程序写入其所在机器，沿用原有覆盖和失败处理规则。命令行写入运行客户端的机器。以下暂存和发布规则适用于原生客户端。

### 原生客户端如何处理失败

- 解包工作线程通过 256 KiB 有界缓冲接收正文。需要落盘的文件先写入目标目录下的独立暂存文件，默认拒绝重名。`--confirmed` 或 `--on-conflict overwrite` 允许替换已有普通文件，`--on-conflict overwrite-if-different` 只替换内容不同的普通文件。拒绝绝对路径、上级跳转、未经协商的链接、特殊条目、重复路径和受保护的任务目录。最多 100 万个条目、64 MiB 累计路径存储，归档和解包数据各限 1 TiB。
- 即使解包器已读到归档结尾，客户端仍读取剩余正文，并把填充和尾部数据计入 SHA-256。等到传输正常结束、解包成功、可选摘要匹配后才开始发布。未指定预期摘要时仍会计算并返回实际值。
- 发布前预检全部文件，发布时再次核对原目标及暂存文件身份。按文件逐一发布。若发布中途失败，`Partial archive publication: N` 表示已发布 N 个文件，已发布文件不会回滚。取消或错误会清理尚未发布的暂存文件，创建过的目录可能保留。重试前请检查目标目录。
- 按 Ctrl+C 可取消。没有固定的正文传输总时限，不创建 `downloads.db`。标准错误流按阶段报告 `receiving`、`extracting`、`verifying`、`publishing`，包括 `archiveBytes`、`extractedBytes`、`currentFile`、`filesStarted`，未知总量以 `size: null` 表示。
- 每个成功的归档在标准输出写一行 JSON。`state` 为 `EXTRACTED`，`sourceIndex` 从 1 开始。`protocol` 对网盘为 `http` 或 `grpc`，对直链为初始 URL 的协议。`path` 是解包目录，`format` 和 `filter` 取自 libarchive。`archiveSize`、`extractedSize`、`fileCount`、`directoryCount` 为十进制字符串。仅在指定预期摘要且与 `sha256` 匹配时，`sha256Verified` 为真。

## 兼容性测试

[相对路径测试](../tests/archive_tree.py) 会核对同名文件、空目录、来源范围、选择冲突、请求上限和实际解包。可选的 `--previous` 指向不支持目录布局的旧版程序，双向验证兼容性。

```powershell
python -B tests/archive_tree.py build/p31/ON/tools/netdisk/netdisk.exe --grpc --previous build/p30/ON/tools/netdisk/netdisk.exe
python -B tests/native_archive_download.py build/p31/ON/tools/netdisk/netdisk.exe bsdtar.exe --grpc --signals
```

[下载并解包测试](../tests/native_archive_extract.py) 使用本机 HTTP、HTTPS 和可选的 gRPC 服务。关闭 gRPC 的构建去掉 `--grpc`，没有控制台时去掉 `--signals`。

```powershell
python -B tests/native_archive_extract.py build/grpc-functional/tools/netdisk/netdisk.exe /path/to/bsdtar.exe --grpc --signals
```

- 设置 `NETDISK_JAVA_CLASSPATH` 指向本机 Commons Compress、Commons IO、Commons Lang、XZ 和 zstd-jni 的 JAR，使用支持源码运行的 JDK 运行 [Java 兼容样本生成器](../tests/LegacyDownloadArchive.java)。测试将生成的字节通过回环 HTTP 分别交给原生客户端和网页接口，核对文件名及内容。无需启动 Java 服务。
- 用 `--libarchive-tests /path/to/libarchive/libarchive/test` 增测 RAR、RAR5、CAB 和普通 LH5 样本。可另加 `--lha-amiga` 检查带 Amiga 属性的 LHA，部分旧版运行库无法识别该变体。

## 双协议接口

HTTPS 通过 `GET /service/capabilities` 的 `downloadArchive` 判断是否支持新接口。使用登录后的 `username` 和 `Token` 请求头，向 `POST /service/file/download/archive` 提交 JSON，正文上限为 1 MiB。

```json
{
  "paths": ["D:\\资料\\项目", "D:\\资料\\说明.txt"],
  "method": "zstd",
  "codec": "",
  "level": 4
}
```

默认布局的 `paths` 为非空字符串数组，其他字段可省略。相对布局要求 HTTPS 能力 `archiveTree.version` 或 gRPC 能力 `archive_tree.version` 为 1。请求用 `tree` 替代顶层 `paths`，其余压缩选项不变。

```json
{
  "tree": {
    "basePath": "D:/资料",
    "paths": ["D:/资料/项目A/报告.pdf", "D:/资料/项目B/报告.pdf"]
  },
  "method": "zip",
  "level": 9
}
```

对应的 Protobuf 字段为 `DownloadArchiveRequest.tree.base_path` 和 `tree.paths`，顶层 `paths` 必须留空。服务端从基目录和源路径计算条目名。相对布局的显式选择最多 10,000 项，去重前计数。请求最大 1 MiB，分别按 UTF-8 JSON 正文及序列化的 Protobuf 消息计算。能力字段为 `maxSelections`、`maxRequestBytes`，gRPC 对应 `max_selections`、`max_request_bytes`。成功时 HTTPS 响应包含 `Netdisk-Archive-Layout: relative`，gRPC 首条消息的 `ArchiveHeader.relative_paths` 为真。

HTTP/1.1 返回 200 和分块正文。`Netdisk-Archive-Method`、`Netdisk-Archive-Codec`、`Netdisk-Archive-Level` 标明实际选项。仅当收到正常结束块才表示归档生成完成。请勿发送 Range。现有网页 GET 接口及 `batchDownloadArchive` 能力仍保留，旧接口允许跳过缺失路径或生成空包。

gRPC 通过 `GetCapabilitiesResponse.download_archive` 判断支持情况，使用 Bearer 凭据调用 [Transfer.DownloadArchive](../proto/netdisk/transfer/v1/transfer.proto)。首条为 `ArchiveHeader`，其后每条为一个不超过 256 KiB 的非空 `DownloadChunk`。偏移从 0 开始连续计算，单位为归档字节。只有最终状态为 OK 才表示成功。

| 错误 | HTTPS | gRPC |
| --- | --- | --- |
| 未认证 | 401 | UNAUTHENTICATED |
| 无权限 | 403 | PERMISSION_DENIED |
| 非法参数 | 400 | INVALID_ARGUMENT |
| 源文件不存在 | 404 | NOT_FOUND |
| 归档路径冲突或父子重复选择 | 409 | ALREADY_EXISTS |
| 相对布局的选择数或请求大小超限 | 413 | RESOURCE_EXHAUSTED |
| 工作池已满 | 503 | RESOURCE_EXHAUSTED |

上述 HTTP 状态适用于响应开始之前。已发送响应头后发生归档错误时，服务器中断正文，客户端必须丢弃本次数据。

## 浏览器归档下载

在「文件管理」选择项目后点击「下载压缩包」。页面通过 `GET /service/capabilities` 的 `browserArchiveDownload` 判断能否使用以下流程。它只负责将现有归档流交给浏览器。原生 HTTPS 的 `POST /service/file/download/archive` 和 gRPC 的 `DownloadArchive` 仍一次调用完成，不需要领取票据。

1. 页面同源提交 `POST /service/file/download/archive/prepare`。请求头为 `username`、`Token` 和 `Content-Type: application/json`。正文与上面的原生 HTTPS 一致，包含 `paths` 或 `tree` 及可选的 `method`、`codec`、`level`。整个 UTF-8 正文最多 1 MiB。服务端在文件工作池检查配置、选中的顶层路径和同名冲突，此时还未开始打包。
2. 成功返回 `{"downloadId":"<32 位小写十六进制编号>","expiresIn":60}`。每个编号对应独立的签名 Cookie，使用 `Secure`、`HttpOnly`、`SameSite=Strict`，路径限于 `/service/file/download/archive/save`。两次请求的 `Origin` 都必须与 HTTPS 的 `Host` 一致。反向代理应保留外部主机名和端口，并将两次请求交给同一服务实例。
3. 页面用空表单提交 `POST /service/file/download/archive/save?id=<downloadId>`，由浏览器携带对应 Cookie。编号本身不能领取文件。服务端一次性取走清单，复查原登录会话、权限和路径，随后实时生成 `files` 加对应扩展名的附件。两步都不支持 Range。成功响应禁止缓存，发送附件时清除该 Cookie。

票据从签发开始有效 60 秒，每位用户最多 4 张，每个服务实例最多 64 张，未领取清单的 JSON 合计最多 32 MiB。清单仅存于内存。准备后取消或关闭页面可能留下尚未领取的票据，到期自动释放。服务停机时清空。准备不占用归档输出许可，也不在磁盘生成临时归档。

超过正文上限返回 413，等待领取的清单超限返回 429。凭据缺失、无效或登录失效返回 401。签名仍有效但编号已消费或已清理时返回 410。领取时源文件已消失等错误沿用上表的状态。领取失败或下载中断后需重新准备。开始传输后，票据和登录令牌到期均不限制本次传输时长。页面只提示已经发起，完成情况以浏览器下载管理器为准。

### 浏览器归档回归

使用本机 TLS 和临时目录，按实际构建目录和 `bsdtar` 路径调整命令。`--expiry` 会等待 62 秒，验证过期回收和已经开始的慢速下载。`--lifecycle` 使用测试服务器检查待领取票据和活动下载的停机行为。

```powershell
python -B tests/browser_archive.py build/p12/ON/tools/netdisk/netdisk.exe bsdtar.exe --grpc --expiry --lifecycle build/p12/ON/netdisk-server-test.exe
python -B tests/browser_archive.py build/p12/OFF/tools/netdisk/netdisk.exe bsdtar.exe
```

[文件页测试](native-files.md#回归测试) 还会让浏览器实际保存 1、2、100、1,000 和 10,000 项的 ZIP，检查文件清单、取消、超长请求、失效选择以及旧版能力响应。
