# 归档传输预检

传输完成后可用[独立完整性核验](integrity-verification.md) 逐项复查实际解包路径。

在执行前核对选择范围、归档布局、压缩配置、链接关系和可见的目标冲突。网页单击「归档预检」，命令行在同一条归档命令上加 `--preflight`。预检结束后，由用户决定是否正式传输。普通文件新建上传、下载命令可在 `--delta` 模式下使用[差异传输预检](delta-preflight.md)。已有任务的恢复命令不接受该开关。

## 使用方法

```powershell
netdisk upload --server https://localhost:8443 --username user --archive --preflight --method tar --preserve-links --source "D:\LLVM\bin" --destination "E:\incoming"
netdisk download --server https://localhost:8443 --username user --protocol grpc --grpc-port 8444 --archive --extract --preflight --relative-to "E:\incoming" --source "E:\incoming\bin" --destination "D:\restore"
netdisk task upload --server https://a:8443 --username user --peer https://b:8443 --peer-username user --https-mode verified --directory "E:\incoming" --source "D:\LLVM\bin" --method tar --preserve-links --preflight
netdisk task extract --server https://a:8443 --username user --peer https://b:8443 --peer-username user --peer-protocol grpc --peer-grpc-port 8444 --directory "D:\restore" --source "E:\incoming\bin" --preflight
```

正常登录和 TLS 验证仍然生效。命令行的 `--protocol` 选择控制端连接，`--peer-protocol` 选择网盘之间的连接。服务器间推送和拉取复用既有的登录参数。预检不支持 `--wait`。正式执行时去掉 `--preflight` 以及可选的 `--compare-content`。路径、选择、覆盖或链接策略变化后，请重新检查。

| 入口 | 源端检查 | 目标端检查 |
| --- | --- | --- |
| 文件页打包下载 | 网盘扫描，只回传进度与汇总 | 浏览器的保存位置未知 |
| 原生上传 | 本机扫描 | 网盘检查解包位置 |
| 原生下载保存 | 网盘扫描 | 本机检查归档文件名，压缩后大小未知 |
| 原生下载解包 | 网盘扫描 | 本机按清单检查 |
| 网页或原生服务器间推送、拉取 | 持有源文件的服务器扫描 | 解包方按清单检查 |
| 显式 Java 兼容或经代理的旧式兼容推送 | 执行端扫描 | 不向目标发送预检请求 |
| 任意直链、服务器本地归档解包 | 不获取 URL，不读取归档 | 仅检查目标目录 |

旧网盘没有此能力时，网页保留原有传输操作。显式预检不会自动改为创建任务、申请下载票据或发送归档。对端未实现接口可返回 `INCOMPLETE`。认证失败、网络失败、无效响应等可能直接返回命令错误。

## 如何判断结果

命令行标准输出为 JSON。协议和文件系统错误可能在获得报告前终止请求。收到报告时优先级如下。

| status | 退出码 | 含义 |
| --- | --- | --- |
| `BLOCKED` | 1 | 存在确定的问题，例如目标文件未确认覆盖或链接目标未选中 |
| `INCOMPLETE` | 2 | 检查范围受限，例如旧接收端、未知归档内容或达到预算 |
| `WARNING` | 0 | 已完成请求范围，有需要用户核对的事项 |
| `READY` | 0 | 已完成请求范围且没有问题 |

必须同时查看 `sourceChecked`、`destinationChecked`、`capabilitiesChecked` 和 `spaceChecked`。文件页只请求源端预检，即使结果为 `READY`，也没有检查浏览器保存目录。目标检查不进行试写或试建链接，通常会有 `WRITE_ACCESS_UNVERIFIED`，保留链接解包还会有 `LINK_CREATION_UNVERIFIED`。`--confirmed` 将已存在的普通文件列为提醒，类型冲突仍会阻止发布。预检不会实际覆盖文件。

