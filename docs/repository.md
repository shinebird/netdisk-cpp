# 数据库访问层

业务代码优先通过 [Generic 接口](../include/netdisk-cpp/repository/generic) 存取记录。[工厂](../lib/repository/Repository.cpp) 负责选择和创建具体后端。HTTPS、WSS 和 gRPC 共用同一实例的业务服务。更换存储实现不改变路由、消息格式、权限或错误码。

## 目录与依赖

| 目录 | C++ 命名空间 | 职责 |
| --- | --- | --- |
| `repository/generic` | `netdisk::repository` | 记录、配额和业务存取接口，已有的通用 SQL 查询 |
| `repository/memory` | `netdisk::repository::memory` | 容器、互斥、过期、淘汰与原子更新 |
| `repository/sqlite` | `netdisk::repository::sqlite` | 连接、SQL、表版本、索引、事务和锁 |
| `service/generic` | 各业务的服务命名空间 | 权限、状态转换、文件操作和任务生命周期 |

头文件放在 `include/netdisk-cpp`，实现放在 `lib`。SQL 连接和行读取保留 `repository::database` 的 CRTP 模板，SQL 后端可以复用通用用户查询。业务接口通过 `pro::proxy` 擦除类型，调用方无需根据数据库类型编译多套协程。

CMake 用 `Netdisk::Repository` 链接工厂。只需接口的模块可以依赖 `Netdisk::Repository::Generic`。具体目标为 `Netdisk::Repository::Memory` 和 `Netdisk::Repository::SQLite`。旧的 `Netdisk::Repoistory::Generic` 和 `Netdisk::Repoistory::SQLite` 别名仍可用。

## 入口与所有权

| 接口 | 创建与使用 | 后端 |
| --- | --- | --- |
| `UserStore` | `openUserStore` 打开已有用户库。登录按用户名查询，注销全部设备时按账号编号查询 | SQLite |
| `UploadStore` | `openTransferStores` 在启用普通续传时创建。`find` 使用上传编号，`findByRequest` 使用请求编号 | SQLite |
| `ArchiveReceiptStore` | `openTransferStores` 根据 `--archive-receipts` 选择。`insert` 原子登记，重复时返回原指纹，`save` 检查旧状态 | Memory 或 SQLite |
| `TransferTaskStore` | `openTransferStores` 根据 `--task-history` 选择。登记任务、保存阶段、查询和恢复共享同一接口 | Memory 或 SQLite |
| `DownloadStore` | `openDownloadStore` 管理原生客户端下载任务。`existing` 只读打开，缺少数据库时返回空代理。`create` 允许创建和更新 | SQLite |

构造 Server 的调用方持有 `UserStore`，直至 `Server::run()` 返回。项目内嵌调用方从传递具体连接改为传递通用仓储引用。

```cpp
auto users = netdisk::repository::openUserStore(path);
netdisk::server::Server server(std::move(options),
    {.users_ = users, .logger_ = logger});
server.run();
```

每个 Server 在监听前创建需要的传输仓储并完成恢复。普通续传、归档回执和执行端任务历史中的所有 SQLite 仓储共享一份 `UploadDatabase` 和互斥锁，最后一个使用者释放时关闭连接。用户库绑定仍由规范路径和文件身份组成。收到停机请求时先停止接收、排空任务，再释放仓储。启动失败时不会切换到其他后端。

| 普通续传 | 归档回执 | 任务历史 | `uploads.db` |
| --- | --- | --- | --- |
| 关闭 | Memory | Memory | 不打开 |
| 开启 | Memory | Memory | 仅普通续传使用 |
| 关闭 | SQLite | Memory | 仅归档回执使用 |
| 关闭 | Memory | SQLite | 仅任务历史使用 |
| 任意 | 任意 | 任意 | 两项或三项需要 SQLite 时共享一份独占连接 |

原生客户端的 `downloads.db` 独立于服务端。`DownloadJournal` 保持跨进程任务锁，`DownloadSink` 校验文件身份及前缀后续传。上传客户端仍使用三阶段 JSON 快照。运行中的取消、哈希上下文、令牌、WebSocket 订阅及任务执行状态继续由各自服务管理。

## 协程与线程

SQLiteCpp 的调用是同步的。网络协程用 [`core::work::run`](../include/netdisk-cpp/core/work/Worker.hpp) 等待整个操作，数据库的锁等待、语句执行和结果复制都在工作线程完成。返回值或异常通过原执行器交回协程。例如[归档回执查询](../lib/service/generic/transfer/ArchiveReceiptService.cpp)使用以下方式。

```cpp
if (store_->capabilities().inline_access_)
    co_return get(owner, id);

auto read = [&] { return get(owner, id); };
co_return co_await core::work::run(
    workers, core::work::WorkKind::file, read, stop);
```

- 登录和会话核验使用 `WorkKind::login`。续传和下载将记录读写放入对应的文件任务。流式接收使用已取得的工作许可，在原解包任务里提交发布状态。工作线程内直接调用同步接口，避免再占用一个许可。
- 任务仓储的 `find` 和 `list` 在两个后端都只访问内存索引。SQLite 写操作通过文件工作池执行，事务提交后更新索引。工作池繁忙时可等待许可，结果未知的事务不自动重放。实时进度在服务内合并，不逐条写入数据库。
- `shared` 只允许明确可共享的计算任务进入网络池。不要将数据库调用标为可共享计算。启动恢复、退出后的资源销毁和独立的离线查询不需要启动额外的事件循环。
- 取消可以结束尚在排队的等待。运行中的同步调用需等其安全返回，不能假定取消令牌能中断 SQL。借用协程局部对象的工作必须在协程返回前结束。
- `persistent_` 表示重启后可恢复，`inline_access_` 表示支持在调用线程完成轻量操作。内存回执的提前登记、查询和未完成登记的析构收尾使用后者。SQLite 在许可取得后、读取正文前登记，失败收尾在工作线程执行。

