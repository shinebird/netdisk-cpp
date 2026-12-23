# 归档续传

恢复网络任务时，省略 `--limit-rate` 沿用上次设置，显式传 0 解除任务本身的限速。速率不参与内容校验及恢复身份计算。详见[传输限速与并发控制](transfer-limits.md)。

暂停时，接收端保留已经写完且记录了 SHA-256 的普通文件。恢复时重新扫描同一选择，核验源文件、目标和暂存文件，生成一条新的归档流。未完成的文件从头传输。对一个很大的单文件，优先考虑[普通文件续传](../README.md#普通文件断点续传和幂等回执)。

## 启用

服务端默认 `--archive-resume off`。在原启动命令中按角色追加选项。所有参与网盘均需升级。若一台机器承担全部角色，三个选项各写一次。

| 角色 | 追加选项 |
| --- | --- |
| 提供归档下载的源网盘 | `--archive-resume sqlite` |
| 接收归档上传的网盘 | `--archive-resume sqlite --archive-receipts sqlite` |
| 发起服务器间推送或拉取的执行端 | `--archive-resume sqlite --task-history sqlite` |

服务器在可执行文件旁的 `uploads.db` 保存会话，沿用现有用户库绑定。普通文件开关 `--resumable-upload` 独立生效。客户端按上传、下载各自的状态目录保存任务配置，指定 `--state-dir` 后请在后续命令使用同一目录。配置及本地接收检查点使用该目录的 `downloads.db`。请保护这些包含路径和用户名的数据库，勿在任务存续期间手动移动或删除。

## 原生上传和下载

以下命令使用 PowerShell。登录时按提示输入密码。使用自签名证书时，每次连接增加 `--tls-ca-file`。客户端将本地任务 ID 输出到标准错误，`list` 可查未完成的任务。

```powershell
$server = 'https://localhost:8443'
netdisk upload --archive --resume-mode required --server $server --username user --method zstd --source D:\Photos --destination E:\Backup --on-conflict overwrite-if-different
# 在上传命令中按 Ctrl+C 暂停，等待退出。
netdisk upload list --archive
$id = Read-Host '输入上一步的 task'
netdisk upload status --archive --task $id
netdisk upload resume --archive --task $id --preflight
netdisk upload resume --archive --task $id --protocol grpc --grpc-port 8444
```

另一终端可用 `netdisk upload pause --archive --task $id` 请求停止接收。`PAUSING` 表示已发出请求，等 `status` 显示 `PAUSED` 后再继续。若决定放弃，使用 `netdisk upload abort --archive --task $id`，只清理仍匹配身份的暂存文件。

```powershell
netdisk download --archive --extract --resume-mode required --server $server --username user --source E:\Backup\Photos --destination D:\Restore --method tar
# 在下载命令中按 Ctrl+C 暂停。
netdisk download list --archive
$id = Read-Host '输入上一步的 task'
netdisk download status --archive --task $id
netdisk download resume --archive --task $id --preflight
netdisk download resume --archive --task $id
```

下载暂存在本机，查询或 `download abort --archive --task $id` 无需远端登录。恢复重新登录。保存的配置不含密码、令牌、证书私钥或代理地址。原任务经过代理时重新提供同类型代理的连接参数，认证代理还需重新输入密码。切换协议须连接同一网盘和账号。

- `--resume-mode auto` 和 `off` 保留一次性归档行为。`required` 仅支持 tar 和协商支持的 tar 压缩变体，省略格式选 zstd。对端不支持时请求失败，不自动重发。
- 默认遇到同名普通文件报错。`overwrite` 在此模式下比对内容，相同则复用，变化时替换。支持 `skip-identical`、`overwrite-if-different` 和[块级差异传输](archive-delta.md)。不支持未验证的 `skip`、保留链接、任意 URL、Java 兼容路径、只保存压缩包以及预先指定整包摘要。
- `resume --preflight` 只检查，不发布也不推进检查点。`retainedFiles` 和 `retainedBytes` 表示已核验的暂存文件，已包含在总复用量内。实际恢复会再次核验。`archiveSize`、归档 SHA-256、`fileCount`、`extractedSize` 按本次归档统计。

## 服务器间传输

网页在服务器间校验上传或远端拉取中选择 tar 系列、支持内容比较的冲突策略、文件级或块级增量，再勾选“保留完整文件检查点”。首次留空上次任务 ID。暂停后从任务详情复制**任务编号**，重新填写原参数和对端凭据，填入上次任务 ID，先预检再启动。网页只控制任务并通过 WSS 接收进度。

```powershell
$args1 = @('task','extract','--server','https://localhost:8443','--username','user','--peer','https://peer.example:8443','--peer-username','user','--source','D:\Photos','--directory','E:\Backup','--method','zstd','--on-conflict','skip-identical','--resume-mode','required')
netdisk @args1
$id = Read-Host '输入上一步的 taskId'
netdisk task stop --server https://localhost:8443 --username user --task $id
netdisk @args1 --previous-task $id --preflight
netdisk @args1 --previous-task $id --wait
```

推送用 `task upload`，HTTPS 增加 `--https-mode verified`，gRPC 选择 `--peer-protocol grpc --peer-grpc-port 8444`。后台命令的 Ctrl+C 仅退出观察。恢复会产生新的 `taskId`，沿用 `archiveResume.id`，`previousTask` 指向上次尝试。执行端检查原任务归属、终态和配置摘要，接收端独立检查会话。已成功、发布结果不明或已知部分发布的任务不能继续。不要把任务编号、恢复会话 ID 和单次上传回执 ID 混用。

## 持久化与恢复边界

1. 控制请求和正文均需鉴权。HTTPS 使用 `/service/file/archive/resume/` 下的 `open`、`prepare`、`preflight`、`status`、`checkpoints`、`pause`、`abort`。gRPC 使用 [transfer.proto](../proto/netdisk/transfer/v1/transfer.proto) 中的对应 RPC。后续清单、签名、封存继续使用增量协议。旧请求不会开启恢复。
2. 暂存文件直接建在目标父目录，数据库仅保存元数据。写正文前登记文件和父目录身份，完整写入、同步、关闭后才计入检查点。完成 64 个文件、累计 32 MiB 或在文件完成时距上批至少 1 秒即提交，正常暂停也会提交最后一批。进程意外退出时，未提交完成的文件需要重传。新建的空目录可能保留。
3. 每个接收库每个账号最多 8 个活动会话、64 GiB 逻辑暂存量，全库最多 64 个、256 GiB。逻辑预留不保证磁盘可用空间。暂停后有效期 24 小时，服务器定期清理过期会话。请在放弃本地下载时显式执行 `abort`。没有常驻的本地清理程序。
4. 已暂存的成员在清单中标为 `H`，不再打包。内容被截短或损坏时重新传输。路径、文件身份、父目录或链接关系异常会拒绝复用或清理。源或目标版本变化时停止恢复，需核对后开始新任务。
5. 仅在正文正常结束、当前归档验证成功并复查目标后才进入发布。多文件依次发布，不保证整棵目录原子替换。进入发布后异常退出可能得到 `IN_DOUBT`。优先核实[单次上传回执](native-archive-upload.md#查询归档回执)和目标，避免自动重传。`NOT_FOUND` 也不能证明之前从未发布。

## 复测

```powershell
python -B tests/archive_resume.py build/grpc-functional/tools/netdisk/netdisk.exe --grpc --browser
```

gRPC 关闭的构建省略 `--grpc`。测试使用临时数据库和本机 TLS，覆盖双向传输、中断、跨协议恢复、暂存损坏、硬退出、后台任务与校验。浏览器测试复用项目的 Edge 启动器。
