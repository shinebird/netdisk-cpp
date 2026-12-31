# 传输限速与并发控制

管理员可用[服务器状态](server-status.md) 查看当前占用、各项上限和累计拒绝数。速率上限以 B/s 显示。

默认不限制传输速率，不增加服务端并发上限。原有鉴权、工作池、协议的资源上限及任务保留规则继续生效。原生命令和网页普通文件上传默认一次处理一个文件。

## 服务器

```powershell
netdisk --database-path users.db --http-port 8443 --grpc-port 8444 `
  --tls-cert-chain server-chain.pem --tls-private-key server-key.pem `
  --max-send-rate 100MiB/s --max-receive-rate 80MiB/s `
  --max-user-send-rate 20MiB/s --max-user-receive-rate 10MiB/s `
  --max-sending-transfers 16 --max-receiving-transfers 8 --max-user-transfers 4
```

关闭 gRPC 构建时省略 `--grpc-port`。从当前服务器的角度确定收发方向。同一实例的 HTTPS、gRPC 和由服务器发起的网络任务共用额度，其他实例独立。

| 参数 | 约束 |
| --- | --- |
| `--max-send-rate`、`--max-receive-rate` | 所有用户合计，每个方向单独计算 |
| `--max-user-send-rate`、`--max-user-receive-rate` | 按本机用户 ID 合计，跨连接、跨协议 |
| `--max-sending-transfers`、`--max-receiving-transfers` | 同一方向的活动正文数量 |
| `--max-user-transfers` | 同一用户收、发活动正文数量之和 |

速率接受非负整数，省略单位表示 B/s。后缀区分大小写。`512K` 和 `512KiB/s` 均为 524288 B/s，`M`、`G` 分别对应 MiB/s、GiB/s。`100Mbps` 为 12500000 B/s，`1Gbps` 为 125000000 B/s。换算后至多 9007199254740991 B/s。各项的 0 只解除本项限制。

并发名额按正文持有，结束、出错、取消时释放。续传的独立请求分别申请名额。登录、普通状态查询、HEAD 和 WSS 通知不占用正文名额。达到新增名额上限时，HTTPS 正文入口返回 429 和 `Retry-After: 1`，gRPC 返回 `RESOURCE_EXHAUSTED`。异步后台任务可能已被接受，再因申请不到名额而失败，请核对任务状态。服务器向自身传输会同时产生收发两端，若使用同一账号请预留两个名额。系统不会等待已被另一端占用的许可。

## 原生命令和网页

```powershell
netdisk upload --server https://localhost:8443 --username user `
  --source D:\data\one.bin --source D:\data\two.bin --destination E:\incoming `
  --jobs 2 --limit-rate 10MiB/s

netdisk download --server https://localhost:8443 --username user --protocol grpc --grpc-port 8444 `
  --source E:\incoming\one.bin --source E:\incoming\two.bin --destination D:\out `
  --jobs 2 --limit-rate 80Mbps
```

- `--jobs` 接受 1～16。普通文件独立传输，共用一次登录及命令的总速率。并行队列在启动前拒绝重复目标名。失败后停止派发新文件，已经开始的文件独立收尾，命令返回失败。Ctrl+C 请求取消活动传输。
- 普通文件命令的并发数是上限。使用断点续传上传时，每个账号最多同时保有 [8 个未完成会话](resumable-upload.md)，其他命令和之前中断的任务也会占用配额。启用续传时建议按剩余名额设置 `--jobs`，即使指定 16 也不会提高服务器配额。
- 原生归档上传、下载和直链解包也支持 `--limit-rate`。一个归档只有一条数据流，不能用 `--jobs` 拆开。直接运行的多个客户端进程不共享本地速率，仍受服务端合计上限约束。
- 普通上传、下载和归档恢复可沿用上次的限速。恢复命令显式给出新值可覆盖，给出 0 可清除。未写限速的旧记录默认不限速。限速不参与文件指纹或恢复身份校验。
- 网页文件管理的“同时上传文件数”可选 1～4。同一标签页共用上传锁，各文件独立计算摘要、暂停和恢复。降低并发时等待已有任务退出后再派发。浏览器普通上传由服务器控制速率。目录传输继续使用由网盘程序执行的批量归档任务。

