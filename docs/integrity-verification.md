# 文件及目录完整性核验

用 `netdisk verify` 独立检查当前文件或目录。核验只读取文件和目录信息，即使从未传输过也可以使用。程序不会主动改写元数据、创建暂存文件、修复或删除内容。读取可能由文件系统更新访问时间。

## 选择核验位置

| `--mode` | `--source` 所在位置 | 比较对象 |
|---|---|---|
| `local` | 运行命令的机器 | 本机路径或 `--sha256` |
| `local-server` | 运行命令的机器 | 网盘路径 |
| `server-local` | 网盘 | 运行命令的机器上的路径 |
| `server` | 网盘 | 同一网盘路径或 `--sha256` |
| `server-peer` | 网盘 A | 网盘 B 路径，由 A 连接 B |

每条命令显式指定模式和绝对源路径。给出 `--destination` 或 `--sha256` 中的一项。目录直接以两个指定位置为根，文件名可以不同。归档解压到目标父目录后，请确认实际生成的子目录。缺失、多余按源到目标的方向判断。

```powershell
netdisk verify --mode local --source "D:\Downloads\empty.bin" --sha256 e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855
netdisk verify --mode local --source "D:\LLVM\bin" --destination "E:\Backup\bin"
netdisk verify --mode local-server --server https://server-a:8443 --username user --source "D:\LLVM\bin" --destination "E:\Backup\bin" --protocol grpc --grpc-port 8444
netdisk verify --mode server-peer --server https://server-a:8443 --username user --peer https://server-b:9443 --peer-username backup --peer-protocol grpc --peer-grpc-port 9444 --source "E:\Backup\bin" --destination "F:\Archive\bin"
```

- 本机模式不登录、不启动监听。工作池沿用 `--work-mode auto|compact|dedicated|shared`。默认使用 auto。
- 网盘模式使用 HTTPS 登录，控制协议通过 `--protocol http|grpc` 选择，默认 http。选 gRPC 需提供对应的 TLS 端口。两台服务器的控制协议和对端协议可独立选择。需要两端支持核验，新客户端发现旧服务器缺少能力时停止，不会自动改用全文下载。
- `--tls-ca-file` 为客户端指定 PEM 信任集。跨服务器时 A 还需信任 B 的证书。只在可信执行端使用对端核验，A 会收到对端令牌。A 禁用出站 TLS 验证时拒绝执行。两端均需登录且通过服务端权限检查。
- 单服务器模式使用 `--proxy-type http|socks5`、`--proxy-host`、`--proxy-port`、可选 `--proxy-username` 和 `--tls-hello-record-bytes`。双服务器模式中，这组参数用于对端登录和 A 到 B 的连接。连接 A 的参数前加 `control-`，如 `--control-proxy-host`。未给出对端分段值时 A 沿用其出站默认值。
- 密码默认交互输入。使用 `--password-stdin` 时依次提供本端账号、对端账号、对端 SOCKS5 及控制连接 SOCKS5 密码，每行一个，跳过未配置项。命令行不接收密码值。

## 核验规则

1. 按 UTF-8 相对路径逐项精确匹配，保留大小写和 Unicode 原文，目录本身也参与比较。目标不存在时报告缺失，源不存在时无法完成核验。默认检查多余项，`--ignore-extra` 将其降为提醒，仍统计数量。
2. 类型或长度不同就记录差异。其余配对的普通文件完整读取并计算 SHA-256，即使两端时间相同。空文件检查可读性和长度。单文件指定摘要接受大小写十六进制，并返回小写实际值。
3. 硬链接只比较核验范围内的分组关系。默认 `--hard-links strict` 检查拆分与合并。`--hard-links content` 保留提醒，内容一致时允许通过。同端同一身份及稳定版本在本次核验中复用摘要。跨端只交换临时组号。
4. 软链接比较记录的相对目标。只在已枚举的树中解析到普通文件，不进入目录链接和联接点。循环、断链、越界或无法判定的链接使报告不完整。软链接被复制为普通文件仍是类型差异。
5. 显式请求保留路径会被拒绝。遇到隐藏、不可访问或不支持的条目，不能据此报告一致。目录扫描受限时可能只能检查部分条目。核验结束时重新枚举本端目录并复查文件版本。跨端比较时，对端在发送摘要终批前复查自己的目录，执行端在比较后复查本端。各端的检查结束时间不同，结果不提供同一时刻的文件系统快照。建议暂停对被核验目录的写入。

## 报告与退出状态

标准输出为一份 JSON。命令在本机执行比较时将进度写入标准错误，执行错误也写入标准错误。由服务器执行比较时，命令等待最终报告，网页可查看实时进度。可用重定向保存，报告文件应放在核验目录之外。命令不会向任务历史写入报告。

| 退出码 | 结果 | 含义 |
|---|---|---|
| 0 | MATCH | 完成检查，符合要求 |
| 1 | DIFFERENT | 完成检查，发现差异 |
| 2 | INCOMPLETE | 存在未能完成的检查，保留已确认差异 |
| 3 | 执行失败 | 参数、鉴权、连接或协议等错误 |
| 130 | 取消 | 命令收到中断信号 |

`matchedFiles` 统计内容一致的普通文件。同一文件仍可能有链接差异。`missingFiles` 和 `extraFiles` 只统计普通文件，目录等其他条目也参与 `differences` 或 `warnings`。十进制字符串表示 64 位数量。问题明细包含相对路径、分类和严重性，空路径表示根或未披露的位置。默认最多 100 条，`--report-limit` 范围为 0 到 1000，另有编码大小预算。明细省略时 `truncated` 为真，完整性由 `complete` 和 `result` 表示。

