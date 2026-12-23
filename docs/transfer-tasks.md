# 服务器后台传输任务

`task verify` 核实历史传输回执。如需重新读取当前文件，请使用[独立完整性核验](integrity-verification.md)。

创建网络任务可指定 `--limit-rate`，运行中可在任务中心或用 `netdisk task limit` 调整。详见[限速接口和版本检查](transfer-limits.md#后台任务)。

## 在网页上使用

1. 在「批量上传」输入目标服务器、目标账号、源路径和保存路径，或在「下载并解压」选择 HTTP(S) 直链、本机归档或远端网盘，填写来源和保存目录。源文件必须能由读取它的服务器访问。上传目录时由服务器负责遍历、压缩和发送。
2. 等网页显示「服务器已受理」后即可关闭页面。受理只代表任务已登记。首页或工作区的「后台任务」可以查看排队、运行和结束状态。上传及解包页也显示最近五条同类任务。
3. 可以按类型、状态筛选，展开「任务详情」查看完整编号、时间和处理量。显示「实时同步中」时，同一页面用一条 WSS 连接接收所有任务的变化，包括在其他设备启动的任务。连接中断时网页会定期查询 HTTPS 列表并尝试重连。连接仅支持单任务进度的旧服务器时，点击「查看实时进度」切换关注的任务。
4. 需要中止时点击「停止传输」并确认，等待最终状态。停止不会回滚已写入的文件。下载中断、解包失败或上传失败后，先检查目标目录中的完整及部分文件，再决定是否重新发起。

创建时可以填写「任务名称」，例如「家庭照片备份」。同一账号的其他设备可看到名称，使用 SQLite 时还会保存到数据库。**请勿在名称中填写密码、令牌或含授权信息的链接。** 名称留空时仍按任务类型显示，程序不会自动用路径、地址或文件名填充。

在「后台任务」中点「重命名」即可编辑。按 Enter 保存，Esc 取消，点「清除名称」恢复默认显示。其他设备抢先改名时，先核对最新名称，再决定是否基于它继续编辑。重命名使任务不再符合当前筛选时，编辑中的卡片会暂时保留，排除在「全选当前结果」之外。

在「后台任务」页可勾选多项或「全选当前结果」。没有勾选时，可停止当前筛选结果中的活动任务，或只隐藏成功记录。失败和已停止的记录需要明确选中才能隐藏。确认前请核对数量，选择范围不会自动纳入后来出现的任务。批量操作结束后页面会汇总各项结果。

「当前任务」默认排除已隐藏记录。要恢复显示，切到「已隐藏」并勾选记录，再点「恢复所选」。也可在「全部记录」中单独操作。隐藏影响同一账号的网页列表和近期任务，文件、回执、去重和历史配额保持不变。仍待核实的记录会保留在当前列表。旧服务器上只显示原有操作。

**只有同一账号可管理任务。** 普通用户和管理员均遵循此规则。[退出登录](session-management.md)会关闭关联进度连接，已受理的任务继续执行。在其他标签页或设备上登录同一账号即可重新查看。目标服务器仍然独立校验它收到的请求。

**默认使用内存历史。** 服务端关闭时停止受理并请求取消后台任务。需要在重启后查看历史时，可在执行任务的服务器启用 SQLite。结束记录最多保留 24 小时，每用户最多 100 条、每实例最多 1,000 条，超限先淘汰最早结束的记录。运行和等待中的任务不占历史配额。历史记录保留任务编号、类型、状态、时间、进度及错误码。远端拉取记录还会注明数据协议、覆盖选项及解包结果。上传记录还会注明数据协议，HTTPS 校验上传和 gRPC 上传另保留覆盖选项和已核实的回执或部分发布数量。进度可能包含归档内文件名。原始下载 URL、目标登录令牌和代理凭据不会放入历史记录或进度消息。

普通文件续传、浏览器保存文件、原生客户端本地任务和批量下载链接仍按各自的接口管理。后台归档任务不支持暂停后按归档字节偏移续传。

### 同名文件处理

采用 tar 系列格式并按内容比较时，可在正式传输中显式启用 [`--incremental` 文件级增量传输](archive-incremental.md)。复用的文件不进入归档，单独计入 `incremental.reused`。以下完整归档行为适用于未启用该选项时。

HTTPS 校验上传、gRPC 上传和远端网盘拉取的网页默认遇到重名就停止。可以选择全部覆盖、按路径跳过，或逐字节比较后「内容相同则跳过，不同则停止」「内容相同则跳过，不同则覆盖」。两种覆盖都需在提交前确认。取消确认不会发起任务。切换目标、来源或链接策略后，请重新核对选择。

原生 `task upload --https-mode verified`、`task upload --peer-protocol grpc` 及 `task extract --peer` 可附加 [`--on-conflict error|overwrite|skip|skip-identical|overwrite-if-different`](native-archive-upload.md#同名文件处理)。兼容上传、Java 模式、服务器本地归档或直链后台解包保持原行为。保留链接与按路径跳过、按内容比较均互斥。

控制端依据 `archiveConflicts` 中的 `backgroundPush` 和 `backgroundPull` 展示选项。跳过时使用 `skipExistingDestination` 代替顶层 `destination`，gRPC 对应 `skip_existing_destination`。执行推送还要求目标网盘支持跳过。拉取由当前网盘处理同名文件。预检不替代实际执行时的检查。

对网盘间校验上传及拉取解包，选定 `skip-identical` 或 `overwrite-if-different` 后，可在预检请求顶层传 `compareContent: true`，gRPC 对应 `compare_content`。命令行使用 [`--preflight --compare-content`](archive-preflight.md#内容预检)。两端都要支持该功能。网页只发起检查并显示结果。正式提交任务时须去掉预检参数。

已选择文件级或块级增量传输时，用 [`--preflight`](delta-preflight.md) 直接估算整文件和块复用量、预计正文及暂存空间。HTTPS 预检请求使用与正式任务相同的 `incrementalDestination` 或 `deltaDestination`，不要另加 `compareContent`。预检不创建任务，也不返回可用于正式传输的票据。

比较模式还需对应的 `skipIdentical` 或 `overwriteIfDifferent` 能力。以 `skipIdenticalDestination` 或 `overwriteIfDifferentDestination` 替代普通目标，gRPC 使用 `skip_identical_destination` 或 `overwrite_if_different_destination`。每次仅填写一个目标，条件覆盖不设置 `confirmed=true`。

按路径跳过和按内容比较的任务均带 `skipExisting: true`。拉取进度可包含 `skipping`，推送端在收到回执后得知实际跳过量。WSS 和状态查询沿用同一任务。成功时在原回执中查看 `skipped.files` 与 `skipped.bytes`，与源端过滤数量分开。启用 SQLite 时，`uploads.db` 用 `transfer_task_skips` 和 `archive_receipt_skips` 扩展对应记录，随主记录清理。比较任务另有 `conflictPolicy`，拉取过程中可见 `comparedBytes`。成功回执增加 `created` 与 `replaced`，失败原因与[原生归档上传](native-archive-upload.md#按内容比较)一致。状态查询、WSS 和重启后历史共用同一套含义。SQLite 通过 `transfer_task_comparisons` 和 `archive_receipt_comparisons` 保存比较策略与统计，未记录新字段的旧任务及回执仍按原语义读取。

### 保留文件软链接和硬链接

服务器间使用 HTTPS 校验上传、gRPC 上传或远端网盘拉取时，可按[文件链接保留](archive-links.md)配置接收端和任务。推送时由目标网盘恢复，拉取时由当前网盘恢复。网页任务详情和原生回执分别显示软、硬链接总数及改为副本的数量。任务历史和回执沿用各自的内存或 SQLite 设置，仅保存计数，不保存链接路径。兼容上传、Java 模式、直链和本地归档解包均不提供此选项。

## 任务历史与重启恢复

执行端启动时选择 `--task-history memory`（默认）或 `--task-history sqlite`。下例中的服务器同时担任执行端和接收端。两台服务器协作时，分别在发起任务的服务器开启 `--task-history sqlite`，在接收上传的服务器开启 [`--archive-receipts sqlite`](native-archive-upload.md#接收端持久化)。两项开关相互独立，均不要求开启普通文件续传。

```powershell
netdisk --database-path users.db --http-port 8443 --grpc-port 8444 `
    --tls-cert-chain server.pem --tls-private-key server-key.pem `
    --task-history sqlite --archive-receipts sqlite
```

SQLite 记录位于可执行文件同目录的 `uploads.db`，与用户库绑定。切回内存模式不会加载已有任务表。重新启用 SQLite 时仍按原到期时间筛选已结束的记录。数据库版本不支持、绑定不符或恢复失败会阻止启动。不要删除共享数据库来清除单个任务。

**重启不会重新执行任务。** 重新登录原账号后，在网页的「后台任务」或 `netdisk task list` 查看结果。正常停机尽量完成收尾，意外退出则按最后提交到数据库的阶段恢复。

| 最后保存的阶段 | 重启后的结果 | 操作建议 |
| --- | --- | --- |
| 受理事务尚未提交 | 没有该记录，任务尚未派发 | 先按原任务编号查询 |
| `ACCEPTED` | `STOPPED / SERVER_RESTARTED` | 尚未执行 |
| `EXECUTING`，下载解包、远端拉取或校验上传 | `STOPPED / SERVER_RESTARTED`，进度可能不完整 | 检查已解出的文件，停止不撤销已发布内容 |
| `EXECUTING`，HTTPS 兼容上传或 Java 上传 | `UNCERTAIN / RECEIPT_UNKNOWN`，进度可能不完整 | 到目标目录核对 |
| `COMMIT_READY`，HTTPS 校验上传或 gRPC 上传 | `UNCERTAIN / RECEIPT_UNKNOWN` | 此阶段先于最后的提交动作，接收端可能尚未收到提交。可核实时按[核实上传结果](#核实上传结果)操作 |
| `FINISHED` | 保留原结果、结束时间及到期时间 | 待核实的任务仍可按条件查询回执 |

意外中断且未写入终态的任务以恢复时刻作为结束时间。正在运行的进度保留在内存中，任务表只在受理、执行、校验上传提交前、结束和核实结果改变时写入。存储的信息包括计数、状态、回执和核实所需的目标指纹、数据端口及预期校验值。任务表不从传输参数保存文件名、目录、原始 URL、目标主机及用户名明文、密码、令牌、代理凭据或归档正文。自定义名称由用户提供，使用独立附表保存。请继续保护 `uploads.db`，同库其他功能可能记录文件路径。

HTTPS 能力中的 `taskHistory` 和 gRPC 的 `task_history` 返回 `persistent`、`retentionSeconds`、`maxPerUser`、`maxTotal`（gRPC 字段为下划线命名）。任务快照还提供以下信息。

| HTTPS | gRPC | 说明 |
| --- | --- | --- |
| `restored` | `restored` | 从上次实例的数据库恢复，与通过回执查询确认结果的 `receiptRecovered` 分开 |
| `progressIncomplete` | `progress_incomplete` | 中断前的进度可能未保存，零值不能证明没有传输或落盘 |
| `canVerify` | `can_verify` | 当前实例能否核实该待核实任务。旧服务未提供时客户端兼容原有判断 |

核实时重新提供原接收端和账号，使用新令牌和执行端当前的信任配置。关闭 gRPC 的构建可查看旧 gRPC 记录，但不能用 HTTPS 代替原 gRPC 数据通道查询回执。重新启用支持该数据协议的构建后可在保留期内再次核实。

受理登记失败时不启动传输，写入提交前的检查点失败时不发送最终提交。若最终结果无法写入，当前实例显示 `UNCERTAIN / HISTORY_UNAVAILABLE` 并停止受理新任务。请检查磁盘与数据库，解决问题后重启，按恢复结果核实目标，避免重复覆盖。

## 原生客户端

使用 `netdisk task` 管理服务器上的后台任务。执行命令的计算机只收发控制请求和进度，关闭终端后可以在网页或其他设备上使用同一账号接手。若要上传当前计算机中的文件，使用 [本机归档上传](native-archive-upload.md)。若要把归档解到当前计算机，使用 [本机下载并解包](native-archive-download.md)。

### 创建任务

以下 PowerShell 示例中，`source.example.com` 是执行任务的网盘，`backup.example.com` 是接收网盘。每次运行时按提示输入执行端密码，上传还需要接收端密码。

```powershell
$server = @('--server', 'https://source.example.com:8443', '--username', 'user')
$json = netdisk task upload @server --peer https://backup.example.com:8443 `
    --peer-username receiver --source "D:\照片" --source "D:\清单.txt" `
    --directory "E:\备份" --method zstd --level 4
if ($LASTEXITCODE -ne 0) { throw '未能确认任务已受理，请检查任务编号' }
$id = ($json | ConvertFrom-Json).taskId
netdisk task status @server --task $id
```

- `--source` 可重复，指执行端的绝对路径。`--directory` 指接收端的绝对目录。不要将同机接收目录放入源目录树。默认使用旧版 HTTPS 批量接收，可能覆盖同名文件，请事先核对目标位置。
- 默认 ZIP Deflate。使用 `--method`、`--codec`、`--level` 选择压缩配置。客户端核对执行端的能力。校验上传由执行端核对接收端的能力，自动检测模式由客户端和执行端分别查询，原 Java 版模式跳过接收端能力查询。未指定等级时采用本版对应配置的默认值。旧版接收端只选 ZIP Deflate、tar、xz、zstd、gzip 或 bzip2。执行端必须支持后台任务，不会回退到旧同步接口。
- 默认受理后返回。使用 `--wait` 等待终态。启动前会向标准错误流写入 `submitting` 和随机任务编号。若回执不完整或连接中断，客户端会尝试按原编号查询一次，不重新提交。主动中断时请自行检查编号。记录已丢失时还需要核对目标文件。

让执行端从公共直链下载并解包，或直接解包执行端已有的文件。两种方式的保存目录都在执行端。

```powershell
netdisk task extract @server --source "https://example.com/releases/data.tar.zst" `
    --directory "D:\导入" --wait
netdisk task extract @server --source "D:\归档\备份.7z" --directory "D:\恢复"
```

如果 URL 包含签名或临时参数，请用 `--source-stdin` 代替 `--source`，避免写入命令行或历史记录。该选项只适用于解包任务。

### 保留目录结构

假设只需要 `D:\资料\甲\报告.pdf` 和 `D:\资料\乙\报告.pdf`，在源端指定 `D:\资料` 为基目录。两种方向都会在接收端创建 `E:\备份\甲\报告.pdf` 和 `E:\备份\乙\报告.pdf`。未选择的同级文件不会传输。

| 操作 | 基目录和源文件所在机器 | 保存目录所在机器 |
| --- | --- | --- |
| `netdisk upload --archive` | 运行命令的计算机 | `--server` |
| `netdisk task upload` | `--server` | `--peer` |
| `netdisk task extract --peer` | `--peer` | `--server` |

从源端推送时，显式选用 HTTPS 校验上传。

```powershell
netdisk task upload --server https://source.example.com:8443 --username sender `
    --peer https://backup.example.com:8443 --peer-username receiver `
    --https-mode verified --relative-to 'D:\资料' --source 'D:\资料\甲\报告.pdf' `
    --source 'D:\资料\乙\报告.pdf' --directory 'E:\备份' --wait
```

也可以在接收端从源网盘拉取，下面的命令使用 gRPC 传输数据。

```powershell
netdisk task extract --server https://backup.example.com:8443 --username receiver `
    --peer https://source.example.com:8443 --peer-username sender `
    --peer-protocol grpc --peer-grpc-port 8444 --relative-to 'D:\资料' `
    --source 'D:\资料\甲\报告.pdf' --source 'D:\资料\乙\报告.pdf' --directory 'E:\备份' --wait
```

网页中勾选「保留目录结构」，输入源端基目录和源路径，每行一项。分号可用于文件名。页面预览前 20 项，实际路径由源端校验。未勾选时沿用原有布局和输入方式。选择目录会包含整个可归档子树和空目录。单独选择文件时只创建必要的上级目录。

- 后台任务使用绝对路径。显式选择最多 10,000 项，去重前计数。基目录必须存在，不能选中基目录本身、基目录外的路径、带 `..` 的路径或重叠的父子项。链接及保留路径规则与[原生上传](native-archive-upload.md#保留目录结构)一致。
- 执行端须支持相对路径任务。推送由执行端构造归档，目标只需支持所选校验上传。拉取还要求源网盘支持[相对路径下载](native-archive-download.md#保留目录结构)并在响应中确认。能力不足时停止，避免无提示地改用顶层布局。
- 旧版 HTTPS 上传、Java 兼容上传、本机归档解包和直链下载不接受该选项。默认不覆盖。若仅需传输客户端所在机器的文件，请用 `upload --archive`。

### 服务器间 HTTPS 校验上传

从拥有源文件的网盘发起推送，发送端实时压缩并增量计算归档 SHA-256，接收端流式解包到暂存文件。双方都可以关闭 gRPC 构建。浏览器或 CLI 必须能登录两台服务器，发送端需要能用 HTTPS 直接访问接收端。自签名证书请参照[两台网盘互传](local-tls.md#两台网盘互传)。

```powershell
netdisk task upload --server https://source.example.com:8443 --username sender `
    --peer https://backup.example.com:8443 --peer-username receiver `
    --https-mode verified --source 'D:\照片' --source 'D:\文档' `
    --directory 'E:\备份' --method zstd --level 4 --wait
```

| 上传方式 | 命令行选项 | 同名文件 | 代理 |
| --- | --- | --- | --- |
| HTTPS 校验上传 | `--https-mode verified` | 默认拒绝，显式 `--confirmed` 可覆盖 | 直连、HTTP CONNECT、SOCKS5 |
| gRPC | `--peer-protocol grpc --peer-grpc-port 8444` | 默认拒绝，显式 `--confirmed` 可覆盖 | 直连、HTTP CONNECT、SOCKS5 |
| HTTPS 兼容上传 | `--https-mode legacy` 或省略数据传输选项 | 可能覆盖，不接受 `--confirmed` | 支持 |
| [HTTPS 原 Java 版](#向原-java-版上传) | `--https-mode java` | 可能覆盖，不接受 `--confirmed` | 支持 |

- 网页在发送端具备校验上传能力时默认选中「HTTPS（完整性校验，推荐）」。目标为原 Java 版时，请手动选择「HTTPS（原 Java 版）」。保存过代理设置的用户需先关闭代理才能使用直连。勾选覆盖后提交还需再次确认。
- 自动检测模式仍会访问 `GET /service/capabilities`。原 Java 版可能对这个未实现的接口返回 `401`。自动检测和校验上传都保留权限错误，不会自动切换到 Java 模式。
- `--https-mode` 只适用于 `task upload` 的 HTTPS 数据连接。可另加 `--protocol grpc --grpc-port 8444` 用 gRPC 管理任务。协议、能力或证书验证失败均不会自动更换传输方式。
- 使用 HTTPS 校验上传时，发送端取得上传许可后再向接收端查询能力，收到 `100 Continue` 才开始发送归档。已鉴权的正文没有总时限，排队时令牌过期会导致新请求被拒绝。归档不支持断点续传。
- HTTPS 校验上传的接收端先校验完整归档，再逐文件发布。发布前失败会清理暂存文件，可能留下新建目录。整批发布可能部分完成。发送端核对摘要、归档字节、解包字节、文件数和目录数，全部吻合才标记成功。回执丢失时按下文核实结果。

### 向原 Java 版上传

将执行端更新至支持 Java 模式的 C++ 网盘。在「批量上传」中选择「HTTPS（原 Java 版）」，或在命令行显式使用 `--https-mode java`。建议先选空目录，避免覆盖已有文件。

```powershell
netdisk task upload --server https://source.example.com:8443 --username sender `
    --peer https://java.example.com:8443 --peer-username receiver `
    --https-mode java --source 'D:\照片' --directory 'E:\备份' --method zip --wait
```

登录成功后，执行端将归档发往 `POST /service/file/batchUploadFiles`。仅跳过对接收端的能力查询，沿用 HTTPS 信任配置和目标账号的令牌鉴权。可选 ZIP Deflate、tar、xz、zstd、gzip 或 bzip2。网页只显示这六种格式中发送端支持的配置。

Java 模式以发送完成和目标返回 HTTP 200 判断成功。接收端不提供新版的 SHA-256 回执。任务中断、响应丢失或解包失败时，请检查目标文件再决定是否重新发送。

### 服务器间 gRPC 批量上传

网页在「批量上传」中选择「服务器间传输协议」。主机地址仍填接收端的 HTTPS 登录地址，另填同一主机的 gRPC 端口。网页只负责登录、提交任务和观察进度。选择 gRPC 后可选发送端支持的压缩配置，任务执行时还会检查接收端。新版执行端也可通过代理执行 HTTPS 校验上传、gRPC 上传和远端拉取。

以下命令使用 HTTPS 管理发送端，由发送端通过 gRPC 向接收端传输归档。

```powershell
netdisk task upload @server --peer https://backup.example.com:8443 `
    --peer-username receiver --peer-protocol grpc --peer-grpc-port 8444 `
    --source "D:\照片" --directory "E:\备份" --method zstd --level 4 --wait
```

| 连接 | 参数与条件 |
| --- | --- |
| 网页或 CLI → 发送端 | `--protocol http` 为默认 HTTPS。CLI 也可用 `--protocol grpc --grpc-port 8444` 控制任务 |
| 网页或 CLI → 接收端 | `--peer` 是 HTTPS 登录地址。gRPC 数据模式下直接登录，任务只携带目标账号和令牌 |
| 发送端 → 接收端 | `--peer-protocol http` 为默认 HTTPS。选择 `grpc` 必须提供 `--peer-grpc-port`，范围 1～65535。支持 TLS 直连和代理隧道 |

使用 gRPC 发送需要发送端构建时启用 gRPC。用 HTTPS 控制时，发送端可以不开 gRPC 监听，CLI 也可以是关闭 gRPC 的构建。接收端必须开启 gRPC 监听，发送端需信任它的证书。目标账号需有上传权限。能力不匹配、证书校验失败、令牌无效或端口不可用时任务失败，不会切换到 HTTPS 或自动重传。

gRPC 默认拒绝同名文件。明确允许覆盖时加 `--confirmed`，网页需勾选后再次确认。HTTPS 兼容上传不接受该选项。gRPC 接收端先暂存解包数据，校验和半关闭成功后逐个发布，整个目录没有原子替换保证。正在传输的正文没有总时限。排队到令牌过期时，新请求需要重新登录。生成的归档不支持断点续传。

### 核实上传结果

使用 HTTPS 校验上传或 gRPC 上传时，若接收端支持[归档回执查询](native-archive-upload.md#查询归档回执)，发送端会为归档单独生成回执编号。`taskId` 查发送端任务，`receiptId` 查接收端发布记录。两者均按各自服务器上的账号隔离。显式 Java 模式、HTTPS 兼容上传和不支持查询的旧接收端保留原行为。

最终提交时发生通信中断，发送端会按原数据协议自动查询，最多三次，合计限时 10 秒。查询只传回执编号和鉴权信息，源目录不会被再次读取，归档也不会重发。自动查询沿用原目标令牌，令牌过期后需要重新登录。明确的失败或部分发布会更新为 `FAILED`。仍无法确认时保留 `UNCERTAIN`。

**网页**中打开「后台任务」的「任务详情」。支持核实的「结果待核实」任务可输入原目标网盘的 HTTPS 主机和端口、原目标用户名及密码，点击「核实回执」。网页向目标网盘登录，将本次令牌交给执行端，密码不会写入任务记录。核实完成后可刷新页面查看结果。

**命令行**使用执行端账号和任务编号，再登录接收端。控制协议可与创建时不同。以下 `$id` 应替换为待核实的校验上传任务编号。

```powershell
netdisk task verify --server https://source.example.com:8443 --username user `
    --task $id --peer https://backup.example.com:8443 --peer-username receiver
```

- 每次手动核实只查一次。只有归档 SHA-256、归档和解包字节数、文件和目录数与发送时保存的五个值全部匹配，才转为 `SUCCEEDED`。命令退出码 0 表示已确认成功，1 表示已确认失败或命令失败，2 表示仍待核实。无法确认时请检查目标文件。
- HTTP 请求携带 `taskId`、`receiptId`、`host`、`username`、`token`。`host` 为接收端 HTTPS 登录地址的主机与端口，不含协议名和路径。gRPC 对应 `VerifyTransferTaskRequest`，两个编号为原始 16 字节。执行端校验原任务、回执编号、目标主机及账号，HTTPS 数据连接还核对端口。gRPC 数据连接固定使用原 gRPC 端口。核实不能更换目标或打开覆盖。
- 同一任务只允许一次在途核实。已核实的任务可通过 `status` 再次读取。查询不延长历史保留时间。发送端对可核实的任务保留目标指纹、端口和五项校验值。任务快照中的回执字段为 `receiptId` 和 `receiptRecovered`，gRPC 为 `receipt_id` 和 `receipt_recovered`。后者为真表示最终结论来自后续查询。
- 两台服务器分别管理历史。接收端启用 [`--archive-receipts sqlite`](native-archive-upload.md#接收端持久化) 后，重启仍能查询保留期内的归档回执。发送端任务已过期或因重启丢失时，可用 `netdisk upload receipt` 向接收端单独查询。请保留回执编号和原始校验值。
- 如果接收端返回 `IN_DOUBT`，任务保持 `UNCERTAIN`，错误码为 `PUBLICATION_UNCERTAIN`。网页提示检查目标目录，手动核实只查询原回执。此时或回执缺失时，请逐项核对目标内容，避免自动重传。

### 从远端网盘主动拉取

要把源网盘的文件保存到接收网盘，可在接收端启动任务。尤其适合只有接收端能主动建立服务器间连接的场景。浏览器或 CLI 仍需能登录两台网盘。网页在「下载并解压」选择「远端网盘」，填写源网盘的主机名和 HTTPS 端口。每行输入一个文件或目录的绝对路径。分号可作为文件名的一部分。

```powershell
netdisk task extract --server https://backup.example.com:8443 --username receiver `
    --peer https://source.example.com:8443 --peer-username user `
    --source 'D:\照片' --source 'D:\清单.txt' --directory 'E:\备份' `
    --method zstd --level 4 --wait
```

- `--server` 是接收并解包的执行端，`--directory` 指它的绝对目录。`--peer` 是源网盘的 HTTPS 登录地址，重复的 `--source` 指源端绝对路径。若两个地址指向同一台机器，请将目标放在源目录树以外。
- 默认 HTTPS 拉取。增加 `--peer-protocol grpc --peer-grpc-port 8444` 可从同一主机的 gRPC 监听拉取。控制协议仍由 `--protocol` 决定。执行端需编译相应的出站支持，使用 HTTPS 控制时无需打开自身 gRPC 监听。
- 支持 TLS 直连和代理，不能与 `--source-stdin` 合用。两端的账号均需具备下载权限，执行端服务账号还需能写入目标。请仅向可信执行端提交任务，它将使用源账号的令牌。自签名证书见[本地信任配置](local-tls.md#从接收端发起下载)。
- 执行端在获取解包许可后检查源端能力，再请求实时归档。排队到源令牌过期会导致新请求失败。正文无固定总时限。无法拉取时不会切换协议、重放任务或改用旧直链接口。原版 Java 服务器仍可使用原来的直链和本机归档方式。
- 两种协议默认拒绝同名文件。`--confirmed` 允许替换同名文件，网页需再次确认。接收端使用有界管道解包至目标目录中的临时文件，收到完整归档并通过校验后逐文件发布。不会在磁盘上中转整个压缩包。中断时清理未发布的暂存文件，已创建的目录和已发布文件可能保留。
- 可选 `--sha256` 接受 64 位十六进制的**整个压缩归档正文**摘要。归档元数据或压缩方式变化都可能改变摘要。未提供时仍计算并返回实际值。任务不支持按归档字节偏移续传。

### 切换协议和观察任务

```powershell
netdisk task list @server
netdisk task watch @server --task $id --protocol grpc --grpc-port 8444
# 若决定中止远端任务，请显式执行下面的命令
netdisk task stop @server --task $id
```

默认 `--protocol http` 通过 HTTPS 控制。`--protocol grpc` 先通过 HTTPS 登录，再连接同一主机上的 gRPC TLS 端口，要求两端启用 gRPC。自签名证书可用 `--tls-ca-file`，详见[两台网盘互传](local-tls.md#两台网盘互传)。控制协议不改变服务器间的数据连接。

| 操作 | 标准输出 |
| --- | --- |
| `upload`、`extract` | 受理快照。按原编号恢复时可能已经进入后续状态 |
| `list` | 每行一个任务，空列表不输出，默认包括已隐藏记录 |
| `rename` | 名称更新后的任务快照，包含最新名称版本 |
| `manage` | 每行一项处理结果，未选中任何任务时不输出 |
| `list --watch` | 每行一条完整列表或增量更新，空列表也输出首条快照 |
| `status` | 指定任务的快照 |
| `watch` 或创建时加 `--wait` | 到达终态时输出最后快照 |
| `verify` | 使用原任务核实接收端回执，返回最新快照 |
| `stop` | 请求停止后的快照，可能仍在收尾。可用 `status` 确认最终状态 |

标准输出为 UTF-8 JSON，字段见下文。观察单项任务时，进度快照写入标准错误流，另含按相邻采样计算的 `bytesPerSecond`。首次采样和断线恢复后重新计速时，该值为零。单任务观察的标准输出只写一次最终快照，方便脚本读取。登录和每次控制操作有独立的 60 秒上限，观察和后台传输没有固定总时限。

| 退出码 | 含义 |
| --- | --- |
| 0 | 控制请求成功，或观察到传输成功。查询成功不保证任务成功 |
| 1 | 参数、登录或操作失败，或等待的任务失败、已停止 |
| 2 | 启动、改名或批量管理结果未确认，或等待时收到 `UNCERTAIN`。先检查列表和目标 |
| 3 | `manage` 至少一项不存在、实例已变化、状态不允许或正忙。请检查逐项结果 |
| 130 | 本地命令被中断 |

### 任务命名与搜索

执行端支持任务命名时，可以在 `task upload` 和 `task extract` 创建任务时加 `--name`，也可以稍后给已有任务命名。名称只保留在执行端。它不改变归档名、解包路径或远端协议，向原 Java 版网盘上传时也不会将名称发送给接收端。

```powershell
$server = @('--server', 'https://localhost:8443', '--username', 'user')
$task = netdisk task extract @server --source 'D:\Backup\photos.tar' `
    --directory 'D:\Photos' --name '照片归档' | ConvertFrom-Json
$id = $task.taskId
netdisk task rename @server --task $id --name '家庭照片备份'
netdisk task list @server --search '照片' --visibility visible
netdisk task list @server --search '照片' --watch
```

默认改名先查询当前快照，再用该快照的实例编号和名称版本提交。脚本若要基于先前看到的快照修改，请显式传入这两个值。以下命令分别演示带条件的更新和清除名称。`--clear` 与 `--name` 互斥。

```powershell
$row = netdisk task status @server --task $id | ConvertFrom-Json
netdisk task rename @server --task $id --instance $row.instanceId `
    --name-version $row.nameVersion --name '照片备份（已核对）'
netdisk task rename @server --task $id --clear
```

- 名称允许重复，任务编号仍是查询依据。排队、执行中、停止中、已结束、结果待核实或已隐藏的任务均可改名。改名不改变进度、回执、顺序、隐藏状态和到期时间。
- 如果实例或版本已变化，请获取新快照并重新确认。若请求发出后未收到可靠回执，命令返回 2，不自动重复改名。用 `task status` 核对。
- `--search` 按名称或任务编号做子串匹配，仅 ASCII 字母忽略大小写。可与 `--visibility`、`--watch`、`--watch-mode` 组合。搜索只在客户端筛选现有列表，不改变服务端查询或订阅范围。匹配项加入或移出观察视图时，命令输出相应的 `upsert` 或 `removed`。
- 旧执行端仍支持无名称的创建、列表和按编号搜索。缺少命名能力时，网页收起命名控件，新命令行客户端拒绝具名创建和改名。旧客户端仍可操作新版任务，会忽略新增的名称字段。

### 批量管理与记录整理

`task manage` 使用一次列表查询选定本次操作的对象。指定任务时可以重复传 `--task`，每个编号只传一次。以下 PowerShell 示例中的 `$id1`、`$id2` 是从 `task list` 取得的两个任务编号，`$hiddenId` 是从已隐藏记录中选出的编号。

```powershell
$server = @('--server', 'https://localhost:8443', '--username', 'user')
netdisk task list @server --visibility visible
netdisk task manage @server --action stop --task $id1 --task $id2 --dry-run
netdisk task manage @server --action stop --task $id1 --task $id2
netdisk task manage @server --action hide --all
netdisk task list @server --visibility hidden
netdisk task manage @server --action show --task $hiddenId --protocol grpc --grpc-port 8444
```

用 `--all` 代替 `--task` 时，按以下规则选取。可用 `--state` 再限定一个大写[任务状态](#状态与进度)。

| 操作 | 选取规则 |
| --- | --- |
| `--action stop --all` | 排队和运行中的任务。执行须加 `--yes`，即使另有状态筛选 |
| `--action hide --all` | 当前可见的成功记录。隐藏失败或停止记录须明确加 `--state FAILED` 或 `--state STOPPED` |
| `--action show --all` | 所有已隐藏记录，恢复后仍按原受理顺序显示 |

`--dry-run` 只列出本次选定的编号和实例，标记为 `DRY_RUN`，无需 `--yes`。指定的编号不在列表中时报告 `NOT_FOUND`。预览不保留选择，也不保证执行时状态仍允许操作。下一次命令会重新查询，执行 `stop --all --yes` 前请考虑此间可能新建的任务。

执行时，客户端按服务端公布的上限分批，逐批校验回执中的编号、实例、顺序和结果。具体含义见[批量管理接口](#批量管理接口)。单项失败不影响同批其他合法项。连接中断或回执无法确认时停止后续批次，已受理的操作可能继续完成。请重新查询列表，客户端不会自动重放，也不会向旧服务器逐个发送停止请求。原 `task stop --task <编号>` 仍可用于单项停止。

`task list` 和 `task list --watch` 支持 `--visibility all`（默认）、`visible` 或 `hidden`。筛选在客户端进行，WSS 和轮询输出遵循相同规则。过滤后的 `removed` 表示任务离开当前视图，切换回可见范围时会收到 `upsert`。连接旧服务器时仍可查询全部记录。若服务器缺少管理能力，客户端会拒绝按可见性筛选和批量管理命令。

### 持续观察任务列表

```powershell
netdisk task list @server --watch
netdisk task list @server --watch --protocol grpc --grpc-port 8444 --watch-mode wss
netdisk task list @server --watch --watch-mode poll
```

即使列表为空或所有任务已结束，命令也会等待新任务。用 Ctrl+C 退出，退出码为 130。退出、网络断开或账号到期都不会停止后台传输。要停止某一项，请执行 `task stop`。

默认 `auto` 通过执行端的 HTTPS 能力查询发现 `taskListWebSocket.version` 为 1 后，使用该端口的 WSS。控制协议为 gRPC 时也沿用这条通知通道。服务端缺少该能力、无法升级或重连次数用尽时，自动改用原控制协议轮询。`wss` 允许断线补查，无法恢复订阅时报告失败。`poll` 每秒左右查询一次，只输出有变化的列表。旧版本仍需支持后台任务列表查询。

标准输出采用 UTF-8 JSON Lines。首行可能是 `{"type":"snapshot","version":1,"sequence":"1","tasks":[]}`。每逢 `snapshot` 都应整体替换本地列表，序号从 1 重新开始。后续 `delta` 的合并规则见[列表消息](#列表消息)。心跳不输出。连续 30 秒未收到消息、连接中断或序号跳跃时，客户端丢弃旧基准，按原控制协议补查完整列表，按 1、2、4 秒间隔最多重连三次。恢复观察只会查询和订阅。鉴权、证书或数据校验失败时应处理错误。

### 实时观察与断线恢复

`task watch`、`task upload --wait` 和 `task extract --wait` 支持 `--watch-mode`。执行端是 `--server` 指定的网盘。即使控制命令用 gRPC，进度连接也使用执行端的 HTTPS 主机和端口、相同的证书信任配置及登录令牌。`--peer`、服务器间的数据协议和代理选项不改变进度连接的地址。

```powershell
# 默认自动选择。$id 是已经受理的任务编号
netdisk task watch @server --task $id
# gRPC 查询状态，要求 WSS 推送
netdisk task watch @server --task $id --protocol grpc --grpc-port 8444 --watch-mode wss
# 在不允许 WebSocket 的网络中只用原控制协议查询
netdisk task watch @server --task $id --watch-mode poll
```

| 模式 | 观察方式 |
| --- | --- |
| `auto`（默认） | 优先订阅 WSS。服务明确不支持升级，或连续断线且重连用尽时，改为轮询 |
| `wss` | 使用同样的订阅、断线补查和重连。仍需观察且无法订阅时报告失败，不持续轮询 |
| `poll` | 不建立 WSS 连接，约每秒通过原控制协议查询一次 |

`watch` 先查指定任务，`--wait` 直接使用受理快照。任务已结束时两者都立即返回。活动任务按类型使用[现有进度通道](#状态与进度)，每次连接只订阅该任务。收到完整且通过校验的终态后结束观察。正常推送期间不发送周期性状态查询。

建连、握手和订阅合计最多等待 15 秒。等待每次推送的上限为 10 秒。连接意外中断时，客户端先通过原控制协议查询同一任务。若已结束则返回终态，否则按 1、2、4 秒间隔最多重连三次。连续收到两条有效推送后重置重试次数。补查遇到临时网络故障或服务不可用时也按此间隔最多重试三次。鉴权失败、证书校验失败、消息损坏或任务不匹配时报告错误，不自动改用轮询。

**中断观察不停止远端任务。** 按 Ctrl+C 只退出本地命令。即使指定 `--watch-mode wss`，创建任务也先于订阅，观察失败时任务可能已在执行。请记下标准错误流中的任务编号，使用 `status` 或 `watch` 核对。客户端只恢复观察，不重发创建请求。要停止任务，请显式执行 `task stop`。本次观察复用一次登录，登录失效后需重新执行命令。频繁启动命令可能触发[账号会话上限](session-management.md)。

### 凭据和代理

新配置、控制连接与数据连接的区别以及回执恢复见[出站代理](outbound-network.md)和 [TLS 握手分段](tls-hello-records.md)。

使用 `--password-stdin` 时每项一行，依次输入执行端密码、上传时的接收端密码或拉取时的源端密码、按需提供数据连接和控制连接的 SOCKS5 密码、使用 `--source-stdin` 时的来源。跳过不适用的项目。命令不创建本地续传记录，不保存密码或令牌。执行端需受信任，它会在任务中使用对端令牌和指定的代理凭据。

- 使用 `--proxy-type http --proxy-host 127.0.0.1 --proxy-port 8080` 设置执行端使用的 HTTP 代理。HTTPS 数据连接使用 CONNECT。代理地址按执行端网络解释。
- 改用 `--proxy-type socks5` 选择 SOCKS5，认证时增加 `--proxy-username`。新版执行端使用代理或显式设置分段时会收到对端密码并代为登录。请确认执行端可信。
- 每个命令均可使用 `--work-mode` 指定本地工作模式，默认 `auto`，不修改服务器工作池。

## 双协议控制接口

使用 [HTTPS 登录](../README.md#登录与-grpc-文件访问)后的 `username` 和 `Token` 请求头，或 gRPC TLS 通道的 `authorization` 元数据 `Bearer <Token>`。HTTPS 使用 POST 和 JSON 正文。接口定义见 [transfer.proto](../proto/netdisk/transfer/v1/transfer.proto)。

| 操作 | HTTPS | gRPC |
| --- | --- | --- |
| 下载并解包 | `/service/transfer/extract` | `StartDownloadAndExtract` |
| 批量压缩上传 | `/service/transfer/upload` | `StartBatchUpload` |
| 列出本账号的任务 | `/service/transfer/list` | `ListTransferTasks` |
| 读取快照 | `/service/transfer/status` | `GetTransferTask` |
| 请求停止 | `/service/transfer/stop` | `StopTransferTask` |
| 修改或清除展示名称 | `/service/transfer/rename` | `RenameTransferTask` |
| 批量停止、隐藏、恢复显示 | `/service/transfer/manage` | `ManageTransferTasks` |
| 核实上传结果 | `/service/transfer/verify` | `VerifyTransferTask` |

- 通过能力查询检查 `transferTasks`、`backgroundExtraction`、`backgroundBatchUpload`。gRPC 分别对应 `transfer_tasks`、`background_extraction`、`background_batch_upload`。关闭 gRPC 时 HTTPS 仍可用。
- 每次新建任务由调用方生成随机 16 字节编号。HTTPS 传 32 位小写十六进制 `taskId`，gRPC 传 16 字节原值 `task_id`。两种协议可交叉使用。启动请求上限为 1 MiB。
- 启动成功返回 HTTP 202 或 gRPC OK 和排队快照。同一账号的任务记录还在时，重复启动相同编号返回 HTTP 409 或 `ALREADY_EXISTS`。请求超时或未收到受理回执时先按原编号查询，不要用新编号或旧接口自动重试。记录过期、被淘汰或更换历史存储后，任务编号不再提供去重保证。默认内存模式重启后同样失去去重记录。
- 列表请求使用空对象 `{}`，返回 `tasks` 数组，按受理顺序由新到旧排列。查询和停止请求只传 `taskId`，例如 `{"taskId":"841b615ce37b4c4886d2f3e69a468008"}`。停止已结束的任务返回原结果。
- 默认每个方向最多两个执行、四个额外等待。旧同步请求也会使用相同的工作池。若工作池在任务登记后已满，任务可转为 `FAILED` 并报告 `BUSY`。

### 任务命名接口

HTTPS 能力 `taskNaming` 返回 `{"version":1,"maxCodePoints":64,"maxBytes":256,"rename":true}`。gRPC 对应 `task_naming`。创建请求可选传入 `displayName` 或 `display_name`。调用前请先检查能力，旧版 gRPC 服务可能忽略未知字段。

HTTPS 任务快照增加 `displayName` 和 `nameVersion`，gRPC 分别为 `display_name` 和 `name_version`。新建未命名任务版本为 0，创建时已命名则为 1。每次改名或清除名称后版本加一，清除后仍保留版本。版本匹配且设置的名称相同时，返回原快照，不写库或触发额外通知。

`POST /service/transfer/rename` 的四个字段都必须提供。清除时传入空字符串。示例中的版本号取自此前读取的同一实例快照。

```json
{
  "taskId": "841b615ce37b4c4886d2f3e69a468008",
  "instanceId": "53c9d938f2694139aa9e0f2facafcaea",
  "displayName": "照片备份",
  "expectedNameVersion": 1
}
```

gRPC 使用 `RenameTransferTaskRequest`，其中 `task` 复用 `ManagedTaskReference`，两个编号为 16 字节原值。需要显式设置 `display_name` 与 `expected_name_version`，包括空字符串和版本 0。两端成功均返回完整任务快照，名称变化通过原有 WSS 列表增量同步。

| 条件 | HTTPS | gRPC |
| --- | --- | --- |
| 缺字段、无效编号或名称不合规 | 400 | `INVALID_ARGUMENT` |
| 本账号无此任务或记录过期 | 404 | `NOT_FOUND` |
| 实例、名称版本不匹配或版本已达到上限且仍需更改 | 409 | `ABORTED` |
| 工作池繁忙 | 429 | `RESOURCE_EXHAUSTED` |
| 正在停机或存储不可用 | 503 | `UNAVAILABLE` |

名称须为合法 UTF-8，禁止控制字符、换行及段落分隔符。去掉首尾 Unicode 空格分隔符后，最多 64 个 Unicode 码点、256 字节。仅含空格时按空名称处理。命令行请用 `--clear` 显式清除。

### 批量管理接口

HTTPS 能力 `taskManagement` 的值为 `{"version":1,"maxItems":100,"batchStop":true,"historyVisibility":true}`。gRPC 使用 `task_management`，成员名为 `version`、`max_items`、`batch_stop` 和 `history_visibility`。任务快照增加服务端生成的 `instanceId` 和布尔值 `hidden`。同一任务在进程内保持同一实例编号。任务编号被重新使用或 SQLite 历史重新加载后，实例编号会变化，旧选择随之失效。

`POST /service/transfer/manage` 接受 `stop`、`hide`、`show` 三种操作。以下为隐藏一条记录的请求及一种可能的响应。

```json
{"action":"hide","tasks":[{"taskId":"841b615ce37b4c4886d2f3e69a468008","instanceId":"53c9d938f2694139aa9e0f2facafcaea"}]}
```

```json
{"results":[{"taskId":"841b615ce37b4c4886d2f3e69a468008","instanceId":"53c9d938f2694139aa9e0f2facafcaea","result":"HIDDEN"}]}
```

gRPC 操作对应 `TASK_STOP`、`TASK_HIDE` 和 `TASK_SHOW`，`tasks` 中的 `task_id`、`instance_id` 分别为两个 16 字节原值。响应的 `results` 中每项包含原 `task` 引用和 `result` 枚举。一次请求须有 1～100 项。未知操作、无效编号、任务编号重复或数量越界时整批拒绝，返回 HTTP 400 或 `INVALID_ARGUMENT`。账号取自认证信息。通过格式检查后，正常响应按请求顺序返回逐项结果。

| 结果 | 含义 |
| --- | --- |
| `STOP_REQUESTED`、`ALREADY_STOPPING`、`ALREADY_FINISHED` | 已请求停止、正在停止或已经结束。以之后的实际终态为准 |
| `HIDDEN`、`ALREADY_HIDDEN` | 已隐藏或此前已隐藏 |
| `RESTORED`、`ALREADY_VISIBLE` | 已恢复显示或此前已可见 |
| `NOT_FOUND` | 当前账号无此记录，包括过期或已淘汰的记录 |
| `STALE_INSTANCE` | 任务实例已变化，请重新查询与选择 |
| `INVALID_STATE` | 当前状态不允许操作。只有 `SUCCEEDED`、`FAILED`、`STOPPED` 可以隐藏或恢复 |
| `BUSY` | 正在核实回执或记录已发生并发变化，稍后重新查询 |

隐藏不会删除记录、清理文件、延长到期时间或重启传输。列表、单项查询和 WSS 仍提供完整记录，因此旧客户端也能看到隐藏项。同一批的可见性变更在 SQLite 中一起提交。数据库写入失败时整批可见性变更回滚。

### 下载并解包

```json
{
  "taskId": "841b615ce37b4c4886d2f3e69a468008",
  "source": "https://example.com/archive.tar.zst",
  "destination": "D:\\Downloads\\Archive"
}
```

`source` 也可填写服务器上的归档绝对路径。`destination` 是执行解包的服务器上的绝对目录。沿用[归档自动识别](native-archive-download.md)和现有网页解包行为。

### 相对目录选择

执行端通过 `backgroundArchiveTree` 或 `background_archive_tree` 单独声明支持后台任务的相对布局。版本为 1，`maxSelections` 为 10,000，`maxRequestBytes` 为 1,048,576，gRPC 对应 `max_selections` 和 `max_request_bytes`。请求大小包括任务编号、认证信息和其他正文参数。HTTPS 按 UTF-8 JSON 正文计算，gRPC 按序列化消息计算。

推送时在请求顶层用下面的 `tree` 替换 `paths`。拉取时在 `peerArchive` 内做相同替换。HTTPS 不能同时出现两者。`tree` 只包含以下两个字段。

```json
{
  "tree": {
    "basePath": "D:\\资料",
    "paths": ["D:\\资料\\甲\\报告.pdf", "D:\\资料\\乙\\报告.pdf"]
  }
}
```

gRPC 对应 `StartBatchUploadRequest.tree` 和 `PeerArchiveSource.tree`，填写 `base_path` 和 `paths`，原同级 `paths` 必须留空。任务状态、回执、进度和重启恢复格式不变。任务历史不新增基目录或选择清单字段。

### 远端网盘来源

仍使用上面的下载解包接口。提前检查 `backgroundArchivePull`，若选择 gRPC 数据传输，还要检查 `backgroundGrpcPull`。gRPC 能力字段为 `background_archive_pull` 和 `background_grpc_pull`。旧执行端缺少能力时禁止提交。

```json
{
  "taskId": "04e2cbbe74f84387826640adf956802b",
  "destination": "E:\\备份",
  "peerArchive": {
    "protocol": "grpc",
    "host": "source.example.com",
    "port": 8444,
    "username": "user",
    "token": "<源网盘令牌>",
    "paths": ["D:\\照片", "D:\\清单.txt"],
    "method": "zstd",
    "level": 4,
    "confirmed": false
  }
}
```

`peerArchive` 与顶层 `source`、`proxy` 互斥。填写裸主机和实际数据端口。协议为 `http`（HTTPS）或 `grpc`。可选 `codec`、`level`、`confirmed`、`sha256`。gRPC 对应 `StartDownloadAndExtractRequest.peer_archive`，协议为 `PEER_HTTPS` 或 `PEER_GRPC`，摘要使用原始 32 字节。源端需提供版本 1 的 `downloadArchive` 或 `download_archive` 能力和匹配的压缩配置。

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

原 Java 版上传在上述 `host` 请求中另加 `"javaCompatible": true`。gRPC 控制使用 `StartBatchUploadRequest.java_compatible = true`。只适用于上传，不能和 `verifiedHttpsTarget`、`grpcTarget` 或 `confirmed` 混用。旧版 gRPC 控制服务可能忽略新增字段，需先升级执行端。

直链下载、HTTPS 兼容上传和原 Java 版上传可选用 `proxy` 对象，如 `{"type":"http","host":"127.0.0.1","port":8080}`。类型为 `socks5` 时还可同时提供代理 `username` 和 `password`。直连时省略整个对象。

使用 HTTPS 校验上传时，要求发送端的 `backgroundVerifiedHttpsUpload` 或 `background_verified_https_upload` 为真。用下面的请求向 `POST /service/transfer/upload` 提交任务。

```json
{
  "taskId": "0123456789abcdef0123456789abcdef",
  "verifiedHttpsTarget": { "host": "peer.example.com", "port": 8443, "confirmed": false },
  "username": "receiver",
  "token": "<目标服务器令牌>",
  "paths": ["D:\\照片", "D:\\文档"],
  "destination": "E:\\备份",
  "method": "zstd",
  "level": 4
}
```

gRPC 控制使用 `StartBatchUploadRequest.verified_https_target`。主机名与端口分开，IPv6 地址带方括号。不能同时填写顶层 `host`、`grpcTarget` 或 `proxy`。接收端必须提供版本 1 的 `uploadArchive` 和匹配的压缩配置。仅有 `batchUploadArchive` 不足以使用[归档上传接口](native-archive-upload.md#https)。关闭发送端的证书校验也会禁用校验上传。

使用服务器间 gRPC 传输时，先检查执行端的 `backgroundGrpcUpload` 或 `background_grpc_upload`。缺少该能力时不要提交。请求使用 `grpcTarget` 替换上例的顶层 `host` 字段。

```json
{
  "taskId": "c844c200198547a2b0453d82b4630492",
  "grpcTarget": { "host": "peer.example.com", "port": 8444, "confirmed": false },
  "username": "peer-user",
  "token": "<目标服务器登录令牌>",
  "paths": ["D:\\Source\\照片", "D:\\Source\\清单.txt"],
  "destination": "E:\\Imports",
  "method": "tar",
  "codec": "",
  "level": 0
}
```

gRPC 控制请求对应 `StartBatchUploadRequest.grpc_target`。目标主机不带用户信息、协议或端口，IPv6 地址带方括号。禁止同时传旧 `host` 或 `proxy`。旧服务端忽略新字段时也缺少有效的 HTTPS 地址，避免误投。发送端在取得上传许可后调用接收端的 `GetCapabilities`，要求版本 1、`upload_archive` 和匹配的压缩方式、编码与等级，通过后调用 `UploadArchive`。

## 状态与进度

| 状态 | 含义 |
| --- | --- |
| `QUEUED` | 等待工作许可 |
| `RUNNING` | 已获许可，正在处理文件或传输 |
| `STOPPING` | 已请求停止，等待执行方收尾 |
| `SUCCEEDED` | 工作已完成 |
| `FAILED` | 执行失败，请检查错误码及目标内容 |
| `STOPPED` | 已停止，可能保留部分结果 |
| `UNCERTAIN` | 已尝试发送 HTTPS 终止块或 gRPC 提交消息但未取得可靠的最终回执，请核对目标内容 |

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

远端拉取的 `archivePull`（gRPC 为 `archive_pull`）包含 `protocol`、`confirmed`、`digestVerified`。成功时 `receipt` 的字段与下方上传回执相同。仅在提交了预期摘要且校验成功时 `digestVerified` 为真。摘要不符时报告 `DIGEST_MISMATCH` 并停止发布。发布过程中失败且已有文件发布时报告 `PARTIAL_EXTRACTION` 和 `archivePull.publishedFiles`。这些字段不用于旧直链或本地解包任务。

上传快照标明 `peerProtocol`（`http` 或 `grpc`）。旧版缺少该字段时按 HTTPS 处理。HTTPS 校验上传的 `peerProtocol` 为 `http`，同时包含 `verifiedHttpsUpload`（gRPC 控制为 `verified_https_upload`），其中的 `confirmed` 表示是否允许覆盖。成功时嵌套 `receipt`，部分发布时嵌套 `publishedFiles`。gRPC 数据上传沿用顶层 `confirmed`、`archiveReceipt` 和 `publishedFiles`。两种校验上传都在收到并核对回执后才给出 `receivedFiles`，包括零文件的归档。旧客户端可以查看基本状态，核对新版回执请使用支持校验上传的客户端。

- 成功的 `receipt` 或 `archiveReceipt` 包含 `archiveSize`、`extractedSize`、`fileCount`、`directoryCount` 的十进制字符串和归档正文的 `sha256` 小写十六进制摘要。gRPC 的 `archive_receipt` 使用 `UploadArchiveResponse`，数字为 uint64，摘要为原始 32 字节。
- 接收端明确拒绝时返回 `FAILED / PEER_REJECTED`。明确报告部分发布时返回 `FAILED / PARTIAL_PUBLICATION`，`publishedFiles` 为已发布文件数的十进制字符串，gRPC 为 `published_files`。
- 已尝试提交，经过适用的回执查询仍无法确认结果，或校验不符、取消而未取得可靠结果时返回 `UNCERTAIN / RECEIPT_UNKNOWN`。先核对目标目录，尤其不要自动开启覆盖重试。

网络速度由相邻快照的传输字节增量和经过时间估算。进度条表示当前文件，大小未知时不估计完成百分比。

### 列表消息

登录后从 `GET /service/capabilities` 读取 `taskListWebSocket`，当前返回 `{"version":1,"sampleIntervalMs":500}`。使用原生 WSS 路径 `/webSocket/transferTasks/websocket`。每条连接只接受一条订阅指令，首条指令限 8 KiB，等待时间为 10 秒。

- 原生客户端通过握手请求头 `username` 和 `Token` 鉴权，发送 `{"action":"subscribe","version":1}`。
- 网页通过 `POST /service/websocket/ticket` 取得同源票据，发送 `{"action":"subscribe","version":1,"username":"user"}`。用户名必须匹配票据，以免其他标签页切换登录后显示错误账号。消息和 URL 都不携带令牌。

服务端按已认证账号返回列表。每条消息为一个 JSON 文本，最多 4 MiB。若底层分帧，先重组消息再解析。

| 类型 | 处理方式 |
| --- | --- |
| `snapshot` | `version` 为 1，`tasks` 与同账号 HTTPS 列表使用相同的任务字段和顺序 |
| `delta` | `upsert` 包含新增或变化任务的完整快照，`removed` 包含移出列表的编号。成员或顺序变化时按 `order` 给出的全部编号重新排序 |
| `heartbeat` | 列表约 10 秒无变化时发送，仅表示连接存活，不占序号 |

快照及增量的 `sequence` 是从 `"1"` 开始连续递增的十进制字符串，作用域为当前连接。遇到缺号应重新取得完整列表。收到重复编号、未知移除项或不完整排序时不要应用该增量。历史淘汰导致的移除不表示任务已取消。

隐藏和恢复通过 `upsert` 更新 `hidden`，原始 WSS 消息保留该任务的列表位置。批量管理复用这条通知通道，调用方应从控制请求的回执读取逐项结果。

任务状态变化触发刷新，活动任务的进度约每 500 毫秒采样一次。每个账号共享一份采样，各订阅只等待最新列表，相对上次成功发送的列表生成增量。慢客户端可能略过中间状态。此通道用于观察当前状态，不保存事件日志。每个账号最多 16 条列表订阅，每个服务实例最多 128 条。达到上限时返回关闭码 1013。收到客户端关闭帧即释放订阅名额。退出登录或原登录到期会关闭列表连接，重新登录后可以继续观察。

### 单任务进度

单任务观察使用原有的 `/webSocket/downloadAndExtract` 或 `/webSocket/batchUploadFiles` SockJS 通道。浏览器先用 `POST /service/websocket/ticket` 获取票据，连接后发送只含 `taskId` 的 JSON 指令。每个连接可独立关注一项任务。重连后需重新关联。不存在、类型不符或不属于当前账号的任务均返回 `NOT_FOUND`。原生客户端在相应路径后追加 `/websocket`，用 `username` 和 `Token` 请求头鉴权。收到 `currentId` 后发送 `{"taskId":"<任务编号>"}`，每条后续文本消息都是指定任务的完整快照或错误。`currentId` 仅标识本次连接。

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

`python -B tests/server_archive_tree.py <exe> --grpc --browser --previous <P31-exe>` 验证同名文件、空目录、选择冲突、双协议控制和传输组合、移动端操作及旧端兼容性。测试纯 HTTPS 版本时去掉 `--grpc`。不指定 `--browser` 或 `--previous` 可分别跳过网页或旧程序对照。

任务历史测试使用临时用户库、私有目录和本机 TLS 回环。`--previous` 可重复指定以检查旧版读写原有表后的兼容性。`--http-only` 用于验证不含 gRPC 的构建查看既有 gRPC 历史，`--browser` 需要 Playwright。测试纯 HTTPS 构建时移除 `--grpc` 和 `--http-only <http-exe>`。

```sh
python -B tests/transfer_task_naming.py <exe> --grpc --previous <P27-exe> --browser
python -B tests/transfer_task_management.py <exe> --grpc --previous <previous> --limits --browser
python -B tests/transfer_task_persistence.py <exe> --grpc --previous <previous> --lifecycle <server-test>
python -B tests/transfer_task_recovery.py <exe> --grpc --http-only <http-exe> --browser
```

以下故障测试先在新的隔离目录生成 `sqlite/TransferTaskRepository.cpp`、`TransferTaskService.cpp` 和 `ArchiveUploadTask.cpp` 的诊断副本。用同配置的独立构建将这三个编译单元替换为生成目录下的同名文件，其他代码保持一致。诊断程序只用于暂停进程，恢复验证使用常规程序。测试逐项终止子进程，覆盖登记事务、排队、正文、提交前后、终态事务和手动核实，不模拟硬件掉电。

```sh
python -B tests/transfer_task_crash.py --prepare <new-directory>
python -B tests/transfer_task_crash.py <exe> --grpc --diagnostic <diagnostic-exe>
```

[远端拉取测试](../tests/server_archive_pull.py)使用独立账号、进程和临时证书。关闭 gRPC 时去掉 `--grpc`，可用 `--http-cli` 指定只编译了 HTTPS 的客户端来控制支持 gRPC 出站的执行端。加 `--profiles` 覆盖公布的全部压缩配置，`--legacy` 可指定 P18 程序检查新旧任务兼容性。`--short-source` 仅用于独立的短令牌测试程序（有效期 3～10 秒），验证在途传输与排队任务跨过期时间的行为。

```sh
python -B tests/server_archive_pull.py build/grpc-functional/tools/netdisk/netdisk --grpc --browser --lifecycle build/grpc-functional/netdisk-server-test
```

[HTTPS 校验上传测试](../tests/server_archive_https.py)使用临时目录和回环 TLS。关闭 gRPC 构建时去掉 `--grpc`。可用 `--legacy` 指向 P19 程序，`--short-receiver` 指向专用的短令牌接收端（令牌寿命 3～10 秒）。

```sh
python -B tests/server_archive_https.py build/grpc-functional/tools/netdisk/netdisk --grpc --browser --profiles --lifecycle build/grpc-functional/netdisk-server-test
```

服务器间 gRPC 上传可用以下命令验证。可选 `--http-cli` 指向关闭 gRPC 的 CLI，用来验证控制端与发送端可独立构建。关闭 gRPC 的发送端可去掉 `--grpc`、`--profiles` 和 `--lifecycle` 验证拒绝路径。

```powershell
python -B tests/server_archive_grpc.py build/grpc-functional/tools/netdisk/netdisk --grpc --profiles --browser --lifecycle build/grpc-functional/netdisk-server-test
```

原生命令测试会启动两个独立的本机网盘实例。Java 兼容测试还模拟接收端对能力查询返回 `401`、对上传返回 `403`，验证直连和 SOCKS5 路径。可选的 `--profiles` 测试全部压缩配置，`--signals` 要求运行环境能向子进程发送 SIGINT 或 Windows Ctrl+Break，`--browser` 测试网页和命令行互相接管。关闭 gRPC 的构建去掉 `--grpc`。

```sh
python -B tests/native_transfer_tasks.py build/grpc-functional/tools/netdisk/netdisk --grpc --browser --signals --profiles
```

[列表订阅测试](../tests/transfer_task_list_watch.py)覆盖网页、原生客户端、账号隔离和重连。`--trim` 验证历史淘汰，`--limits` 验证单账号和全局上限。关闭 gRPC 时去掉 `--grpc`，可另选 `--history memory`。

```powershell
python -B tests/transfer_task_list_watch.py build/grpc-functional/tools/netdisk/netdisk --grpc --history sqlite --browser --signals --limits --trim
```

[观察测试](../tests/transfer_task_watch.py)分别用真实服务器和可控 TLS 对端核对订阅次数、终态、断线重连、轮询回退、登录撤销和消息校验。可加 `--previous <旧版程序>`，交叉验证新客户端连接旧服务器及旧客户端连接新服务器。

```sh
python -B tests/transfer_task_watch.py build/grpc-functional/tools/netdisk/netdisk --grpc
```

要与原 Java 服务互测，请用独立测试账号和空的目标目录，按[向原 Java 版上传](#向原-java-版上传)分别发送六种格式。每种格式使用不同目录，包含中文文件名、空文件、空目录和长度为 1 MiB 加 377 字节的文件。完成后在两端逐个比对文件 SHA-256 并核对目录结构。再用 `--protocol grpc --grpc-port <执行端端口>` 重复同样的上传，接收端仍只需 HTTPS。

按 [本机功能测试](../README.md#本机功能测试)构建主程序与生命周期测试程序。Windows 下为可执行文件加上 `.exe`。测试只使用回环监听、临时数据库、归档和 TLS 证书。

```sh
python -B tests/transfer_tasks.py build/grpc-functional/tools/netdisk/netdisk --grpc --browser --history --lifecycle build/grpc-functional/netdisk-server-test
```

关闭 gRPC 时去掉 `--grpc`。浏览器测试需要前端测试依赖和 Edge。`--global-history` 可额外验证 11 个账号合计最多 1,000 条历史记录。`--short-history` 仅用于将历史保留期改成 3 秒的隔离测试程序。新接口测试见 [transfer_tasks.py](../tests/transfer_tasks.py)，网页恢复测试见 [transfer-tasks.mjs](../frontend/tests/transfer-tasks.mjs)。

## 服务器间归档续传

开启[归档续传](archive-resume.md)后，校验上传和远端拉取可以在停止时保留完整文件。按原选择和冲突策略重新提交，提供 `--previous-task` 及新的对端凭据。原任务及其回执保留，新任务独立计数，网页使用原有 WSS 任务通知。
