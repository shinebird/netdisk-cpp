# 原生普通文件下载

`netdisk download` 将服务器上的普通文件保存到本地目录。客户端支持 HTTPS 和 gRPC，两者共享进度、文件校验和发布流程。服务端无需打开 `--resumable-upload`。下载进度只保存在客户端。

## 新建任务

```powershell
netdisk download --server https://localhost:8443 --username user --source "D:\资料\报告.pdf" --destination "E:\收件"
netdisk download --server https://localhost:8443 --username user --protocol grpc --grpc-port 8444 --resume-mode required --source "D:\资料\图一.png" --source "D:\资料\图二.png" --destination "E:\收件"
```

- `--server` 始终指定登录用的 HTTPS 地址。默认 `--protocol http`。选择 `grpc` 时使用相同主机的 `--grpc-port`，需要启用 gRPC 构建和服务端监听。两种连接均校验证书。使用私有 CA 时，按[原生上传客户端说明](resumable-upload.md#原生客户端)配置信任。
- 默认交互输入密码。脚本可用 `--password-stdin` 从标准输入读一行。请勿把密码放入命令行。恢复任务时重新登录，任务库不保存密码或令牌。
- HTTPS 与 gRPC 对普通下载和按偏移恢复的正文均不设固定传输总时限。令牌在请求入口校验，传输期间过期不会中断当前请求。后续文件、断线重试或恢复会发起新请求，需要有效登录。
- `--source` 是远端文件的绝对路径。可以重复指定，按给定顺序下载，遇到首个错误即停止。之前成功的文件保留，尚未开始的文件需重新指定。目录或多项打包请使用[批量压缩下载](native-archive-download.md)的 `--archive` 模式。
- `--destination` 是本地目录，不存在时创建。客户端按源文件名落地，不从响应头取本地路径。默认拒绝重名。只有新建任务可以指定 `--confirmed`，允许在校验完成后替换同名普通文件。多个同名源文件应使用不同目标目录。
- 已知完整摘要时，可为单个文件提供 `--sha256` 和 64 位十六进制 SHA-256。无论是否提供，成功结果都会给出客户端计算的整体摘要。没有可信的预期值时，摘要只供后续比对。
- `--work-mode` 接受 `auto`、`compact`、`dedicated`、`shared`，默认 `auto`，语义与上传相同。

| `--resume-mode` | 新建任务时的行为 |
| --- | --- |
| `auto`（默认） | 有版本标识时保存检查点。旧 HTTPS 服务返回可识别的完整普通文件时，允许一次性下载。 |
| `required` | 必须取得版本标识并保存本地任务。 |
| `off` | 一次性下载，不记录检查点。中断后要重新下载。 |

本机任务库不可写、证书校验失败、摘要不匹配、范围错误等均会导致失败。已有任务恢复时始终要求匹配原版本。客户端不会自行切换协议或退回从头覆盖。

## 暂停、恢复与取消

按 Ctrl+C 请求暂停。退出后先看 `list`，将示例中的 `TASK` 换成输出里的 `task`。

```powershell
netdisk download list
netdisk download status --task TASK
netdisk download resume --task TASK
netdisk download resume --task TASK --protocol grpc --grpc-port 8444
netdisk download resume --task TASK --protocol http
netdisk download abort --task TASK
```

三个 `resume` 示例是不同选择。省略协议时复用任务记录。跨协议恢复要求使用原 HTTPS 登录地址、用户名和同一远端文件。不能在恢复时改源文件、目标、覆盖决定或预期摘要。成功后任务从列表中移除。

`list`、`status`、`abort` 不连接服务器。`abort` 只移除本地任务及可确认属于该任务的暂存文件，保留已发布的文件。运行中的任务由进程锁保护，请先在执行下载的终端暂停。进程异常退出后，表中可能仍显示 `DOWNLOADING`，锁释放后可直接恢复。

标准输出每行一个 JSON 对象。`fileSize`、`confirmedOffset` 为十进制字符串。`DOWNLOADED` 表示已发布，`path` 为本地目标路径，`sha256` 为实际摘要。标准错误流显示登录提示和进度 JSON，`received` 表示已写入量，`confirmed` 表示可恢复字节数。暂未取得版本或一次性任务没有可恢复 ID。退出码为 0 表示成功，1 表示失败，130 表示中断。

## 本地数据和恢复边界

`--state-dir` 指定本机状态目录，后续管理或恢复时应指定同一目录。请单独使用受信任的私有目录，与目标目录分开。Windows 默认使用 `%LOCALAPPDATA%\Netdisk\downloads`。其他平台使用 `$XDG_STATE_HOME/netdisk/downloads`，未设置时使用 `$HOME/.local/state/netdisk/downloads`。`downloads.db` 保存远端路径、本地路径、用户名、版本、检查点偏移及摘要等元数据。正文只写入目标目录中的 `.netdisk-download-<task>.part`。

每写满 8 MiB，先同步暂存文件，再在 SQLite 中保存偏移和前缀 SHA-256。末块即使恰好为 8 MiB，也要等 HTTPS 正文完整结束或 gRPC 最终状态为 OK 才可确认。恢复时检查暂存文件身份、长度和已确认前缀，校验成功才截去未确认尾部。遇到临时通信中断，最多按 0.5、1、2 秒间隔重试三次。一次性下载开始写入后不做断点重试。

| 状态 | 处理 |
| --- | --- |
| `DOWNLOADING`、`PAUSED` | 存在可恢复任务。确认没有其他进程运行后，使用 `resume`。 |
| `STALE` | 远端版本不再匹配。检查源文件，取消旧任务后重新下载。 |
| `FAILED` | 整体摘要与所给预期值不符。核对预期值及来源，取消后重新创建。 |
| `READY`、`PUBLISHING` | 内容已收齐。恢复时校验暂存文件或已发布文件，继续完成本地发布或确认。文件身份或内容不符时停止。 |

文件先在目标目录内完成校验，再通过同目录发布操作落到最终路径。强制终止进程可能留下尚未建档的暂存文件，一次性任务也无法在异常退出后自动回收。请先检查任务列表和文件归属，再处理遗留文件。

## 协议约定

HTTPS 复用 `GET /service/file/download?path=...` 和原登录头，路径按网页的 URL 编码与 Base64 规则传递。请求头 `Netdisk-Download: file-v1` 选择普通文件模式，响应头 `Netdisk-File-Version` 返回版本。服务器在 `GET /service/capabilities` 中以 `versionedDownload` 声明支持。原网页下载和目录归档请求无需添加这些头。

恢复时发送 `Netdisk-If-Version`。正偏移还会发送 `Range: bytes=<offset>-` 并严格检查 206、`Content-Range` 和 `Content-Length`。版本不匹配返回 412。偏移为零时请求完整正文并核对版本。gRPC 复用 `Transfer.DownloadFile` 的 `if_version` 和 `range.first`，检查唯一的头消息、每块绝对偏移、长度、流结束和最终状态。

两个协议使用同一打开文件的身份、大小和修改时间生成版本标识。版本只能反映这些属性的变化。需要独立内容保证时，请提供可信的 `--sha256`。
