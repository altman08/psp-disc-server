# psp-disc-server

用 C 实现的 PPSSPP 游戏镜像服务器。把现有命令中的 `python3 serve_games.py` 换成 `./src/serve_games`，目录、端口和 ADB 参数沿用原写法。Linux 优先通过 `sendfile()` 把指定文件区间直接发送到 TCP 套接字。若系统或文件系统不支持该调用，程序会尝试通过内核管道使用 `splice()`。两条路径都避免把镜像数据读入应用程序缓冲区。若两者均不可用，则回退到分块读取。

## 构建与启动

在 Linux 上安装 C 编译器和 Make，然后在项目根目录运行：

```sh
make
./src/serve_games --help
./src/serve_games ~/psp "/mnt/nas/PSP Games"
```

默认监听所有 IPv4 接口的 `8123` 端口。在 PPSSPP 的远程光盘设置中手动填写服务器的局域网 IP、端口和目录 `/`。也可以直接打开游戏 URL，例如 `http://192.168.1.20:8123/Some%20Game.iso`。使用自己的主机地址和文件名，按 Ctrl+C 停止服务。

## 命令行

```text
./src/serve_games [-h] [--port PORT] [--adb SERIAL] [--quiet] dirs [dirs ...]
```

| 参数 | 用法 |
| --- | --- |
| `dirs` | 指定一个或多个游戏目录。多个目录连续填写。同名文件按目录顺序取第一个。 |
| `--port PORT` | 指定监听端口，默认 `8123`。 |
| `--adb SERIAL` | 为指定设备执行 `adb reverse`，可重复使用。此时主机只监听 `127.0.0.1`。需要在主机的 `PATH` 中安装 `adb`。 |
| `--quiet` | 关闭请求日志，保留启动信息和错误输出。 |
| `-h`、`--help` | 显示帮助并退出。 |

例如，为两台 Android 设备转发同一个自定义端口：

```sh
./src/serve_games --port 9000 --adb SERIAL_A --adb SERIAL_B --quiet ~/psp
```

将两个序列号替换为 `adb devices` 中的实际值。两台设备都可以通过 `http://127.0.0.1:9000/Some%20Game.iso` 访问主机上的镜像。任一设备转发失败时，服务启动失败。

## 列表与读盘

`GET /` 返回各目录顶层普通文件的合并列表，按名字排序、去重，每一行是一个 URL 编码的文件名。列表和查找都会读取目录当前内容。PPSSPP 对镜像发送 `HEAD` 获取大小，再用带 `Range: bytes=起点-终点` 的 `GET` 随机读盘，起点和终点均包含在响应中。服务器支持 HTTP/1.1 连接复用，也接受每次读取后关闭连接的客户端。

## 测试

```sh
make test
make clean
```

`make test` 会构建 C 版，并用同一套黑盒测试分别启动 Python 参考脚本和 C 程序。测试需要 Python 3.6 或更新版本、UTF-8 文件系统编码以及可用的默认端口 `8123`。测试使用临时游戏目录、超过 4 GiB 的稀疏文件和模拟的 `adb` 程序。可以通过 `make test PYTHON=python3.11` 选择解释器。

Linux x86-64 上可运行 `make test-transfer`，用支持故障注入的 `strace` 验证实际的文件传输调用。测试会在 Range 发送途中模拟调用不受支持和套接字暂时不可写，并逐字节校验收到的数据。

C 实现基于 darkhttpd 提交 `71dd1e983d6b18b0d4cd6f80d07b7bb1e24c5df1`，保留了单线程事件循环、套接字发送和文件传输实现。许可证见 [src/COPYING](src/COPYING)。