## 一致性

- 归档回执按账号和 16 字节编号隔离。活动记录不参与历史淘汰。结束后最多保留 24 小时，每账号 100 条、每实例 1,000 条。Memory 按单调时钟过期，按结束顺序淘汰。SQLite 保留可跨重启的时间戳。查询不会延长有效期。
- 归档服务先登记 `RECEIVING`，校验通过后记录 `PUBLISHING`，全部发布后再提交 `COMMITTED`。只有已确认成功的记录对外返回完整摘要。中断恢复遵循[归档回执规则](native-archive-upload.md#接收端持久化)，不根据落盘数量推测成功。
- 任务历史使用独立的 `task_meta` 版本、`transfer_tasks` 和 `transfer_task_checks`。`insert` 以账号与任务编号去重。`save` 按自增序号和修订号校验旧记录，防止迟到的结果覆盖新任务。`recover` 在监听前处理未结束的任务，`purge` 清除到期记录。终态保留上限与归档回执相同，各自计算。核实不会延长原到期时间。阶段和恢复结果见[任务历史与重启恢复](transfer-tasks.md#任务历史与重启恢复)。
- 任务展示名称由 `renameTask` 更新，使用独立的 `name_version`。`TaskIndex::planName` 复查账号、任务序号、有效期和名称版本。保存进度、执行终态和核实结果时，`publishExecution` 保留索引中最新的名称、名称版本与隐藏状态。运行中快照也从已提交记录读取名称。
- SQLite 使用 `transfer_task_names` 附表，按任务序号关联并级联删除。具名创建与任务登记共用事务。从未命名的记录没有附表行。清除名称只清空文本并递增版本，防止旧快照再次生效。改名不更新执行修订号，提交后才发布索引。继续使用 `task_meta` 版本 1，P27 可读取原任务。
- 历史可见性由 `setVisibility` 批量更新。Memory 和 SQLite 共用 `TaskIndex::planVisibility`，按账号、任务序号、修订号、状态与到期时间复查选择。实例编号只在当前进程内有效。SQLite 使用附表 `transfer_task_hidden`，以 `transfer_tasks.sequence` 为主键和级联删除外键，存在记录即为隐藏。保留 `task_meta` 版本 1，旧程序仍可读取全部任务，隐藏项照常参与去重、配额和淘汰。
- SQLite 写入端串行化复查和提交，只为实际发生的可见性变化开启一个事务。事务提交后才发布内存索引并通知订阅方。执行数据库 I/O 时不持有索引锁，查询可以读取上次已提交的状态。隐藏或恢复不改动任务进度、修订号及到期时间。

- 普通续传保留会话互斥、上传代次、配额和同目录发布。数据库更新与成功回执在同一事务提交。文件校验和跨进程恢复见[普通文件续传](resumable-upload.md)。数据库事务和锁都不会跨越网络等待。

## 新增后端

1. 选取需要实现的业务接口。缺少所需持久性或原子操作时，应拒绝不支持的配置。
2. 在对应后端目录实现查询、写入、事务和恢复。通用层保留记录定义和业务操作。将后端的错误转换为调用方能识别的结果，区分记录缺失与存储失败。
3. 在工厂中创建仓储并传入配置。新增第三方依赖前按开发约定审核。让具体后端目标单独链接依赖，核对所有权、线程约束和停机顺序。
4. 复用同一组接口测试，另测后端的并发、故障、重启和旧数据兼容性。新增的持久化后端需要验证重启恢复与账号绑定。

## 验证

使用独立的 Release 构建目录，准备好运行库、Python 和 OpenSSL。启用 gRPC 时还需要 `protoc`、`grpcio` 和 `protobuf`。下例中的 `<build>` 代表对应的构建目录，Windows 下可执行文件带 `.exe` 后缀。

```sh
python -B tests/repository_boundaries.py
cmake --build <build> --target netdisk netdisk-server-test netdisk-repository-test netdisk-task-repository-test netdisk-http-workers-test
<build>/netdisk-repository-test
<build>/netdisk-task-repository-test
python -B tests/http_workers.py <build>/netdisk-http-workers-test
python -B tests/archive_receipts.py <build>/tools/netdisk/netdisk --grpc --history
python -B tests/archive_receipts.py <build>/tools/netdisk/netdisk --grpc --sqlite --history
python -B tests/archive_receipt_persistence.py <build>/tools/netdisk/netdisk --grpc --previous <previous> --lifecycle <build>/netdisk-server-test
python -B tests/native_download.py <build>/tools/netdisk/netdisk --grpc --previous <previous>
```

关闭 gRPC 时移除 `--grpc`。`<previous>` 为同配置的上一版本程序，下载测试验证两个方向的检查点恢复。单线程 HTTP 测试分别阻塞文件池、登录池和已进入的用户查询，同时验证其他请求可以完成。归档发布的中断验证使用[独立故障版](native-archive-upload.md#故障测试)。

## 传输限速

任务历史通过通用接口提交限速和预期限速版本。Memory 与 SQLite 共用版本、所有者及状态检查。SQLite 的 `transfer_task_limits` 以任务序号关联主记录，删除主记录时级联清理。没有附表记录的旧任务按速率 0、版本 0 加载。内存中的令牌、等待队列和并发许可随进程结束释放。

原生下载在本地 `download_limits` 附表中保存非零速率，普通上传使用已有 JSON 快照，原生归档使用恢复记录。参数、版本冲突和跨协议恢复见[传输限速与并发控制](transfer-limits.md)。
