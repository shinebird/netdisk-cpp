# 本地自签名证书与私有 CA

没有公网证书时，可以为每台网盘生成独立的自签名证书，将**公有证书**交给需要连接它的原生客户端或另一台网盘。已有私有 CA 时可以直接使用其根证书。两种方式都保留证书链、有效期和目标主机名校验。网页的信任配置见下文。

## 一台网盘和一个原生客户端

在只允许网盘服务账号访问的目录运行下面的 PowerShell 示例。使用 OpenSSL 3 或更新版本，输出文件名应当尚未使用。把示例中的 `192.168.1.20` 和 `disk.home.arpa` 换成客户端实际访问的 IP 和 DNS 名称。只在本机使用时可以只保留 `localhost` 和 `127.0.0.1`。地址或名称变更后需要重新签发。

```powershell
@('[req]', 'distinguished_name=dn', '[dn]') | Set-Content -Encoding ascii netdisk.cnf
openssl req -config netdisk.cnf -x509 -newkey rsa:2048 -noenc -days 180 `
    -subj "/CN=disk.home.arpa" `
    -addext "subjectAltName=DNS:localhost,IP:127.0.0.1,DNS:disk.home.arpa,IP:192.168.1.20" `
    -addext "basicConstraints=critical,CA:FALSE" -addext "extendedKeyUsage=serverAuth" `
    -keyout disk.key -out disk.pem
openssl x509 -in disk.pem -noout -sha256 -fingerprint -dates -ext subjectAltName
```

`disk.key` 是无口令私钥，仅保留在提供服务的机器上。请勿放在网盘可下载目录中。通过可信渠道核对 `disk.pem` 的 SHA-256 指纹后再配置客户端。命令用法见 [OpenSSL req](https://docs.openssl.org/3.5/man1/openssl-req/) 和 [subjectAltName](https://docs.openssl.org/3.5/man5/x509v3_config/)。

用现有数据库启动网盘。以下示例只监听回环，HTTPS、WSS 和 gRPC 共用证书。局域网使用时将两个监听地址替换为网盘的局域网 IP，并按需限制访问范围。未启用 gRPC 的构建省略两个 gRPC 参数。

```powershell
netdisk serve --database-path users.db --listen-address 127.0.0.1 --http-port 8443 `
    --grpc-listen-address 127.0.0.1 --grpc-port 8444 `
    --tls-cert-chain disk.pem --tls-private-key disk.key
```

在第二个终端执行以下命令，按提示输入账号密码。

```powershell
$server = @('--server','https://127.0.0.1:8443','--username','user','--tls-ca-file','disk.pem')
netdisk ls @server
netdisk ls @server --protocol grpc --grpc-port 8444
```

`ls`、`stat`、`upload`、`download`、`task` 和兼容入口 `netdisk-upload` 共用这一选项。它也适用于 HTTPS 归档直链。任务记录不保存该路径，重新执行命令时再次传入。只接收入站连接的服务端不需要为自己的证书设置出站信任。

## 两台网盘互传

假设发送端 B 使用 `b.pem`，接收端 C 使用 `c.pem`。两台机器各自保管自己的私钥。使用私有 CA 签发时，将下表中的受信证书换成签发端根证书，服务端的证书链包含所需的中间证书。

| 运行位置 | 应配置的信任 |
| --- | --- |
| 执行 `netdisk task upload` 的客户端 A | 同时信任 B 和 C，分别登录两台服务器 |
| B 的 `netdisk serve` | `--tls-ca-file c.pem`，用于 B 连接 C |
| C 的 `netdisk serve` | 仅接收时无需配置。还要反向发送时传 `--tls-ca-file b.pem` |

在 A 上合并两个公有证书并提交任务。建议为不同网盘签发不同的主题名称。

```powershell
Get-Content b.pem,c.pem | Set-Content -Encoding ascii peers.pem
netdisk task upload --server https://b.home.arpa:8443 --username user `
    --peer https://c.home.arpa:8443 --peer-username receiver --tls-ca-file peers.pem `
    --peer-protocol grpc --peer-grpc-port 8444 --source 'D:\照片' --directory 'E:\备份' --wait
```

要使用 [HTTPS 校验上传](transfer-tasks.md#服务器间-https-校验上传)，将 `--peer-protocol grpc --peer-grpc-port 8444` 替换为 `--https-mode verified`，仍需 A 信任 B 和 C、B 信任 C。B 关闭对端校验时不提供此功能。省略这组选项会使用旧版 HTTPS 上传，可能覆盖文件。向原 Java 版发送请指定 [`--https-mode java`](transfer-tasks.md#向原-java-版上传)，仍需让 A 和 B 信任 C 的证书。

### 从接收端发起下载

若 B 上有文件，C 能连接 B，可以在 C 发起[远端拉取](transfer-tasks.md#从远端网盘主动拉取)。C 启动时指定 `--tls-ca-file b.pem`，B 只接收入站请求时无需配置出站信任。A 上的命令仍需信任两台服务器。

```powershell
netdisk task extract --server https://c.home.arpa:8443 --username receiver `
    --peer https://b.home.arpa:8443 --peer-username user --tls-ca-file peers.pem `
    --peer-protocol grpc --peer-grpc-port 8444 --source 'D:\照片' --directory 'E:\备份' --wait
```

使用网页时，浏览器也要能访问并信任两个 HTTPS 登录地址。执行端独立校验证书链和主机名。若执行端关闭了对端验证，远端拉取入口不可用。

## 信任范围与排查

- 指定 `--tls-ca-file` 时，当前程序实例的所有出站 HTTPS 和 gRPC 连接仅信任该 PEM 中的证书。这也影响 HTTPS 登录、代理隧道内的 TLS 和归档直链。如需访问公共网站，证书集也要包含所需的公共根证书。
- 启动时一次读取，文件最大 16 MiB，允许多个 PEM CERTIFICATE 块。不要混入私钥或其他内容。不能与 `--tls-verify-peer false` 一起使用。更换证书后重新启动相关进程。
- 未指定时保留各协议的默认信任配置，仍可分别使用 `SSL_CERT_FILE` 和 `GRPC_DEFAULT_SSL_ROOTS_FILE_PATH`。如握手失败，先检查对端端口、证书有效期、信任文件和 SAN。使用 IP 访问时需要对应的 IP 条目。

## 浏览器和 WSS

浏览器自行验证页面、HTTPS 登录和 WSS 连接。网盘参数不修改操作系统或浏览器的信任库。两台网盘通过网页发起上传时，浏览器还需要信任目标登录站点。

长期使用网页建议由受控的本地 CA 签发服务器证书。以 Windows 上的 Edge 为例，确认签发者和指纹后，可在当前用户的证书管理器中，将该 CA 的**公有根证书**导入「受信任的根证书颁发机构」，重新打开浏览器检查 HTTPS 站点。该操作会影响此用户的其他应用，受管理设备请遵守组织策略。不要导入服务器私钥，也不要把任意来源的证书设置为可信根。参见 [Edge 证书验证说明](https://learn.microsoft.com/deployedge/microsoft-edge-security-cert-verification)和 [Windows 证书存储管理](https://learn.microsoft.com/windows-server/identity/ad-cs/inspect-certificates-manage-certificate-stores)。

## 本机验证

```powershell
python -B tests/local_tls.py build/grpc-functional/tools/netdisk/netdisk.exe --grpc
```

关闭 gRPC 的构建去掉 `--grpc`。脚本生成临时证书和数据库，使用回环地址，覆盖受信和不受信证书、主机名不匹配、私有 CA、多证书互传、文件和归档操作。
