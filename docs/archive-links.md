# 保留归档中的文件软链接与硬链接

使用[独立完整性核验](integrity-verification.md) 检查软链接目标、硬链接拆分与合并，核验不创建链接。

适用于同一批次内的普通文件。以 LLVM 为例，若 `clang-cl.exe`、`clang++.exe` 是指向 `clang.exe` 的相对软链接，选中这三个名称后，只发送一份文件正文和两条链接。若多个名称原本指向同一个硬链接文件，解包后它们仍共享文件身份。大小和内容相同、身份不同的普通文件各自传输。

可先执行[归档传输预检](archive-preflight.md)，确认目标是否在本次选择内、硬链接节省量及目标冲突。打包前可通过[链接查询](native-files.md#检查链接关系)核对选择范围。网页在「列表设置」开启「显示链接信息」后，可查看相对目标并手动补选同目录文件。解包后可用 `stat --same-file-as` 比较两个普通文件的身份。使用 `copy` 降级后产生的独立副本会返回 `sameFile: false`。

## 在哪里开启

| 场景 | 发起方 | 哪台机器允许恢复链接 |
| --- | --- | --- |
| 原生批量上传 | `upload --archive --preserve-links` | 接收网盘加 `--allow-archive-links` |
| 打包保存 | `download --archive --preserve-links` 或网页「列表设置」 | 只生成归档，无需开启恢复 |
| 下载并解包 | 以上下载命令加 `--extract` | 原生客户端按本次命令恢复 |
| 服务器间上传 | `task upload --https-mode verified` 或 `--peer-protocol grpc`，另加 `--preserve-links` | 目标网盘开启恢复 |
| 从远端网盘拉取 | `task extract --peer ... --preserve-links` | 执行任务的网盘开启恢复 |

服务端默认关闭链接恢复。开启后仍要求已有的登录、文件访问和上传权限，且每次传输都要显式请求保留。网页批量上传和远端拉取使用现有后台任务，由服务端压缩或解包。网页打包下载只保存归档，后续由用户选择的解包工具决定是否恢复链接。

```powershell
netdisk upload --server https://localhost:8443 --username user --archive --preserve-links --relative-to "D:\SDK" --source "D:\SDK\bin" --source "D:\SDK\lib" --destination "E:\副本"
netdisk download --server https://localhost:8443 --username user --protocol grpc --grpc-port 8444 --archive --preserve-links --extract --link-fallback copy --source "E:\副本\bin" --source "E:\副本\lib" --destination "D:\还原"
```

- 命令行未指定方法时，保留链接默认用 `zstd`，默认级别 4。也可选 `tar`、`gzip`、`bzip2`、`xz`、`lz4`、`lzma`、`lzip`、`lzop`、`compress`。ZIP、7-Zip 和其他编码器组合会被拒绝。普通归档仍默认 ZIP。
- 默认 `--link-fallback error`。只有需要解包时才能指定降级策略。选 `copy` 后，遇到文件系统不支持、缺少软链接创建特权等建链限制，可从本批次暂存的普通文件复制内容。不会额外下载。缺失目标、越界、同名冲突、写入失败或校验失败仍会终止操作。
- 建议解包到空目录。若安装路径本身经过目录联接点，请改用它指向的实际目录作为源路径，只保留末端的文件链接。在 Windows 上，创建软链接可能需要开发者模式或相应权限。复制的文件彼此独立，后续修改不会同步。即使加 `--confirmed` 也只允许覆盖普通文件，不替换已有软链接或目录。覆盖普通文件采用更换目录项的方式，不修改该文件的其他硬链接。
- 未开启保留时沿用原行为。目录内的软链接会跳过，硬链接各写一份正文。任意 URL、直接解包本地归档、Java 兼容及旧式上传均不能开启保留。

## 如何选取文件

1. 软链接必须是相对路径，直接或经过最多 32 层软链接指向选中范围内的普通文件。请同时选中所有中间链接及最终文件。可以选整个目录，或用 `--relative-to` 保留基目录下的相对布局。平铺时会根据新的归档路径重算链接文本。目录链接、联接点、绝对目标、循环、缺失目标和路径中间的链接均不支持。
2. 硬链接按文件系统和文件身份分组。每组第一次遇到的普通条目携带正文，后续名称通过 tar 硬链接引用该条目。未选中的同一文件的其他名称不会加入归档。
3. 打包前扫描名称和身份，发送时复查来源。在传输中不要修改源目录。不会整批缓存正文，也不提供跨文件的一致性快照。显式选择最多 10,000 项，网页打包上限为 1,000 项。发送端另有 256 MiB 的索引预算。
4. 解包先暂存普通文件，保留链接描述。正常收尾、摘要检查和目标验证完成后才准备链接。硬链接从归档根定位到普通条目，软链接从自身目录定位，允许不越出归档的前导 `../`。不以磁盘上的现有文件补足缺失目标，不允许通过链接写入子目录。
5. 沿用 100 万条目、64 MiB 路径、1 TiB 归档及 1 TiB 解包上限。链接占用条目和路径额度，降级副本占用解包额度。按依赖先后逐项发布。失败会清理未发布的暂存文件，已创建的目录可能保留。发布途中失败可能保留已发布的文件或链接。部分发布回执的 `publishedFiles` 只计带正文的普通文件，即使它与文件总数相同，也要在重试前核对链接。

## 协商与回执

HTTP 能力使用 `archiveLinks` 和 `backgroundArchiveLinks`，gRPC 使用 `archive_links` 和 `background_archive_links`。版本 1 分别声明生成、恢复、两种链接、允许复制、最大深度和方法列表。新客户端遇到不支持的对端会报错，用户可自行选择普通传输。

- HTTP 打包请求在选择对象中加 `"preserveLinks":true`，响应带 `Netdisk-Archive-Links: 1`。上传以 `Netdisk-Archive-Linked-Directory` 替代原目录头，编码不变，同时发送 `Netdisk-Archive-Links: 1` 和 `Netdisk-Archive-Link-Fallback: error` 或 `copy`。后台任务把 `preserveLinks` 和 `linkFallback` 写在上传请求或拉取请求的 `peerArchive` 内。
- gRPC 在 `linked` 中传递 `options` 及选择或目标目录，外层原路径字段留空，下载响应头确认 `preserve_links`。旧端不会拿到可直接执行的完整请求。
- `fileCount` 和 `extractedSize` 仍为带正文的普通文件数和字节数，摘要覆盖完整归档。已协商的解包回执另有 `links`，其中 `symbolic`、`hard` 是归档中的链接数，`copiedSymbolic`、`copiedHard` 是其中改为副本的数量，`copiedBytes` 是额外写入字节数。HTTP 和命令行用十进制字符串，gRPC 用无符号整数。未协商的旧回执没有该对象。
- 任务详情、已有 WSS 通知和回执查询沿用同一计数。使用 `--archive-receipts sqlite` 和 `--task-history sqlite` 时，通过附表随原记录保存和清理。未开启持久化的记录仍仅在当前进程有效。

## 本机回归

使用支持软硬链接的临时目录和具有建链权限的账号。`--browser` 需要已有的网页测试环境，`--previous` 可指定上一版程序。关闭 gRPC 构建时去掉 `--grpc`。

```powershell
python -B tests/archive_links.py build/grpc-functional/tools/netdisk/netdisk.exe --grpc --all-methods --browser
```
