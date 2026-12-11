# psp-disc-server

本项目计划基于 darkhttpd 用 C 实现 `serve_games.py`，供 PPSSPP 通过 HTTP Range 请求读取游戏镜像。

## 当前版本

`src/` 保存原版 darkhttpd 的完整服务器源码 `darkhttpd.c`、构建文件 `Makefile` 和许可证 `COPYING`。这三个文件原样取自本地 `source/darkhttpd/`，对应上游提交 `71dd1e983d6b18b0d4cd6f80d07b7bb1e24c5df1`。当前可执行文件使用 darkhttpd 的命令行接口。

从项目根目录构建并查看用法：

```sh
make -C src
./src/darkhttpd --help
```

用原版 darkhttpd 在本机端口 8123 提供一个游戏目录：

```sh
./src/darkhttpd ~/psp --addr 127.0.0.1 --port 8123
```

## 下一步的命令行兼容目标

C 版本的目标是完整兼容仓库中的 [serve_games.py](serve_games.py)。现有 Python 命令的用法如下。

```text
serve_games.py [-h] [--port PORT] [--adb SERIAL] [--quiet] dirs [dirs ...]
```

- `dirs` 接受一个或多个游戏目录，按命令行顺序查找同名文件。
- `--port PORT` 指定监听端口，默认为 `8123`。
- `--adb SERIAL` 可重复指定。程序为每个设备执行 `adb reverse`，并监听 `127.0.0.1`。省略该选项时监听所有 IPv4 接口。
- `--quiet` 关闭请求日志。
- `-h` 和 `--help` 显示帮助并退出。