HTTP JSON 及原生命令行使用十进制字符串表示计数和字节数。`files` 是普通数据成员数，另列 `directories`、`hardLinks`、`symbolicLinks` 及 `skipped`。`scanned` 表示枚举计数。链接模式先建立完整的链接关系，建立失败时可能没有逐项计数。

- `logicalBytes` 按普通文件名及硬链接名累计，不展开软链接。
- `payloadBytes` 是归档写入前的文件正文字节，不含归档头、填充、压缩或 TLS。`savedBytes` 是保留硬链接减少的正文量。
- `potentialSavedBytes` 是按同一文件身份估算的硬链接总节省量，包含已节省部分。`potentialKnown` 为假时该值不完整。不同身份的相同内容不会去重。
- `fallbackBytes` 是所有链接都需要复制时的额外正文上界。`availableBytes` 来自当前可访问的目标目录或最近已存在的父目录。空间比较只提供提醒，不包含文件系统开销，也不预留磁盘空间。
- `errors` 和 `warnings` 是已检查范围内的错误与提醒总数。`issues` 只保存样例。即使样例已满，后续问题仍计入总数。`incomplete` 描述检查范围，`truncated` 描述明细省略，两者独立。

例如普通文件 A 为 10 MiB，B 是 A 的硬链接，C 是指向 A 的相对软链接。启用链接保留后，逻辑大小为 20 MiB，打包前数据为 10 MiB，硬链接节省 10 MiB。若两种链接均须复制，最多再写入 20 MiB。实际节省请核对[归档回执](archive-links.md)。

## 预计跳过和写入

