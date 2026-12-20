# gRPC 阶段 0.5 传输实验

这组探针用于定位 Windows 本机 TLS 传输的吞吐和 CPU 成本。它不注册到生产路由，运行时只监听 IPv4 回环的临时端口。测试程序只支持受控客户端和逐次指令，不能作为文件服务器使用。

## 复测

使用配置了 `NETDISK_BUILD_GRPC_PROBE=ON` 的 Release 构建目录。准备与构建时相符的 OpenSSL DLL、OpenSSL 命令行和 Python 3.10+（含 psutil）。每次输出使用新文件名，程序拒绝覆盖已有 CSV。以下命令在仓库根目录运行。

~~~powershell
[Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false)
$build = 'build/grpc05'
cmake --build $build --target netdisk-grpc-probe netdisk-grpc-benchmark
$bin = "$build/tests/grpc-probe"
$bench = "$bin/netdisk-grpc-benchmark.exe"
$runner = 'tests/grpc-probe/benchmark.py'
python -B -X utf8 tests/grpc-probe/run_probe.py "$bin/netdisk-grpc-probe.exe"
python -B -X utf8 $runner $bench "$build/tail-run.csv" --mib 3 --tail 317 --blocks 256 1024 --rounds 1
python -B -X utf8 $runner $bench "$build/size-run.csv" --mib 64 --rounds 5
python -B -X utf8 $runner $bench "$build/args-run.csv" --mib 128 --blocks 256 1024 --rounds 5 --modes direct --no-echo --profile read64 --profile frame256 --profile no-bdp
python -B -X utf8 $runner $bench "$build/pair-run.csv" --pairs 4 --mib 32 --blocks 1024 --modes direct --rounds 5
~~~

如果 OpenSSL 不在 PATH 中，传入 `--openssl` 指定程序路径。证书与随机样本保存在临时目录。若本机 OpenSSL 需要配置文件，可在当前进程设置 `OPENSSL_CONF`。主项目的 CMake 缓存由维护者管理。

## 计时与校验

- 每对进程在计时前加载同一份随机文件，预分配相同大小的接收区，建立 TLS 连接。每次传输只计入内存取数、协议处理、收发与写入接收区。计时后对接收区计算 SHA-256，核对字节数和块数，清空接收区。该测试故意保存整个样本用于计时后校验，不能用它推断生产传输的每连接常驻开销。
- 每项先预热一次，随后按固定随机种子逐轮打乱顺序。CSV 中 round=0 是预热。每项取多轮中位数，并检查最小值、最大值和逐轮差异。
- 单连接由 C++ 客户端的单调时钟计时。并发使用独立的客户端和服务端进程对，按第一条指令发出至最后一次客户端完成的总墙钟时间计算聚合吞吐。它衡量多进程并发，不代表单个 Channel 上的 HTTP/2 多流或单个完成队列的扩展性。
- 每个进程分别统计用户态加内核态 CPU 时间、内核态时间、上下文切换与约 10 ms 间隔采样的工作集。并发时 CPU 和切换数按方向求和，内存为各进程采样峰值之和。总 CPU 应在每轮先将两端相加再取中位数。短任务 CPU 读数有量化误差。
- HTTPS 对照采用固定 HTTP/1.1 请求和响应头、Content-Length、Asio TLS 及项目的 WriteRemaining。上传发送端输出缓冲为 1,028 KiB，下载为 260 KiB。仅重现传输部分，不经过生产 Beast 路由、归档、磁盘或用户认证。这里只能同组比较。

## 对照组

| 名称 | 行为 |
| --- | --- |
| push / pull | C++ 客户端流上传、服务端流下载。各方向同一时刻只有一个未完成的写 |
| receipt | 连续上传，每 4 MiB 和最后一块发累计回执，客户端并行读取，核对递增和最终长度 |
| echo | 每写一个块等待完整回显，按单向有效载荷计吞吐。此行 tx、rx 分别指客户端、服务端 |
| fresh | 每块释放上一个消息的正文存储，再由中间缓冲调用 set_data |
| copy | 保留消息容量，仍使用中间缓冲和 set_data |
| direct | 直接填充复用的 mutable_data 字段。仍有 Protobuf 序列化和接收区写入 |
| read64 | 两端只设置 GRPC_ARG_TCP_READ_CHUNK_SIZE 为 65,536 |
| frame256 | 两端只设置 GRPC_ARG_HTTP2_MAX_FRAME_SIZE 为 262,144 |
| no-bdp | 两端只关闭 GRPC_ARG_HTTP2_BDP_PROBE |
| --variant LABEL EXE | 额外启动独立链接的实验程序，用相同样本和默认参数与现有二进制交错比较 |

`--pairs` 与 `--mib` 分别控制进程对数和每对样本大小。每个变体都有独立进程，使用大样本前需预留内存。若需比较多组结果，请保留操作系统、处理器、编译及链接参数、依赖版本和测试时系统负载。
