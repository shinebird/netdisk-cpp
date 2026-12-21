# 原生批量压缩下载

使用 `netdisk download --archive` 将一组远端文件和目录保存为**一个本地归档文件**。服务端边读取边压缩，客户端直接写入目标目录中的暂存文件。服务端无需先生成完整归档。下载不会自动解包。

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
| `--destination` | 指定本地目录。请与本机下载任务库目录分开。 |
| `--name` | 归档基础名称，默认 `files`。只接受单个名称，不带目录。客户端自动追加所选格式的扩展名。 |
| `--method` | 默认 `zip`。`tar` 表示仅打包，`zstd` 生成 `.tar.zst`。 |
| `--codec` | 选择归档方法支持的编码器。例如 `--method zip --codec store`。 |
| `--level` | 使用该方法和编码器支持的整数等级。省略时使用配置的默认值。 |
| `--confirmed` | 允许在接收及校验成功后替换同名普通文件。默认拒绝重名。 |
| `--sha256` | 预期的完整归档字节流 SHA-256，64 位十六进制。多个源也只指定一个值。 |

可选配置与服务端能力查询的 `download` 列表一致。文件排列顺序、修改时间、压缩选项等都会影响归档摘要。校验两次生成的归档是否包含相同文件时，建议分别解包并比较目录结构和每个文件的 SHA-256。

## 文件选择与结束条件

- 每个选中目录保留顶层名称，包括其下的空目录。相同顶层名称指向同一来源时只打包一次，指向不同来源时拒绝请求。Windows 顶层名称比较忽略大小写。
- 任一选中的顶层路径不存在、类型不支持或无权访问时，整个请求失败。目录遍历沿用现有归档规则，排除归档临时目录和受保护的暂存文件。实时遍历不创建文件系统快照。
- 标准错误流的进度 JSON 包含 `received` 和 `bytesPerSecond`，`size` 为 `null`，不显示预计完成时间。标准输出成功后给出一行 JSON，含 `state`、`protocol`、`sources`、`path`、`method`、`codec`、`level`、`fileSize` 和 `sha256`。`fileSize` 为归档总字节数的十进制字符串。
- 只有收到完整响应、可选摘要匹配并成功同步文件后，客户端才在目标目录发布归档。正常取消、传输失败和写入失败会清理本次暂存文件。强制结束进程或断电可能遗留 `.netdisk-download-*.part`，请先确认文件归属再清理。
- 登录令牌有效期为两小时。服务端在收到每次 HTTPS 请求或 gRPC 调用时鉴权。已通过鉴权的归档下载可以跨过令牌到期时间，原生客户端不设归档传输总时限。过期后重新发起请求需要重新登录。
- 按 Ctrl+C 取消。断连、服务停机或读写失败仍可能中断传输。归档流没有稳定的续传偏移，`--resume-mode auto` 和 `off` 均为一次性下载。`required` 会报错。归档不写入 `downloads.db`，不支持 `list`、`status`、`resume` 或 `abort`。重试请重新执行完整命令。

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

`paths` 为非空字符串数组，其他字段可省略。HTTP/1.1 返回 200 和分块正文。`Netdisk-Archive-Method`、`Netdisk-Archive-Codec`、`Netdisk-Archive-Level` 标明实际选项。仅当收到正常结束块才表示归档生成完成。请勿发送 Range。现有网页 GET 接口及 `batchDownloadArchive` 能力仍保留，旧接口允许跳过缺失路径或生成空包。

gRPC 通过 `GetCapabilitiesResponse.download_archive` 判断支持情况，使用 Bearer 凭据调用 [Transfer.DownloadArchive](../proto/netdisk/transfer/v1/transfer.proto)。首条为 `ArchiveHeader`，其后每条为一个不超过 256 KiB 的非空 `DownloadChunk`。偏移从 0 开始连续计算，单位为归档字节。只有最终状态为 OK 才表示成功。

| 错误 | HTTPS | gRPC |
| --- | --- | --- |
| 未认证 | 401 | UNAUTHENTICATED |
| 无权限 | 403 | PERMISSION_DENIED |
| 非法参数 | 400 | INVALID_ARGUMENT |
| 源文件不存在 | 404 | NOT_FOUND |
| 顶层重名 | 409 | ALREADY_EXISTS |
| 工作池已满 | 503 | RESOURCE_EXHAUSTED |

上述 HTTP 状态适用于响应开始之前。已发送响应头后发生归档错误时，服务器中断正文，客户端必须丢弃本次数据。
