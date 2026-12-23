# 原生客户端远端文件查询

使用 [netdisk verify](integrity-verification.md) 比较现有文件或目录的完整内容与链接关系。

`netdisk ls` 列出远端目录的直接子项，`netdisk find` 按名称查找，`netdisk stat` 查询单个文件或目录的属性。三条命令只读，不创建本地任务。查看本机未完成的传输仍使用 `netdisk upload list` 和 `netdisk download list`。

## 使用方法

默认通过 HTTPS 登录和查询。交互时按提示输入密码，使用脚本时可用 `--password-stdin` 从标准输入读取一行。证书配置见[原生文件下载](native-download.md)。

```powershell
netdisk ls --server https://localhost:8443 --username user
netdisk ls --server https://localhost:8443 --username user --path "D:\资料"
netdisk stat --server https://localhost:8443 --username user --path "D:\资料\报告.pdf"
```

使用 gRPC 时仍从 `--server` 指定的 HTTPS 地址登录，随后连接同一主机上的 gRPC TLS 端口。客户端需要启用 gRPC 构建，服务端需要开启对应监听。

```powershell
netdisk ls --server https://localhost:8443 --username user --protocol grpc --grpc-port 8444 --path "D:\资料"
netdisk stat --server https://localhost:8443 --username user --protocol grpc --grpc-port 8444 --path "D:\资料"
```