| 常见问题 | 含义 |
|---|---|
| MISSING / EXTRA / TYPE_MISMATCH | 缺失、多余或条目类型不同 |
| SIZE_MISMATCH / CONTENT_MISMATCH | 长度不同或完整摘要不同 |
| HARDLINK_SPLIT / HARDLINK_MERGED | 同一组被拆分或多组被合并 |
| SYMLINK_TARGET_MISMATCH | 软链接相对目标不同 |
| BROKEN_LINK / LINK_CYCLE / UNSUPPORTED_ENTRY | 断链、循环或条目不能安全核验 |
| SOURCE_CHANGED / DESTINATION_CHANGED / DIRECTORY_CHANGED | 读取或复查时检测到变化 |
| SOURCE_UNREADABLE / DESTINATION_UNREADABLE | 读取失败或检查范围受限 |
| DEPTH_LIMIT / ENTRY_LIMIT / MEMORY_LIMIT | 超出扫描预算 |
| PEER_UNAVAILABLE | 执行端未能完成对端核验 |

## 网页

文件管理页选择一个文件或目录，打开“完整性核验”。普通文件可输入预计摘要。批量上传与下载解压页面也有独立入口。请核对源根、目标根和服务器方向后再执行。对端模式始终以当前服务器为源，批量页可沿用连接设置。浏览器只发起操作、显示进度和导出 JSON，不读取本地目录或中转文件正文。未声明支持的旧端隐藏入口。

WSS 使用已有的任务通知通道，失败时低频查询状态。读速按实际哈希字节估算，剩余时间按已比较文件数估算，文件大小差异可能影响准确性。取消会请求服务端停止。关闭页面时尽力取消，网络中断可能使取消请求无法送达。

## 接口与资源

能力通过 HTTPS 的 `integrityVerification` 和 gRPC 的 `integrity_verification` 声明，版本为 1。HTTPS 使用 POST，前缀为 `/service/file/verify/`。鉴权、证书校验及会话所有权沿用已有服务。新请求独立鉴权，长扫描和摘要流没有固定总时限。

| HTTPS 后缀 | gRPC | 请求用途 |
|---|---|---|
| open | OpenIntegrityVerification | 用空对象预约，取得 verificationId |
| run | RunIntegrityVerification | 指定 verificationId、source 和 destination 或 sha256，可加 ignoreExtra、hardLinks、reportLimit 及 peer |
| scan | ScanIntegrityEntries | 指定 verificationId、root，流式返回带清单令牌的条目 |
| digests | GetIntegrityDigests | 提交 verificationId、manifestToken、selectedEntries，流式返回选中条目的摘要及复查结果 |
| status | GetIntegrityStatus | 按 verificationId 查询 |
| cancel | CancelIntegrityVerification | 按 verificationId 取消 |

扫描和摘要使用 NDJSON 或 gRPC 服务端流，一批最多 256 项及 256 KiB。根的相对路径为空。按序号从 0 开始打包位图，字节内低位在前，未用位清零。只允许选择本次清单中的普通文件。HTTPS 使用十六进制编码位图、令牌和摘要，gRPC 使用 bytes。收到完整终批和正常流结束后才可判定结果。清单和摘要计入网络预算，读取本地文件不消耗传输额度。WSS 订阅消息为 `{"action":"subscribeIntegrity","version":1,"verificationId":"…"}`，使用浏览器票据时还须携带用户名。

每实例与归档预检共用 4 个扫描名额，每账号 1 个。预约每实例 64 个，每账号 2 个，有效期 30 秒。清单保留 120 秒等待选择，状态查询可续期至等待开始后的 10 分钟。终态快照保留约 30 秒。单端深度上限 64，最多 100 万项，按路径、索引、版本和摘要保守计费，单端预算 64 MiB，进程内合计 256 MiB。实际条目上限通常先受内存预算约束。索引不会写入 SQLite。每次文件工作许可读取最多 8 MiB，按 256 KiB 块检查取消。

## 回归验证

在仓库根目录执行，按实际位置替换各版本的可执行文件路径。脚本在独立临时目录中创建样本和自签名证书，网络测试只连接本机。未保留上一版本或未构建生命周期测试程序时，可以省去对应的可选参数。

```powershell
python -B -X utf8 tests/integrity_verification.py build/p48/OFF/tools/netdisk/netdisk.exe --lifecycle build/p48/OFF/netdisk-server-test.exe --previous build/p47/OFF/tools/netdisk/netdisk.exe
python -B -X utf8 tests/integrity_verification.py build/p48/ON/tools/netdisk/netdisk.exe --grpc --previous build/p47/ON/tools/netdisk/netdisk.exe --browser
```

- `--only local` 单独检查本机路径、摘要、链接和报告。文件系统需要支持硬链接，缺少创建软链接权限时脚本会标出跳过项。
- 网络测试需要 OpenSSL 命令行工具。加 `--grpc` 时需要 protoc、Python 的 grpcio 和 protobuf，会额外检查四种服务器间协议组合及运行中的跨协议取消。
- `--browser` 使用前端测试依赖和项目的 Edge 启动器，覆盖文件管理、批量传输、对端核验、导出、状态查询回退和刷新取消。单独验证网页可加 `--only browser`。