### 原生多文件连接复用

同一次命令指定多个 `--source` 时，登录单独建立 HTTPS 连接。每个并发通道串行处理分到的文件，独占自己的数据连接和进度状态。下表中的“复用”指上一个文件成功后，允许下一文件沿用连接。并发数由 `--jobs` 决定。无需额外开关。

| 协议和操作 | 单路普通 | 单路续传 | 并发普通 | 并发续传 |
|---|---|---|---|---|
| HTTPS 上传 | 复用 | 复用 | 复用 | 复用 |
| HTTPS 下载 | 复用 | 复用 | 复用 | 复用 |
| gRPC 上传 | 复用 | 复用 | 复用 | 复用 |
| gRPC 下载 | 复用 | 复用 | 复用 | 复用 |

`--resume-mode auto` 以实际结果为准。上传收到普通回执时按普通上传处理，收到提交回执时按续传处理。下载以是否启用续传且取得文件版本为准。单文件命令、差异传输、归档和直链解包不启用这项优化。

HTTPS 只保留已读完响应、无剩余输入且对端允许保持的连接。空闲连接断开时，若下个文件的能力查询或下载 GET 尚未收到响应字节，允许立即重连一次。不会为此重放 POST。续传任务依旧按已确认的偏移量、版本和回执恢复。重新登录、失败或取消后不再复用该会话。

可运行 `python -B tests/native_reuse.py <netdisk.exe> --grpc`，关闭 gRPC 时去掉 `--grpc`。测试通过本机 CONNECT 代理计数，检查握手分段、普通与续传选择、对端关闭、只读请求重连及写入回包丢失。

## 后台任务

```powershell
netdisk task extract --server https://localhost:8443 --username user `
  --source https://example.org/archive.tar.zst --directory D:\restore --limit-rate 2MiB/s