- `ls` 默认查询虚拟路径 `root`，枚举服务端根目录。传入普通文件时返回该文件一项。空目录成功时不输出记录。
- `stat` 要求指定 `--path`，不接受虚拟路径 `root`。三条命令均使用服务端绝对路径。Windows 也接受 `D:` 这样的盘符。
- 普通用户和管理员可以查询服务账号可访问的路径。暂存文件和上传任务数据库等保留路径不出现在列表中，直接查询这些路径会被拒绝。
- 三条命令均可使用 [`--work-mode`](../README.md#工作调度)，默认 `auto`。按 Ctrl+C 取消。登录和单次属性查询有 60 秒超时，目录与搜索流没有固定的总时限。

## 检查链接关系

在 `ls`、`stat` 或 `find` 后加 `--inspect-links` 可检查目录项本身。该模式默认关闭，无须启用服务器的 `--allow-archive-links`。以下命令先查找 LLVM 文件别名，再查看某个别名的目标，最后比较两个普通文件是否具有相同身份。

```powershell
netdisk ls --server https://localhost:8443 --username user --path "D:\LLVM\bin" --inspect-links
netdisk find --server https://localhost:8443 --username user --path "D:\LLVM" --name clang --type symlink --recursive
netdisk stat --server https://localhost:8443 --username user --path "D:\LLVM\bin\clang-cl.exe" --inspect-links
netdisk stat --server https://localhost:8443 --username user --protocol grpc --grpc-port 8444 --path "D:\SDK\a.exe" --same-file-as "D:\SDK\b.exe"
```

- 软链接的 `linkInfo.kind` 为 `SYMBOLIC_LINK`。仅 `stat` 尝试返回 `linkInfo.target`，内容为链接自身记录的相对路径。绝对目标、设备路径、保留名称、无效文本和超过 4096 个 UTF-8 字节的目标会省略。不会访问目标来判断它是否存在。断链或循环链接也可能返回目标文本。
- 普通文件的类型为 `REGULAR`。可用时，`hardLinkCount` 是包含当前名称在内的链接总数，可能包括其他目录中的名称。目录为 `DIRECTORY`。Windows 联接点等重解析点为 `REPARSE_POINT`，其他特殊文件为 `OTHER`。
- `stat --same-file-as PATH` 自动启用链接查询，两个路径都必须是当前用户可查询的普通文件。结果中的 `sameFile` 为布尔值。不同名称引用同一文件时为真，独立复制的文件即使内容相同也为假。比较不读取正文，不输出原始文件 ID。文件系统不能可靠比较时请求失败。
- 使用真实目录作为起点。查询不进入目录链接或联接点，不经链接解析中间路径。Windows 下仅支持本地盘符路径。检查模式保守隐藏 `uploads.db`、`uploads.db-*` 和上传、下载暂存名称，并检查上传数据库及其日志的硬链接别名。
- 查询结果只反映读取时的状态。是否可以[保留链接](archive-links.md)取决于完整的归档选择、路径和接收端。选择文件软链接时，还要选择中间链接和最终目标。

## 按名称搜索

`find` 必须给出远端绝对目录和非空的名称子串。默认仅查直接子项。下面第一条命令查找当前目录中名称含「发票」的普通文件，第二条命令递归查找名称含 `Docs` 且大小写一致的目录。

```powershell
netdisk find --server https://localhost:8443 --username user --path "D:\资料" --name 发票 --type file
netdisk find --server https://localhost:8443 --username user --protocol grpc --grpc-port 8444 --path "D:\资料" --name Docs --recursive --type directory --case-sensitive --max-depth 6 --limit 200
```

| 命令行 | HTTPS 请求字段 | 含义 |
| --- | --- | --- |
| `--path` | `path` | 搜索起点，拒绝虚拟路径 `root`、普通文件和链接路径 |
| `--name` | `name` | 1～256 个 UTF-8 字节。只匹配末级名称，空格按原样保留，`*`、`?` 等均为普通字符 |
| `--type` | `type` | `all`（默认）、`file` 或 `directory`。另支持 `symlink` 和 `hardlinked`，命令行自动启用链接查询。筛选文件时仍可递归进入目录 |
| `--case-sensitive` | `caseSensitive` | 默认 `false`，仅忽略 ASCII 字母大小写。其他字符按原文匹配 |
| `--recursive` | `recursive` | 默认 `false`。开启后按深度优先顺序搜索 |
| `--max-depth` | `maxDepth` | 1～64，默认 32。直接子项深度为 1，边界目录自身仍可命中 |
| `--limit` | `limit` | 1～10,000，默认 1,000。搜索结果按枚举顺序返回 |

不读取文件正文，也不建立索引。每次最多扫描 1,000,000 项。默认跳过软链接和 Windows 重解析点，开启链接查询时可返回这些目录项。两种模式都只递归进入真实目录。保留路径、无法读取或已消失的子项会被跳过并计数。跳过的目录只计一次。搜索起点不可用时直接报错。目录在搜索期间可能变化。中止或重试后从头扫描。

`find` 的标准输出与 `ls` 一致。进度和结果摘要写到标准错误。脚本应检查退出码，空结果也可能是完整成功。

| 退出码 | 含义 |
| --- | --- |
| 0 | 完整搜索，无跳过 |
| 1 | 参数、鉴权、传输、解析或执行失败 |
| 2 | 搜索流正常结束，但受到数量、深度、扫描上限限制，或有项目被跳过 |
| 130 | 用户中断 |

## 读取结果

标准输出每行一个 UTF-8 JSON 对象。登录提示和错误写入标准错误流。`ls` 不排序、不递归，按服务端枚举顺序输出。目录变动可能影响结果，枚举不创建文件系统快照。

```json
{"fileName":"报告.pdf","absolutePath":"D:/资料/报告.pdf","isDirectory":false,"fileSize":"104857600","lastModifiedMs":"1781234567000","isRegularFile":true}
```

| 字段 | 含义 |
| --- | --- |
| `fileName` | 文件名或目录名，卷根目录可能为空 |
| `absolutePath` | 服务端绝对路径，可传给 `stat` 或下载命令 |
| `isDirectory` | 是否为目录 |
| `fileSize` | 字节数的十进制字符串，零字节为 `"0"`，未知为 `null`。卷根目录可返回卷容量 |
| `lastModifiedMs` | 修改时间的 Unix 毫秒值，以十进制字符串表示，沿用服务端的未知值 `"0"` |
| `isRegularFile` | 仅 `stat` 提供，表示是否为普通文件 |

**仅退出码 0 表示结果完整。** 失败为 1，主动中断为 130。出错前可能已有部分记录写入标准输出。若后续操作需要完整列表，应先检查退出码。重试会从头枚举。

```powershell
$rows = netdisk ls --server https://localhost:8443 --username user --path "D:\资料"
if ($LASTEXITCODE -ne 0) { throw "目录查询未完成" }
$rows | ConvertFrom-Json | Select-Object fileName, fileSize, absolutePath
```

以上脚本为方便检查退出码，将结果保存在内存中。处理大型目录可逐行消费，并把依赖完整列表的操作留到退出码确认之后。

## 双协议接口

| 操作 | HTTPS | gRPC |
| --- | --- | --- |
| 枚举 | `POST /service/file/list` | `Transfer.ListFiles` |
| 搜索 | `POST /service/file/search` | `Transfer.SearchFiles` |
| 属性 | `POST /service/file/info` | `Transfer.GetFileInfo` |

HTTPS 请求带 `username`、`Token` 和 `Content-Type: application/json`，请求体上限 256 KiB。普通列表及属性查询仅含字符串字段 `path`。用 `GET /service/capabilities` 中的 `listFiles`、`getFileInfo` 判断新接口是否可用。gRPC 沿用 [v1](../proto/netdisk/transfer/v1/transfer.proto) 的 `list_files`、`get_file_info` 和 Bearer 鉴权。两种协议都在请求开始时鉴权。

```json
{"path":"D:\\资料"}
```

HTTPS 属性查询返回单个 JSON 对象。HTTP/1.1 列表使用 `application/x-ndjson` 和分块传输，先逐项写出与 CLI 相同的列表记录，再单独发送一行结束记录。例如空目录只返回下列记录和换行。

```json
{"end":true,"count":"0"}
```

`count` 是此前已发送的记录总数。客户端按换行解析，允许网络分段跨越 UTF-8 字符或记录边界。必须同时满足计数相符、结束记录唯一且在最后、HTTP 正常结束。CLI 不打印结束记录。gRPC 空目录可直接结束，客户端读取至流末尾后还须检查最终状态为 `OK`。

服务端每批最多 128 项且编码后不超过 256 KiB。两种协议各自限制每个服务实例最多同时持有 32 个列表游标。等候网络写完成期间释放文件工作许可。首批读取失败时 HTTP 返回错误状态，已经开始发送后遇错则中断响应。

### 链接查询扩展

HTTPS 能力字段 `fileLinks` 和 gRPC 的 `file_links` 声明版本 1，`inspect` 与 `compare` 分别表示支持检查链接和比较身份。客户端显式请求这些操作时先检查所选协议的能力，旧服务器缺少能力时会报错。网页隐藏相应控件。原 Java 接口不变。

三种查询请求均可增加 `inspectLinks: true`，gRPC 使用 `inspect_links`。启用后每项增加 `linkInfo`，gRPC 对应 `FileInfo.link_info`。搜索类型 `symlink` 和 `hardlinked` 要求启用链接查询。比较时在属性请求中同时给出 `sameFileAs`，gRPC 对应 `same_file_as`，返回的 `same_file` 有独立的字段存在标记。

```json
{"path":"D:/SDK/a.exe","inspectLinks":true,"sameFileAs":"D:/SDK/b.exe"}
```

```json
{"fileName":"a.exe","absolutePath":"D:/SDK/a.exe","isDirectory":false,"fileSize":"377","lastModifiedMs":"1781234567000","isRegularFile":true,"linkInfo":{"kind":"REGULAR","hardLinkCount":"2"},"sameFile":true}
```

### 搜索流

`GET /service/capabilities` 的 `fileSearch` 和 gRPC 能力字段 `file_search` 声明版本 1 及三项上限。gRPC 使用 `SearchFilesRequest`，`case_sensitive` 和 `max_depth` 对应上表中的驼峰字段，`type` 对应 `FileSearchType` 枚举。下面是一次 HTTPS 搜索请求与可能的 NDJSON 响应。每条记录以换行结束。

```json
{"path":"D:/资料","name":"报告","type":"file","recursive":true}
```

```jsonl
{"type":"progress","scanned":"512","matched":"0","skipped":"0"}
{"type":"file","file":{"fileName":"报告.pdf","absolutePath":"D:/资料/报告.pdf","isDirectory":false,"fileSize":"377","lastModifiedMs":"1781234567000"}}
{"type":"end","scanned":"753","matched":"1","skipped":"0","truncated":false,"reason":"COMPLETED"}
```

`scanned`、`matched`、`skipped` 为累计值，HTTPS 使用十进制字符串。`COMPLETED` 表示遍历结束，仍需单独检查 `skipped`。`RESULT_LIMIT`、`DEPTH_LIMIT`、`SCAN_LIMIT` 分别表示受结果数、深度或扫描量限制，此时 `truncated` 为真。HTTPS 必须有唯一的末尾 `end` 及正常结束的正文。gRPC 每批均携带累计值，最后一批有且仅有一个 `summary`，之后还需收到 `OK`。空结果也有摘要。

两种协议共用搜索配额，每个服务实例最多 8 路、同一账号最多 2 路，列表配额单独计算。每次交给文件工作池最多检查 512 项，最多返回 128 项且编码后不超过 256 KiB。连续未命中时仍继续遍历，约每 500 ms 在批次边界报告进度。等待客户端接收时不占用文件工作许可。

### 错误对照

| 情况 | HTTPS | gRPC |
| --- | --- | --- |
| 未认证 | 401 | UNAUTHENTICATED |
| 无权限或受保护路径 | 403 | PERMISSION_DENIED |
| 空路径、相对路径、内嵌 NUL | 400 | INVALID_ARGUMENT |
| 路径不存在 | 404 | NOT_FOUND |
| 不支持的枚举对象 | 412 | FAILED_PRECONDITION |
| 单条记录超限 | 413 | RESOURCE_EXHAUSTED |
| 游标或工作队列已满 | 503 | RESOURCE_EXHAUSTED |

## 网页文件管理

「列表设置」中的「显示链接信息」会重新读取目录。启用后可按软链接或硬链接筛选、递归搜索。单选软链接可刷新属性查看相对目标，网页不会自动预览或直接下载链接目标。选中两个普通文件后可点「比较文件身份」。另勾选「打包下载时保留文件软链接和硬链接」后，单选软链接时会读取其属性。若目标是当前列表中能按名称明确匹配的同目录文件，可点「同时选择目标」。网页不会自动扩充打包范围。

「文件管理」与上传模块共用一次能力查询。服务端声明 `listFiles: true` 时，网页从列表流接收记录，在等待期间显示已读数量和最多 100 项只读预览。选择、下载和向当前目录上传文件要等结束记录及 HTTP 正文校验成功。读取期间可取消或直接转到其他路径。中断、计数不符或其他错误会丢弃本次预览，保留上次成功加载的目录和选择，可从头重试。

- 全部项目按名称、修改时间、大小或扩展名排序后，每页显示 100 项。页码输入框支持直接跳转。「全选本页」和「取消本页选择」只作用于当前页。排序和翻页保留其他页的选择，打开新目录或重新加载成功后清除选择。
- 点击已选数量可以跳到操作区。「复制路径」按选择顺序复制绝对路径，每行一项。「列表设置」可选择压缩格式和级别。「下载压缩包」按点击时的选择生成清单，允许混选文件和目录。单个目录也可通过这一入口打包。
- 服务端声明 `browserArchiveDownload: true` 时，[浏览器归档下载](native-archive-download.md#浏览器归档下载) 通过 HTTPS 正文提交清单，含选项的 UTF-8 JSON 上限为 1 MiB。超过上限请分批下载。准备期间可点「取消准备」，更改选择、压缩设置或切换目录也会取消准备。已经交给浏览器的下载由下载管理器控制。
- 服务端声明 `getFileInfo: true` 时，单选后可用「刷新属性」重新查询并更新列表。没有权限或项目已消失时，先刷新目录或取消选择。属性查询不会自动按行发送。
- 新协议的大小和时间按十进制整数读取。列表按页渲染，完整元数据仍保留在浏览器内存中用于全局排序。分页没有减少服务端枚举量。

### 筛选与递归搜索

输入名称、切换类型或大小写选项，立即对已读完的整个目录筛选，再排序分页。改变筛选条件会清除旧选择。按 Esc 或「清除筛选」返回原目录和页码。路径栏仍用于直接转到目录。

打开具体目录且服务端声明 `fileSearch` 后，可勾选「包含子目录」，按回车或点「搜索」。网页使用 1,000 项和 32 层的默认限制。搜索时只读预览首批结果，支持停止。切换目录、修改条件或取消时忽略旧请求的后续结果。收到完整结束记录后才能选中结果。服务端明确截断或跳过项目时，页面显示相应提示。

递归结果列出所在目录。点击「打开所在目录」可跳到项目所在页并选中它。可继续使用属性、预览、复制路径和下载。支持递归搜索的旧服务端仍使用原有归档布局，多个同名项目须分开打包。没有递归搜索能力时只在本地筛选当前目录，浏览器不会逐个请求子目录。

服务端同时声明浏览器归档和[保留目录结构](native-archive-download.md#保留目录结构)能力时，递归搜索结果的「下载压缩包」默认勾选「保留目录结构」。归档以搜索起点为基目录，可同时打包不同目录中的同名文件。预览显示前 20 个选中项在归档中的路径。选中目录会包含全部可归档子项，包括没有命中搜索条件的文件。请避免同时勾选目录和其中的项目。取消勾选可使用原有顶层布局。普通列表、单文件「下载」和批量下载链接保持原有行为。

### 兼容性

普通下载、图标预览、压缩下载和列表分别判断能力。`browserFileDownload` 和 `browserFilePreview` 启用[浏览器下载与预览](native-download.md#浏览器下载与预览)。普通下载与压缩下载共用准备提示和取消操作。切换选择、关闭大图或离开页面时，网页取消相应的预览请求并释放图片。

单选目录时，网页独立检查 `batchDownloadLinks`。支持时可创建[批量下载链接](batch-download.md)，下载工具通过 HTTPS 按编号获取各个文件。登录后可查看和撤销本人的有效任务。

原 Java 版和未声明相应能力的旧 C++ 版沿用原 GET。普通下载使用 `download`，预览使用 `fileIcon`。压缩下载单目录使用 `download?useZip=true`，其他选择使用 `batchDownload/zip`。「获取批量下载链接」使用旧版 `batchDownload`。旧地址中包含登录信息和编码路径，请勿分享。页面对超过 7,000 个字符的旧版下载地址提示分批下载。新接口出错不会重发旧版请求。

能力接口返回 404 或有效能力中没有启用 `listFiles` 时，网页沿用原 Java 版的 `POST /service/file/listFiles`，接收完整 JSON 数组后再分页。该接口无法完整表达枚举错误。旧版数字超出 JavaScript 安全整数范围时显示「无法获取」。普通上传仍使用 `POST /service/file/checkFileExists`。鉴权失败、服务不可用、能力格式错误和新列表接口的查询失败均不会自动降级。原生 HTTPS 查询仍要求服务端提供严格查询接口。原 gRPC 消息和字段编号不变。

## 回归测试

[测试脚本](../tests/native_files.py) 使用临时目录、临时用户数据库和回环 TLS 证书。需要 Python、OpenSSL 和在测试目录创建文件软链接、硬链接的权限。gRPC 测试还需要 `protoc`、`grpcio` 和 `protobuf`。

```powershell
python -B tests/native_files.py build/p10/ON/tools/netdisk/netdisk.exe --grpc --signals --lifecycle build/p10/ON/netdisk-server-test.exe
python -B tests/native_files.py build/p10/OFF/tools/netdisk/netdisk.exe --signals
```

[搜索测试](../tests/native_find.py) 核对双协议结果、中文路径、链接与保留路径、权限、进度和截断。`--large` 在临时目录创建 10 万个文件，并测试慢客户端、跨协议配额、断连和恢复。

```powershell
python -B tests/native_find.py build/p30/ON/tools/netdisk/netdisk.exe --grpc --large --signals
python -B tests/native_find.py build/p30/OFF/tools/netdisk/netdisk.exe
```

没有控制台时去掉 `--signals`。`--lifecycle` 使用测试服务器验证 32 个慢列表、过载拒绝、断连恢复及列表与搜索仍在传输时的停机。脚本同时核对旧网页接口、双协议记录、长路径换批、万项目录、截断响应、错误计数与 gRPC 最终错误。

网页测试使用 Node.js 24 和 Edge。先在 `frontend` 目录执行 `npm ci` 和 `npm run publish`，然后重新构建程序。在仓库根目录运行以下命令。脚本在回环 TLS 上逐页比对万项目录与原生客户端结果，用受控响应模拟跨字符分片、迟到回调、异常结束和旧版 Java、C++ 字段。

```powershell
python -B tests/browser_files.py build/p12/ON/tools/netdisk/netdisk.exe --grpc
python -B tests/browser_files.py build/p12/OFF/tools/netdisk/netdisk.exe
python -B tests/browser_upload.py build/p12/ON/tools/netdisk/netdisk.exe
python -B tests/browser_upload.py build/p12/OFF/tools/netdisk/netdisk.exe --legacy
```
