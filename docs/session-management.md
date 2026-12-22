# 登录与退出

通过 [HTTPS 登录](../README.md#登录与-grpc-文件访问)取得令牌。普通用户和管理员都只能退出自己的登录。HTTPS、WSS 和 gRPC 共用一个 Server 实例的账号会话。单独运行的服务器各自管理会话，服务重启后需要重新登录。

## 在网页上退出

打开首页、文件管理、批量压缩上传或下载并解包页面，点击账号名。可以用键盘打开菜单，按 Esc 收起。

| 操作 | 生效范围 | 确认方式 |
| --- | --- | --- |
| 退出登录 | 仅撤销当前令牌。使用同一令牌的客户端都会受到影响，其他独立登录保留 | 当前页面有正在进行的任务时先确认 |
| 退出全部设备 | 撤销本服务器上此账号的全部已有令牌，包括发起操作的登录 | 重新输入登录密码。验证失败保留所有会话 |
| 清除本机登录信息 | 仅移除当前浏览器同源存储中的用户名和令牌，服务器上的会话和链接可能继续有效 | 阅读提示后确认 |

退出成功后，共享这份登录信息的标签页会返回登录页，排序偏好等设置保留。其他设备在下次请求时发现登录失效。退出请求返回前若已换成新的登录，旧响应不会清除新凭据。

网页打开账号菜单时查询能力。原 Java 服务未提供能力接口或旧版 C++ 服务未声明退出能力时，只显示本机清除选项。网络失败、超时或响应不完整时，网页不会自动清除登录信息或报告退出成功。可重试，或在了解影响后手动清除本机登录信息。若退出回执丢失，重试返回登录失效只说明当前令牌已不可用。要确认其他登录也已退出，可重新登录后再次执行「退出全部设备」。

## 退出对传输的影响

- **已经开始的传输可以继续。** 服务器允许已通过鉴权的上传、下载或当前续传分段传完。离开页面可能中断浏览器发起的请求或停止进度显示。需要保留完整传输时请先等任务结束。
- **新请求需要重新鉴权。** 下一次 Range、续传分段、状态查询或提交都需有效登录。退出不删除已发布文件、已确认的续传进度或提交回执。在保留期内用同一账号重新登录，查询进度后继续。启用双协议续传时也可切换协议。
- **原下载授权失效。** 退出会释放该登录的浏览器文件及归档下载票据，并撤销它创建的[批量下载链接](batch-download.md)。已释放的票据再请求返回 410，失效的批量链接返回 401。重新登录后需重新申请。只退出当前登录时，同一账号的其他登录签发的票据和链接仍可用。
- **主动退出会关闭关联的进度 WebSocket。** 正常关闭码为 1001。原票据不能重新连接。已受理批量上传的服务器间回执连接保留。令牌自然到期会阻止新请求，并关闭能发现后续新任务的[列表订阅](transfer-tasks.md#持续观察任务列表)。已建立的单任务进度连接和已受理的传输仍可继续。

退出不会停止服务器已受理的[后台任务](transfer-tasks.md)。原生 `task list --watch`、`task watch` 和 `--wait` 各自登录。退出全部设备会中断这些登录的[实时观察](transfer-tasks.md#实时观察与断线恢复)，可用原任务编号重新执行 `task watch`。使用同一账号重新登录后，在「后台任务」重新查看进度或主动停止。不再需要的任务请在退出前停止并核对结果。

## 接口

| 功能 | HTTPS `GET /service/capabilities` | gRPC `Transfer.GetCapabilities` |
| --- | --- | --- |
| 退出登录 | `sessionLogout` | `session_logout` |
| 退出全部设备 | `logoutAllSessions` | `logout_all_sessions` |

未返回的开关按关闭处理。关闭 gRPC 不影响 HTTPS 退出。接口不接受指定其他用户的参数。请勿把令牌或密码写入 URL、日志或命令行。

### HTTPS

使用 `POST /service/session/logout`，不带查询串。请求头 `username` 和 `Token` 各传一次，`Content-Type` 为 `application/json`。若发送 `Origin`，应与 HTTPS 请求的主机及端口一致。正文上限为 16 KiB。

退出当前登录可发送空对象 `{}`，或显式选择范围。请勿附带密码。

```json
{"scope":"CURRENT"}
```

退出全部设备需要非空的账号密码。以下密码仅为占位符。

```json
{"scope":"ALL","password":"<登录密码>"}
```

成功返回 HTTP 200。退出当前登录的响应示例如下。

```json
{"logoutStatus":"success","scope":"CURRENT","revokedSessions":1}
```

### gRPC

在 TLS 通道上调用 [`netdisk.transfer.v1.Transfer/Logout`](../proto/netdisk/transfer/v1/transfer.proto)，使用唯一的 `authorization` 元数据 `Bearer <Token>`。`LogoutRequest.scope` 缺省、`LOGOUT_SCOPE_UNSPECIFIED` 或 `CURRENT` 均表示退出当前登录，必须省略 `password`。选择 `ALL` 时须提供 `password`。成功返回 `LogoutResponse.scope` 和 `revoked_sessions`。

两端的撤销数量均为本次实际移除的令牌记录数。同一设备可有多个登录，同一登录也可能由多个标签页共享。服务器每个账号最多保留十条记录，可能包含已到期的记录。并发登录以实际执行撤销的时刻为界，此后新签发的令牌仍然有效。两个请求同时撤销同一个令牌时，只有一个能成功。

| 情况 | HTTPS | gRPC |
| --- | --- | --- |
| 范围或密码字段不合规则 | 400 | `INVALID_ARGUMENT` |
| 缺少有效登录、已过期、已退出或已被淘汰 | 401 | `UNAUTHENTICATED` |
| 退出全部设备时密码错误 | 403 | `PERMISSION_DENIED` |
| 登录工作池已满 | 429 | `RESOURCE_EXHAUSTED` |
| 服务正在停止或会话服务不可用 | 503 | `UNAVAILABLE` |

## 本机验证

按 [本机功能测试](../README.md#本机功能测试)构建主程序及生命周期测试程序。测试使用临时账号、数据库、证书和回环端口。`--grpc` 需要 `protoc`、Python 的 `grpcio` 和 `protobuf`，关闭 gRPC 时省略此参数。`--browser` 另需安装前端测试依赖和 Edge。Windows 下为可执行文件加上 `.exe`。

```sh
python -B tests/session_logout.py build/grpc-functional/tools/netdisk/netdisk --grpc --browser --lifecycle build/grpc-functional/netdisk-server-test
```

[服务测试](../tests/session_logout.py)覆盖跨协议失效、并发登录与退出、票据及链接回收、在途传输、续传和停机。[浏览器测试](../frontend/tests/session-logout.mjs)覆盖多标签页、键盘、触控、失败重试、上传中退出后从 8 MiB 检查点恢复及模拟的旧服务能力响应。单独的 `--short-token` 用例只适用于将令牌寿命改为 5 秒的隔离测试版。正式版本保持两小时。