netdisk task limit --server https://localhost:8443 --username user --task $id --limit-rate 512K
netdisk task limit --server https://localhost:8443 --username user --task $id --limit-rate 0
```

`task upload` 和网络来源的 `task extract` 可在创建时指定速率。调整针对执行服务器本地的网络任务。只读本地归档解包没有网络正文。网页批量传输页面可设置任务限速，任务中心可修改活动任务。关闭网页不停止后台任务。修改只影响后续配额，已获准或已在协议缓冲中的数据仍会完成。

HTTPS 能力 `transferLimits` 的版本为 1，包含 `taskRate` 和 `dynamicTaskRate`。gRPC 对应 `task_rate_limit`。显式指定任务限速时使用专用入口，避免旧执行端忽略字段。

| 操作 | HTTPS POST | gRPC |
| --- | --- | --- |
| 启动受限上传 | `/service/transfer/limited/upload` | `StartLimitedBatchUpload` |
| 启动受限下载解包 | `/service/transfer/limited/extract` | `StartLimitedDownloadAndExtract` |
| 调速 | `/service/transfer/limit` | `SetTransferTaskRate` |

先查询本人的任务，调速时同时提交任务 ID、实例 ID 和刚读到的限速版本。HTTP 请求体示例如下。

```json
{
  "taskId": "0123456789abcdef0123456789abcdef",
  "instanceId": "fedcba9876543210fedcba9876543210",
  "limitVersion": 1,
  "limitBytesPerSecond": 524288
}
```

实例或版本过期、任务已经结束时拒绝更新，先刷新状态。任务快照和原有 WSS 通知保留业务阶段，并附带以下信息。

| 字段 | 含义 |
| --- | --- |
| `limitBytesPerSecond`、`limitVersion` | 任务设定值及其独立版本 |
| `effectiveLimitBytesPerSecond` | 最近计算的各层非零上限的最小值，0 表示无限制或当前没有活动流。共享预算下实际份额可能更小 |
| `rateLimited`、`throttleWaitMs` | 任务是否仍有请求等待额度、已结束的各次等待累计毫秒数。多路重叠等待时累计值可超过实际经过时间。任务结束后两项归零 |

原生本地限速可用于旧服务器。请求旧服务器执行限速后台任务会失败。Java 对端不需要了解本机限速。代理和 TLS 握手参数继续只影响连接。

## 计量与验证

按有效数据计量，包括普通文件、Range 实际正文、压缩后的归档流、差异传输新数据及传输中的签名和指令。复用的目标文件字节、本地哈希、只读预检、登录、协议头、TLS、确认回执和 WSS 通知不计入。接收端允许有限的套接字、TLS 和消息预读，不能用瞬时网卡流量判断应用层是否守住上限。

每个方向在独立 strand 上管理预算。令牌桶最多保留约 100 ms 的额度，下限 1 B，上限 1 MiB。对有数据可供传输的用户轮转，在同一用户内再轮转就绪的数据流。单次请求预算按约 20 ms 的额度和 1 MiB 封顶。等待时使用异步定时器，取消和停机可以中止等待。不限制时跳过令牌分发。并发限制与速率限制可分开启用。

原生客户端的通用工作池默认可登记 12 个请求，其中容量 4 包含正在执行的工作，另外 8 个位置用于异步等待。普通文件命令在 13～16 路时按 `--jobs` 补足等待位置。服务端对已通过传输准入的普通文件打开、发布和版本复核等操作允许同一队列最多登记 16 个请求，普通控制请求仍按原上限判断。额外位置不增加工作线程。等待网络数据期间不持有文件工作许可。归档、登录等独立工作池的限制不变。

多个传输流共用任务限速策略时，各请求入队后计数，获得额度或取消并出队后扣减。只要还有请求等待，下一次任务状态采样仍会显示 `rateLimited=true`。该字段描述采样时刻，短暂的等待可能在两次采样之间结束。

可用 `netdisk-limits-test` 验证解析、令牌余数、并发、取消及调速。加 `--window` 会以两用户四路连续请求测量 30 秒公平份额。`python -B tests/transfer_limits.py <netdisk.exe> --grpc` 使用本机 TLS 测试多文件、跨协议名额、后台调速和历史恢复。另加 `--only window` 可测四路下载共享 1 MiB/s 的实际完成时间和控制请求延迟。关闭 gRPC 时省略 `--grpc`。长测需在持续供数、系统可用带宽足够时判断精度。

## P47 验证记录

Windows 本机 Release 同时测试了 gRPC 开启和关闭的构建。可用 `--only checkpoints` 单测重启后的速率继承，`--only ranges` 单测八路 Range 和原生多文件队列，`--only live --browser` 检查桌面和移动布局下的版本冲突与调速。普通文件网页上传使用 `tests/browser_upload.py`，包括阻塞第一路、验证第二路独立完成的用例。

| 样本 | 观测 |
| --- | --- |
| 1 MiB/s，两用户四条持续就绪流，预热后 30 秒 | 合计约 100.00%，单流用户占 50.00%，另一用户三路各占 16.67% |
| 1 MiB/s，两路 HTTPS 与两路 gRPC 同时下载，每路 8 MiB + 377 B | 两次测得合计 0.9542 和 0.9958 MiB/s，含命令启动和收尾。各次均逐文件核对 SHA-256 |
| 128 KiB/s，每用户八路 HTTPS Range | 合并还原 256 KiB + 377 B，约 1.92 秒，符合初始突发额度 |
| 4 MiB/s，普通上传与下载在首个 8 MiB 检查点后中断 | 客户端记录保留 4194304 B/s，服务重启后由 HTTPS 切到 gRPC 完成，摘要匹配 |
| 调速与恢复 | Memory、SQLite 均核对 WSS 变更、过期版本与错误实例拒绝。SQLite 重启后保留最近设置 |

这些数据用于验证限速行为。系统负载较高，未据此推断不限速吞吐或 CPU 回退。与 P46 配对的性能专项留到 P49。
