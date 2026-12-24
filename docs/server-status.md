# 服务器状态

管理员可在网页账号菜单打开“服务器状态”，也可用 `netdisk status` 查询。此功能只读，查看状态不会切换工作模式、调整限速或修改任务。服务端只保留本次运行的汇总计数与最近一次推送快照，不写入数据库，不另开监听端口。

## 原生命令

```powershell
netdisk status --server https://localhost:8443 --username admin
netdisk status --server https://localhost:8443 --username admin --protocol grpc --grpc-port 8444 --json
netdisk status --server https://localhost:8443 --username admin --watch --count 30 --json
netdisk status --server https://localhost:8443 --username admin --watch --watch-mode poll
```

登录使用 HTTPS。默认通过 HTTPS 查询。使用 gRPC 时，两个端口应属于同一台服务器实例，客户端与服务器均需启用 gRPC。密码可从终端交互输入，脚本可用 `--password-stdin`。自签名部署沿用 `--tls-ca-file`。代理与 TLS 握手分段设置同时用于登录、查询及 WSS 订阅。

- 默认输出一份文本摘要。`--json` 输出完整快照，持续观察时每行一个 JSON 对象。
- `--watch` 先通过所选协议验证查询权限，再用 WSS 接收快照。只将订阅样本计入输出。断线后最多连续重连三次，依次等待 1、2、4 秒。同一实例的重复序号不重复输出。若实例改变或序号回退，命令停止，需重新确认连接目标。
- `--watch-mode websocket` 为默认值。网络不支持 WSS 时可指定 `--watch-mode poll`，通过所选查询协议读取，完成一次后等待 2 秒再查。轮询无需订阅名额。
- `--count` 只接受正整数，和 `--watch-mode` 一样需要 `--watch`。省略数量则持续观察，按 Ctrl+C 退出。正常结束返回 0，错误返回 1，用户中断返回 130。

## 网页面板

账号菜单仅在当前登录的能力查询明确返回 `serverStatus: true` 时提供入口。普通用户和旧版服务不显示入口。面板保留当前页面和已有任务，关闭后恢复焦点。可用鼠标、触摸或左右方向键查看整机 CPU 和各工作池的排队趋势，按 End 回到最新样本。自动模式下两条虚线对应 85% 与 55%。

页面只在内存保留最近五分钟、至多 150 个样本。长时间中断或缺少 CPU 读数时曲线断开。切到后台暂停，回到前台重新连接。关闭面板释放订阅和历史。订阅失败或长时间无数据时改用 HTTPS 轮询，点“重连”可重试 WSS。收到 401 或 403 后清空数据并停止刷新。服务实例改变时重新累积样本。

“导出 JSON 快照”下载当前显示的单个样本。快照只包含下列汇总字段，不含用户名、IP、文件名、路径、任务标识、登录令牌、数据库地址或代理凭据。运行负载和配额仍属于管理信息，请按需分享。

## 如何读数

| 读数 | 含义 |
| --- | --- |
| `instance`、`sequence`、`uptimeMs` | 实例启动时生成 32 位十六进制随机标识。序号在本实例内递增，运行时长取单调时钟。单次查询也占用序号，因此订阅序号可有间隔。 |
| `work.mode`、`reason`、`cooldownSeconds` | 当前模式、最近实际调整原因及剩余冷却秒数。原因包括启动 `startup`、手动切换 `manual`、高负载降档 `high-load` 和低负载升档 `low-load`。 |
| `work.cpuBusy` | 整机 CPU 忙碌率，以万分之一为单位。8500 表示 85%。缺测时 JSON 为 `null`，gRPC 省略该可选字段。 |
| `modeChanges`、`targetChanges`、`sharedTasks`、`provisionFailures` | 工作模式切换、自动目标调整、共享执行任务及增配失败的累计次数。 |
| `work.transfers` | 调度器跟踪的活动传输数。它和占用正文配额的计数覆盖不同阶段，不能相加。 |
| `transfer.sending`、`receiving` | 以服务器为观察点，两个方向当前占用的正文名额。 |
| `maxSending`、`maxReceiving`、`maxUserTransfers` | 发送、接收及单用户收发合计的并发上限。 |
| `maxSendRate`、`maxReceiveRate`、`maxUserSendRate`、`maxUserReceiveRate` | 全局和每用户的收发速率上限，单位 B/s。所有上限为 0 时表示相应项目不限。实际速率仍需用传输字节和耗时测量。 |
| `rejectedSend`、`rejectedReceive`、`rejectedUser` | 因方向或每用户并发上限触发的累计拒绝。先判方向，再判用户，一次拒绝只计一个原因。 |

