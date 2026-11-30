# HTTP 用户服务

用 `lyra run examples/http-service --locked --offline` 启动服务。默认监听 `127.0.0.1`，启动后打印系统分配的端口。用 `-- --port 8080` 传入固定端口。

- `GET /users/7` 返回 `{"id":7,"name":"Ada"}`。
- `POST /users` 接收 `{"name":"Grace"}`，返回 `201` 和新增用户。数据保存在当前进程内。
- `GET /users/8` 在新增用户前返回 `404`，新增后返回对应记录。
- 提供 `--cert` 和 `--key` 可启用 HTTPS。使用 `--upstream URL` 注册 `GET /upstream`，可用 `--ca` 指定出站请求的信任根。

[HTTP 核心 API](../../std/http/README.md) · [SQL 驱动接口](../../std/sql/README.md)