[选择同名文件处理方式](native-archive-upload.md#同名文件处理)后，请用与正式传输相同的选项预检。默认重名阻塞。覆盖时 `DESTINATION_EXISTS` 为提醒。跳过时 `DESTINATION_WILL_SKIP` 为目标端提醒，文件与目录冲突等仍阻塞。

- `skipped` 统计源端遍历时忽略的条目。选择 `skip` 后，`conflictPolicy` 为 `"skip"`，`estimatedSkippedFiles` 和 `estimatedSkippedBytes` 另计已检查目标中的同名普通文件数和源正文大小。跨批次累加全部结果，明细截断不影响计数。
- 完整核对源与目标后，`estimatedWriteBytes` 为 `payloadBytes` 减 `estimatedSkippedBytes`。空间提醒按该数值比较，不含目录、元数据或 7z 整包暂存。已有阻塞项时仍须先解决冲突。检查不完整时不要把缺失的估算当作零。直链预检不会下载归档，无法提前知道哪些文件会被跳过。
- HTTPS 目标预检使用 `skipExistingDirectory` 代替 `directory`，gRPC 对应 `skip_existing_directory`。后台预检和提交均以 `skipExistingDestination` 代替 `destination`，gRPC 对应 `skip_existing_destination`。新旧目标字段互斥。预检不锁定目标，最终以实际回执为准。

### 按内容处理同名文件

`skip-identical` 和 `overwrite-if-different` 的默认预检只读元数据，不打开正文做比较。同大小的普通文件会提示 `DESTINATION_COMPARE_REQUIRED`，目标大小未知时提示 `DESTINATION_SIZE_UNKNOWN`。二者都计入 `comparisonCandidates` 和 `comparisonCandidateBytes`。若已知大小不同，`DESTINATION_SIZE_MISMATCH` 在严格模式阻止传输，在条件覆盖模式提示将替换。

检查完整且无阻塞项时，`estimatedCreatedFiles` 为预计新建数。严格模式的 `writeBytesIfMatched` 仅在所有待比较文件均相同时成立。条件覆盖模式的 `estimatedReplacedFiles` 为已知需要替换的数量，实际可能更多。`minimumWriteBytes` 为 `payloadBytes` 减待比较正文量，`maximumWriteBytes` 为全部正文量。可用空间低于下限时提示 `INSUFFICIENT_SPACE`，达到下限但低于上限时提示 `POSSIBLE_INSUFFICIENT_SPACE`。范围不含元数据和临时归档开销。缺失估算不代表零。实际跳过量以回执为准。

例如归档包含一个新增的 20 字节文件、一个同名同大小的 100 字节文件和一个大小已变化的 30 字节文件。条件覆盖预检报告待比较 1 个、预计新建 1 个、至少覆盖 1 个，写入范围为 50～150 字节。严格模式会因第三个文件阻塞。

HTTPS 目标预检以 `skipIdenticalDirectory` 或 `overwriteIfDifferentDirectory` 替代 `directory`，gRPC 使用 `skip_identical_directory` 或 `overwrite_if_different_directory`。后台预检与[任务提交](transfer-tasks.md#同名文件处理)使用相同的目标字段。目标端须明确返回所请求的比较策略。

## 内容预检

采用 tar 系列格式并按内容比较时，可在正式传输中显式启用 [`--incremental` 文件级增量传输](archive-incremental.md)。复用的文件不进入归档，单独计入 `incremental.reused`。以下完整归档行为适用于未启用该选项时。

要在正式传输前区分内容相同与不同的文件，可在两种比较策略上显式增加 `--compare-content`。下面的命令仅预检。确认后，去掉 `--preflight` 和 `--compare-content` 两项再执行。

```powershell
netdisk upload --server https://localhost:8443 --username user --archive --method tar --source "D:\LLVM\bin" --destination "E:\incoming" --on-conflict overwrite-if-different --preflight --compare-content
netdisk download --server https://localhost:8443 --username user --protocol grpc --grpc-port 8444 --archive --extract --source "E:\incoming\bin" --destination "D:\restore" --on-conflict skip-identical --preflight --compare-content
```

原生上传、下载并解包、`task upload` 的校验 HTTPS 或 gRPC、`task extract --peer` 均支持。网页在网盘间传输页选择内容冲突策略后，可勾选「预检时比较文件内容（SHA-256）」再单击「归档预检」。旧端不支持时需明确改用普通预检。保存归档、任意 URL、Java 或旧上传、保留链接以及其他冲突策略不接受此开关。

| 源端普通文件对应的目标 | 判定 | 额外读取正文 |
|---|---|---|
| 目标或父目录缺失 | 新建 | 无 |
| 文件大小不同 | 不同 | 无 |
| 两个文件都为空 | 相同 | 无 |
| 同大小、非空的普通文件 | 双端 SHA-256 比较 | 正常时双方各读取一次 |
| 类型冲突、比较时文件变化或读取失败 | 未判定，阻塞 | 按实际进度计 |

双方使用 256 KiB 块增量计算摘要，每处理至多 8 MiB 交回一次文件工作许可。重新打开文件时核对身份、大小和版本，读取结束后再次检查。扫描不锁住整棵目录，也不持久化摘要。双方交换摘要会揭示内容相等关系，只在可信网盘之间使用。预检不保证正式传输时文件仍未变化，也不减少正式传输的归档正文。

最终报告中，`contentComparison` 的 `version` 为 1，`algorithm` 为 `sha256`。`created`、`identical`、`different`、`unresolved` 均含十进制字符串 `files` 和 `bytes`，按源文件大小汇总。`sourceRead` 和 `destinationRead` 分别为两端实际读取的正文字节。`comparisonCandidates` 和 `comparisonCandidateBytes` 在此模式仅统计需要读取的非空文件。`estimatedReplacedFiles` 仍只计大小不同的文件，全部不同项以 `different` 为准。

例如一个 5 字节新文件、同大小但内容不同的 3 字节文件及一个 4 字节相同文件，双方各读取 7 字节。条件覆盖时预计写入 8 字节。严格模式下即使比较已完成，也会阻塞。只有 `complete=true` 且无阻塞项时才返回 `estimatedWriteBytes`，值为新建与不同项之和。文件变化、读取失败和检查不完整均不能视作相同。`DESTINATION_CONTENT_MISMATCH` 和 `DESTINATION_SIZE_MISMATCH` 按冲突策略分别给出错误或提醒。`SOURCE_CHANGED`、`DESTINATION_CHANGED`、`SOURCE_HASH_FAILED`、`DESTINATION_COMPARE_FAILED` 表示无法可靠判断该项。

### 双端协作

能力 `archivePreflight` 增加 `contentVersion=1`、`contentAlgorithm=sha256`、`contentSource`、`contentDestination` 和 `contentPeer`。先预约临时预检会话并核对响应中的 `contentVersion`。HTTP 使用下表中的原接口，gRPC 用对应的下划线字段，16 字节批次令牌与 32 字节摘要在 HTTP 中以十六进制表示。

- 推送时，每一批预约一个 `destination` 会话，附上预检 ID 调用目标检查，`contentMode` 为 `probe`。无候选就直接完成。有候选时，目标返回 `batchToken` 和从零开始的有序 `candidates`。源端只计算这些项，向相同接口提交 `contentMode=compare`、`batchToken` 和 `digests`。每项含 `index`、`bytesRead` 及 `sha256` 或 `error`。目标在读文件前核对完整的序号列表。
- 拉取时，源扫描请求同时指定 `compareContent=true` 和 `includeManifest=true`。对每个非空清单批次，接收端在另一连接向 `/service/file/archive/preflight/select` 提交 `preflightId`、`batchToken` 和升序 `indexes`，gRPC 使用 `SelectArchivePreflightEntries`。没有候选也提交空列表。原流下一条 `digestBatch=true` 事件携带同一令牌与摘要。未收到对应批次就不能接受最终汇总。
- 批次绑定会话与用户，选择或比较只可消费一次，不能通过选择请求追加路径。等待选择最多 120 秒。推送等待源端摘要时，客户端轮询状态可续期 120 秒的等待窗口。取消会丢弃未完成批次。状态与 WSS 只展示进度，不发布逐文件摘要或批次令牌。
- 进度新增 `selecting_candidates`、`hashing_source`、`hashing_destination`、`comparing_content`。`candidateFiles`、`candidateBytes`、`comparedFiles`、`sourceHashedBytes` 和 `destinationHashedBytes` 是累计计数。快照可以跳过短阶段，最终分类以报告为准。


## 定位冲突与导出报告

在文件列表或服务器间传输页完成预检后，可按严重程度、来源和类型筛选。点「查看样例」定位到一组，再用归档内相对路径或代码搜索该组的样例。点「清除筛选」恢复全部分类。搜索只查已保留的样例，找不到某个文件名并不能证明它没有问题。

例如目标端已有普通文件 `bin`，本次要解出 `bin/clang.exe`。以下样例说明第一段 `bin` 必须是目录。应检查该位置或另选目录，允许覆盖也不能消除这项冲突。

```json
{
  "origin": "DESTINATION", "severity": "ERROR", "code": "DESTINATION_TYPE_CONFLICT",
  "entry": "bin/clang.exe", "entryOmitted": false,
  "conflictSegment": 0, "expected": "DIRECTORY", "actual": "REGULAR"
}
```

- `conflictSegment` 从 0 开始，按 `/` 分段。目录类型冲突可能同时影响许多条目，统计按受影响条目计数。根目录本身冲突时没有条目路径。`expected` 和 `actual` 使用 `REGULAR`、`DIRECTORY`、`SYMBOLIC_LINK`、`REPARSE_POINT`、`OTHER`。硬链接落盘为普通文件。检查不沿软链接进入目录。
- `DESTINATION_EXISTS` 表示已有同名普通文件，明确允许覆盖时为提醒。`LINK_TARGET_NOT_SELECTED` 提示需把链接目标一起选入归档，`LINK_CYCLE` 表示链接成环。预检不改名、不删除、不覆盖，也不会代替用户发起正式传输。
- 「复制相对路径」只复制该条目的归档内名称。「重新预检」按当前表单重新发送预检请求。变更选择或传输参数会清除旧报告。取消后没有可导出的最终报告。
- 「导出 JSON 报告」在浏览器本地下载所有已返回的分类与样例，忽略界面筛选。报告可能含敏感文件名，分享前请检查。报告不附带源目录、目标绝对路径、URL、凭据、会话 ID 或请求原文。服务端不增加报告存储。命令行可直接重定向标准输出，保留标准错误上的进度。例如

```powershell
netdisk upload --server https://localhost:8443 --username user --archive --preflight --source "D:\LLVM\bin" --destination "E:\incoming" > preflight.json
```

### 如何核对统计

`archivePreflight` 新增 `issueSummaryVersion = 1`、`issueContext = true`、`maxIssueGroups = 64`。gRPC 对应字段为 `issue_summary_version`、`issue_context`、`max_issue_groups`。原接口版本、状态和命令退出码不变。以下字段在 HTTPS 和命令行 JSON 中使用驼峰名称，gRPC 使用下划线名称。计数在 JSON 中是十进制字符串，在 gRPC 中是无符号整数。

| 字段 | 含义 |
| --- | --- |
| `issueGroups` | 按 `origin`、`severity`、`code` 分组。`count` 为该组已知数量，`retained` 为保留样例数。来源可为 `SOURCE`、`DESTINATION`、`TRANSFER` 或 `UNKNOWN` |
| `issueGroupsComplete` | 为真时，各组 `count` 之和等于错误和提醒总数。为假时，分类只覆盖已知部分，仍以顶层总数为准 |
| `issues` | 最多 100 条。优先为各组保留一条，额外位置优先给错误，同类保留较早的样例。超过 64 组时可用新错误替换提醒组，并标记分类不完整 |
| `omittedIssues` | `errors + warnings - issues.length`，不依赖分类是否完整 |
| `omittedPaths` | 已知被省略的名称数。相对名超过 256 个 UTF-8 字节或无法安全显示时留空，样例标记 `entryOmitted`，不返回冲突段号。这一计数可与省略的问题重叠，不可相加 |

目标端每批返回独立统计。合并时累加分类计数，重复的全局能力或根目录问题只计一次。正常传输过程中不会保存额外清单。旧端的样例归入 `UNKNOWN`，若旧报告有截断，分类标记为不完整，无法推断旧端省略了哪些路径。分类不完整不改变 `BLOCKED` 等原始业务结论。每个源流事件或独立报告上限为 256 KiB。

## 接口与边界

已登录普通用户与管理员可请求。能力 `archivePreflight` 或 `archive_preflight` 的版本为 1。HTTP 均使用 POST 和 JSON 请求，gRPC 见 [transfer.proto](../proto/netdisk/transfer/v1/transfer.proto)。

| HTTPS | gRPC | 说明 |
| --- | --- | --- |
| `/service/file/archive/preflight/source` | `PreflightArchiveSource` | `selection` 复用归档下载参数，`includeManifest` 默认关闭。按 NDJSON 或服务端流返回进度，最后一条为 `summary` |
| `/service/file/archive/preflight/destination` | `PreflightArchiveDestination` | 独立检查一批相对名称，含 `directory`、`method`、`codec`、可选 `level`、`links`（off/error/copy）、`confirmed`、`entries`。空批检查根目录和能力 |
| `/service/transfer/preflight/upload` | `PreflightBatchUpload` | 复用后台上传参数，省略任务 ID |
| `/service/transfer/preflight/extract` | `PreflightDownloadAndExtract` | 复用后台拉取或解包参数，省略任务 ID |

源端示例请求如下。

```json
{"selection":{"paths":["D:\\LLVM\\bin"],"method":"tar","preserveLinks":true},"includeManifest":false}
```

仅需检查解包目标时才传输清单。清单项为相对名称 `name`、类型 `kind`、字节数 `size` 和相对链接目标 `target`。消费者每次处理一批，等待目标检查后再继续取数。没有完成汇总或流异常结束均不能作为成功。目标端不执行链接操作。使用临时会话时，可在同一网盘和账号下经另一协议查询或取消。无法从部分清单恢复扫描。

每次至多选择 10,000 项，最多枚举 1,000,000 项。清单每批上限 256 项、256 KiB，HTTP 请求上限 1 MiB。每个服务实例同时最多有 4 个源扫描或服务器间检查，每个账号 1 个，另有 8 个目标检查名额。文件操作交给有界工作池，等待网络时不占文件工作许可。保留链接需要沿用完整的有界链接索引，生成首批前可能需要遍历整个选择范围。

默认预检只查元数据并尝试打开普通文件，不读文件正文，不计算内容摘要。所有预检都不执行压缩或解包，不创建目标目录、暂存文件、归档票据、任务历史或上传回执。登录和常规服务运行仍可能访问账户库。取消或断开可停止等待，已经开始的文件操作可能继续到下一次取消检查。正式传输按当时的权限、文件身份、链接关系和目标状态重新检查。磁盘余量变化、链接创建权限、文件中途变化和内容损坏均可能导致正式传输失败。

## 查看进度和取消

网页选择「归档预检」后显示当前阶段、已枚举、已扫描和目标已核对的条目数。枚举包含建立链接索引时发现的项目。扫描按源端逐项检查计数。核对数来自消费清单的目标端。三个数字可能不同，无需相加。进度中的错误和提醒来自最新源端快照与本地已完成的目标检查，重复快照不累加。部分空间提醒在最后汇总时才能确定。检查结果以原请求最后的完整报告为准。扫描前无法得知整棵目录树的项目总数，界面只显示经过时间和平均处理速度，不估算剩余时间。

选择「取消预检」后，网页会停止读取原响应，另发取消请求并核对终态。即使还在等待预约响应，网页拿到 ID 后也只会取消这一次预约。更改选择或传输设置会清空旧结果，尽力取消上一次检查。网络断开、令牌过期、远端无法确认或对端只支持旧接口时，请留意页面提示。重新预检前可能需要等待原操作退出。断开 WSS 不会取消预检。

原生 `--preflight` 的最终报告和退出码保持不变。进度行写入标准错误，`type` 为 `preflight`，附有 `elapsedMs`，可计算时还会提供 `entriesPerSecond`。按 Ctrl+C 退出码为 130。原生上传在本机枚举源文件，向目标发送受限的清单批次，内容模式另发送入选项的摘要。本机进度没有远端会话 ID。服务器间拉取由发起端转发源端进度，在取消时使用独立的短控制请求联系对端。目标批次中断、旧端不支持确认或收不到终态时，`remoteUnconfirmed` 为真表示无法确认远端已经停止。

### 临时会话协议

新增能力 `archivePreflight.sessionVersion = 1`、`progressWebSocket` 与 `cancellation`。gRPC 字段为 `session_version`、`progress_web_socket` 和 `cancellation`。原预检接口版本仍为 1。旧客户端可直接发送原请求。新网页遇到仅支持原预检的网盘会保留原有的流式计数或等待最终结果。新原生端在旧服务未实现预约接口时回退，已启动的预检不会自动重发。

| HTTPS POST | gRPC | 操作 |
| --- | --- | --- |
| `/service/file/archive/preflight/open` | `OpenArchivePreflight` | `{"kind":"source"}` 预约一次操作 |
| `/service/file/archive/preflight/status` | `GetArchivePreflightStatus` | `{"preflightId":"…"}` 获取最新快照 |
| `/service/file/archive/preflight/cancel` | `CancelArchivePreflight` | 同一 ID 可重复取消，终态保持不变 |

1. 用 `source`、`destination`、`upload` 或 `extract` 预约源扫描、单批目标检查、服务器间推送或拉取检查。预约只接收操作种类。HTTP ID 为 32 位小写十六进制，gRPC 引用和快照的 `preflight_id` 为 16 字节。
2. 在对应的原预检请求中加入 `Netdisk-Preflight-Id` 头或 gRPC `netdisk-preflight-id` 元数据，两者都使用十六进制文本。ID 只能由同一账号在同一实例上绑定一次。内容比较在这次绑定内使用一次性批次令牌继续，不能换用其他清单。所有接口仍需正常鉴权。格式错误、找不到或不属于当前账号、种类不匹配或已被使用分别返回 HTTP 400、404、409，对应 gRPC INVALID_ARGUMENT、NOT_FOUND、FAILED_PRECONDITION。名额耗尽返回 HTTP 503 或 gRPC RESOURCE_EXHAUSTED。
3. 需要通知时，使用现有任务列表 WSS `/webSocket/transferTasks/websocket`，第一条消息为 `{"action":"subscribePreflight","version":1,"preflightId":"…"}`。浏览器沿用票据认证并加上 `username`。每个连接只订阅一次。首帧为当前快照，后续每约 500 ms 检查变化，空闲约 10 秒发心跳。单账号最多 4 个预检订阅，实例上限 64 个。重连只取最新状态。WSS 不可用时可低频查询状态。网盘间仅给出 gRPC 端口时直接查询 gRPC 状态。
4. `type=preflight` 的通知和状态响应具有相同的进度字段。按 ID 和递增的 `sequence` 忽略旧帧，允许中间序号跳过。`phase` 依次可能出现 `preparing`、`indexing_links`、`resolving_links`、`enumerating`、`checking_destination`、`finalizing`，源扫描与目标检查可能交替。`enumerated`、`scanned`、`checked`、文件与链接计数、字节数和问题数使用十进制字符串，gRPC 为 uint64。快照不包含路径、登录凭据、清单或具体问题。
5. `RESERVED` 在 30 秒内可启动，每账号最多 2 个，实例最多 64 个，不占扫描名额。启动后为 `RUNNING`，不设扫描总时限。取消中的 `CANCELLING` 仍可能等待正在执行的文件系统调用。收到 `CANCELLED`、`FAILED` 或 `COMPLETED` 时，该实例的预检名额已释放。正常检查发现冲突也会进入 `COMPLETED`，业务结论仍为 `BLOCKED`。终态快照保留约 30 秒，按访问清理，超过 256 条优先淘汰最早结束的记录。服务重启后失效。

预检没有独立的后台执行任务，状态查询不能取回最终报告。即使快照显示 `COMPLETED`，原响应中途丢失时也应重新预检。预检 ID 不可用于开始、恢复或停止正式传输。

## 验证

使用独立临时账户、测试证书和本机回环。测试目录所在卷需要支持硬链接和文件软链接。

```powershell
python -B tests/archive_content.py build/p40/ON/tools/netdisk/netdisk.exe --grpc --previous build/p39/ON/tools/netdisk/netdisk.exe
python -B tests/archive_content.py build/p40/OFF/tools/netdisk/netdisk.exe
python -B tests/archive_conflicts.py build/p40/ON/tools/netdisk/netdisk.exe --grpc --browser
python -B tests/archive_preflight.py build/p36/ON/tools/netdisk/netdisk.exe --grpc --browser
python -B tests/archive_preflight.py build/p36/OFF/tools/netdisk/netdisk.exe --browser
python -B tests/preflight_sessions.py build/p36/ON/tools/netdisk/netdisk.exe --grpc --signals --expiry --lifecycle build/p36/ON/netdisk-server-test.exe --p35 build/p35/ON/tools/netdisk/netdisk.exe
python -B tests/preflight_sessions.py build/p36/OFF/tools/netdisk/netdisk.exe --signals
python -B tests/preflight_sessions.py build/p36/ON/tools/netdisk/netdisk.exe --grpc --large --signals
```

可附加 `--previous <旧版程序>` 验证旧端不会意外启动传输。指定 `--llvm-bin <目录>` 可用指向 `clang.exe` 的四个相对软链接核对数据量与复制上界，测试只检查该目录的元数据。测试中的实际上传和解包使用临时目录内自行生成的样本。