自动模式复用调度器已有采样和[调档规则](../README.md#工作调度)。手动模式仅在查询或订阅时另取显示样本，间隔不足 1 秒复用上次读数。初次采样、计数回退、读取失败、间隔达到 5 秒或平台无相应计数时可缺测。显示采样不参与自动调档。

`work` 下的通用、归档、上传、解包、登录工作池分别使用 `general`、`archive`、`upload`、`extraction`、`login`。每个工作池提供相同字段。

- `threads`、`target` 为当前线程数和目标并发。降档时已分派的任务可继续执行。
- `running`、`queued`、`waiting` 为正在执行、容量内排队和等待进入容量的数量。对应峰值使用 `peakRunning`、`peakQueued`、`peakWaiting`。
- `submitted`、`dispatched`、`completed`、`cancelled`、`failed`、`rejected` 为累计提交、分派、完成、取消、失败及拒绝次数。同一个文件可涉及多次工作池操作。
- `totalWaitNs`、`averageWaitNs`、`maxWaitNs` 记录从提交到分派的等待纳秒数。平均值按已分派次数计算，分母为零时返回 0。页面换算成毫秒。

观察时先检查调档原因和配额，再看哪些池连续有排队或等位。面板在连续三次采样都有积压、名额用满或相邻样本拒绝数增加时给出提示。各计数来自独立的短时读取，可能跨越任务交接。判断一段时间内的变化时，应在同一实例上对累计值求差，不能仅凭一次快照判定瓶颈。

## 协议与访问控制

| 接口 | 行为 |
| --- | --- |
| HTTPS `GET /service/capabilities`、gRPC `GetCapabilities` | 分别用 `serverStatus` 和 `server_status` 表明当前账号能否查询。 |
| HTTPS `GET /service/server/status` | 使用现有 `username`、`Token` 请求头。成功返回版本 1 的 JSON，缓存策略为 `private, no-store`。缺失或失效登录返回 401，普通账号返回 403。 |
| gRPC `GetServerStatus` | 使用 Bearer 登录令牌和空请求。权限错误分别为 `UNAUTHENTICATED`、`PERMISSION_DENIED`。字段定义见 [transfer.proto](../proto/netdisk/transfer/v1/transfer.proto)。 |
| WSS `/webSocket/transferTasks/websocket` | 两种控制协议共用。原生客户端用登录凭据升级，网页先通过 HTTPS 获取现有 WebSocket 票据，再用同源连接订阅。 |

JSON 顶层字段为 `version`、`instance`、`sequence`、`uptimeMs`、`work`、`transfer`。所有 64 位无符号整数使用十进制字符串，32 位整数使用 JSON 数字。WSS 订阅命令如下。

```json
{"action":"subscribeServerStatus","version":1}
```

浏览器票据订阅需额外提供当前 `username`。服务端校验身份、管理员权限和命令字段。每帧包含 `type` 值 `serverStatus`、`version` 值 1、`sequence` 及完整的 `status` 对象。订阅共享本实例约 2 秒更新一次的最新快照，慢读时跳过旧样本，无历史补发。订阅与预检和核验共用每账号 4 路、每实例 64 路的名额。命令或权限不符时关闭码为 1008，名额不足时为 1013。会话退出、过期或服务停止时终止推送。

## 回归验证

```powershell
python -B tests/server_status.py build/ON/tools/netdisk/netdisk.exe --grpc --lifecycle build/ON/netdisk-server-test.exe
python -B tests/server_status.py build/OFF/tools/netdisk/netdisk.exe
python -B tests/server_status.py build/ON/tools/netdisk/netdisk.exe --grpc --browser
```

按本地构建目录替换路径。可加 `--previous` 指定不支持此功能的旧版服务器，或在支持控制台信号的环境中加 `--signals` 验证中断。浏览器用例使用项目已有的 Edge 启动器。
