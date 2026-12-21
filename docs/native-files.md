# 原生客户端远端文件查询

`netdisk ls` 列出远端目录的直接子项，`netdisk stat` 查询单个文件或目录的属性。两条命令只读，不创建本地任务。查看本机未完成的传输仍使用 `netdisk upload list` 和 `netdisk download list`。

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
- `stat` 要求指定 `--path`，不接受虚拟路径 `root`。两条命令均使用服务端绝对路径。Windows 也接受 `D:` 这样的盘符。
- 普通用户和管理员可以查询服务账号可访问的路径。暂存文件和上传任务数据库等保留路径不出现在列表中，直接查询这些路径会被拒绝。
- 两条命令均可使用 [`--work-mode`](../README.md#工作调度)，默认 `auto`。按 Ctrl+C 取消。登录和单次属性查询有 60 秒超时，目录流没有固定的总时限。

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
| 属性 | `POST /service/file/info` | `Transfer.GetFileInfo` |

HTTPS 请求带 `username`、`Token` 和 `Content-Type: application/json`，JSON 请求体仅含字符串字段 `path`，上限 256 KiB。用 `GET /service/capabilities` 中的 `listFiles`、`getFileInfo` 判断新接口是否可用。gRPC 沿用 [v1](../proto/netdisk/transfer/v1/transfer.proto) 的 `list_files`、`get_file_info` 和 Bearer 鉴权。两种协议都在请求开始时鉴权。

```json
{"path":"D:\\资料"}
```

HTTPS 属性查询返回单个 JSON 对象。HTTP/1.1 列表使用 `application/x-ndjson` 和分块传输，先逐项写出与 CLI 相同的列表记录，再单独发送一行结束记录。例如空目录只返回下列记录和换行。

```json
{"end":true,"count":"0"}
```

`count` 是此前已发送的记录总数。客户端按换行解析，允许网络分段跨越 UTF-8 字符或记录边界。必须同时满足计数相符、结束记录唯一且在最后、HTTP 正常结束。CLI 不打印结束记录。gRPC 空目录可直接结束，客户端读取至流末尾后还须检查最终状态为 `OK`。

服务端每批最多 128 项且编码后不超过 256 KiB。两种协议各自限制每个服务实例最多同时持有 32 个列表游标。等候网络写完成期间释放文件工作许可。首批读取失败时 HTTP 返回错误状态，已经开始发送后遇错则中断响应。

| 情况 | HTTPS | gRPC |
| --- | --- | --- |
| 未认证 | 401 | UNAUTHENTICATED |
| 无权限或受保护路径 | 403 | PERMISSION_DENIED |
| 空路径、相对路径、内嵌 NUL | 400 | INVALID_ARGUMENT |
| 路径不存在 | 404 | NOT_FOUND |
| 不支持的枚举对象 | 412 | FAILED_PRECONDITION |
| 单条记录超限 | 413 | RESOURCE_EXHAUSTED |
| 游标或工作队列已满 | 503 | RESOURCE_EXHAUSTED |

### 兼容性

原 Java 版约定的 `POST /service/file/listFiles` 仍返回 JSON 数组，`POST /service/file/checkFileExists` 仍返回普通文件存在性布尔值，网页继续使用这两个接口。原生 HTTPS 查询要求服务端提供新的严格查询接口。旧接口无法完整表达目录属性和枚举失败，原生客户端不会自动降级。原 gRPC 查询接口的消息和字段编号不变。

## 回归测试

[测试脚本](../tests/native_files.py) 使用临时目录、临时用户数据库和回环 TLS 证书。需要 Python、OpenSSL。gRPC 测试还需要 `protoc`、`grpcio` 和 `protobuf`。

```powershell
python -B tests/native_files.py build/p10/ON/tools/netdisk/netdisk.exe --grpc --signals --lifecycle build/p10/ON/netdisk-server-test.exe
python -B tests/native_files.py build/p10/OFF/tools/netdisk/netdisk.exe --signals
```

没有控制台时去掉 `--signals`。`--lifecycle` 使用测试服务器验证 32 个慢列表、过载拒绝、断连恢复及活动停机。脚本同时核对旧网页接口、双协议记录、长路径换批、万项目录、截断响应、错误计数与 gRPC 最终错误。
