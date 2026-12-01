# `std.url`

`Url.parse` 解析 RFC 3986 的绝对 URI 或相对引用，保留组成部分的原始拼写。`Url.absolute` 从 Unicode DNS 名或 IPv6 字面量、解码后的路径段、查询字段和片段构建绝对 URL。Unicode 主机转换为 ASCII DNS 标签，路径段和查询值按字节进行百分号转义。

`isAbsolute` 检查是否有 scheme，`resolve` 解析相对引用，`normalized` 生成规范化的独立 URL。`withPathSegments`、`withQuery` 和 `withFragment` 分别替换路径、查询和片段。`requestTarget()` 返回供 HTTP 传输使用的原始路径和查询。

`QueryField` 保留查询字段顺序、重复项以及无 `=` 与空值的区别。`encodeQuery` 和 `decodeQuery` 可通过 `form: true` 使用 `application/x-www-form-urlencoded` 的空格和加号规则。

`std.fs.Path.toFileUri()` 把绝对文件系统路径编码为 `Url`。`std.fs.Path.fromFileUri()` 接收 `Url` 或 URI 文本，转换为宿主路径并保留 Linux 文件名的原始字节。
