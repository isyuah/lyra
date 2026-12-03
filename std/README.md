# 原生标准包和 C 边界

直接 `import std.io.{readLine}`、`import std.sql.{withDatabase}` 或 `import std.toml.{parseToml}`。编译器从随工具链安装的源码解析标准包，编译出的应用不需要复制这些 `.ly` 文件。

| 场景 | 标准库入口 |
|---|---|
| 可空值和业务错误 | 无需导入的 [`Option` / `Result` 方法](core/README.md)；如 `map`、`orElse`、`expect`、`toResult` 和 `transpose` |
| 文本、Unicode、集合 | [`std.text`](text/README.md) 的构建器、Unicode 归一化和字素迭代，以及 [`std.collections`](collections/README.md) 的惰性迭代、稳定排序、哈希和有序 Map/Set、Deque、Heap |
| 标准流、文件和目录 | [`std.io`](io/README.md) 的 `Reader`、`Writer`、文件定位读写和管道，以及 [`std.fs`](fs/README.md) 的原生 `Path`、文件元数据、链接、只读文件系统、目录/文件监听和内存映射 |
| 程序参数、环境与子进程 | [`std.os`](os/README.md) 的环境快照、宿主路径、作用域进程、可取消管线、终端/PTY 和账户查询 |
| 选项与部署配置 | [`std.cli`](cli/README.md) 的 `Command`、`parseArgs`；[`std.config`](config/README.md) 的 `Config`、类型化配置键 |
| 日期、延时与日志 | [`std.time`](time/README.md) 的 `Duration`、注入时钟和 IANA 时区，以及 [`std.log`](log/README.md) 的结构化记录及 sink |
| 并发、上下文与同步 | 内置 `Channel<T>`、`select`、`for await`、`awaitOutcome` 和 `FrozenList<T>`；[`std.task`](task/README.md) 的 `TaskLocal` 用法；[`std.sync`](sync/README.md) 的 `Locked<T>` 和原子操作 |
| GC 监控 | [`std.gc`](gc/README.md) 的堆使用量、回收次数和停顿时间快照 |
| 结构化数据 | [`std.json`](json/README.md) 的有界流与精确十进制数，[`std.jsonl`](jsonl/README.md) 的按行编解码，[`std.toml`](toml/README.md) 的日期时间映射，[`std.csv`](csv/README.md)、[`std.xml`](xml/README.md) 和 [`std.cbor`](cbor/README.md) 的流 API |
| SQL | [`std.sql`](sql/README.md) 的连接池、事务、预编译语句和驱动接口 |
| 网络、HTTP 与 TLS | [`std.net`](net/README.md) 的 TCP、UDP、CIDR、DNS 和本机 IPC，[`std.url`](url/README.md) 的 URL、相对引用和 IDNA，[`std.tls`](tls/README.md) 的双向传输、mTLS 与 SNI，[`std.httpTls`](httpTls/README.md) 的 HTTPS 服务端，[`std.http`](http/README.md) 的请求、响应与协议升级，以及 [`std.websocket`](websocket/README.md) 的握手和帧接口 |
| 字节、摘要与安全 | [`std.encoding`](encoding/README.md) 的字节编码与增量转码，[`std.hash`](hash/README.md) 的摘要和校验和，[`std.crypto`](crypto/README.md) 的消息鉴别、密钥、证书和认证加密 |
| 标识符、匹配和数值 | [`std.rand`](rand/README.md) 的伪随机和系统随机，[`std.uuid`](uuid/README.md) 的 v4、v5、v7，[`std.regex`](regex/README.md) 的线性正则，[`std.math`](math/README.md) 的常用数学及 BigInt，以及 [`std.decimal`](decimal/README.md) 的十进制运算 |
| 压缩、归档和上传 | [`std.compression`](compression/README.md) 的 gzip、zlib、DEFLATE、Zstd，[`std.archive`](archive/README.md) 的 TAR/PAX、ZIP64，[`std.httpMultipart`](httpMultipart/README.md) 和 [`std.httpCompression`](httpCompression/README.md) 的正文适配器 |
| 测试工具 | 内置 `#assert`，[`std.testing`](testing/README.md) 的夹具以及 `lyra test` 的基准、fuzz 和 LCOV 行覆盖率 |

JSON 和 TOML 通过 `#derive(Json)` 与 `#derive(Toml)` 生成类型自身的编解码成员。用 `public` 或 `export` 公开成员后，调用方只需导入类型。多层空值和对象身份图可能需要显式映射。

需要按运行时类型检查公开字段时，可显式导入 `std.reflect.typeName`、`fieldCount`、`fieldNames` 和 `field`。反射 API 不替代静态 JSON/TOML 派生，也不暴露私有字段。

## 宿主平台

SDK 的目标为 Windows x64 及 Linux x86-64、AArch64。共享流和文件系统接口在两端使用相同的字节计数、资源生命周期和错误类型。宿主路径、文件权限、信号、进程组和时区数据保留平台语义。Linux 文件系统可包含非 UTF-8 路径及 POSIX 所有者和权限。Windows 使用宽字符路径、Win32 文件属性和 Job Object，符号链接创建受系统权限约束。Linux 上受根目录约束的读写依赖 5.6 及以上内核的 `openat2`。 [文件系统](fs/README.md) · [系统接口](os/README.md) · [时区](time/README.md)

## 从 0.1.0-alpha.2 迁移

- 自定义 `ClientTransport` 可以通过 `ClientStream` 的可选尾部读取回调报告响应 trailers。HTTP 便捷函数新增可注入的传输参数，TCP 和 UDP 入口新增套接字或拨号选项。把这些函数赋给显式类型的回调时，按新签名调整类型或用闭包转发所需参数。
- `Rows.columns` 反映当前结果集。需要跨多个结果集时，运行查询前选择 `multipleResults`，读完当前结果集后调用 `nextResult()`。维护穷举分支时处理新增的 `TransactionOutcome.NotStarted`、`SqlErrorKind` 及 `IoErrorKind` 取值。
- 新的 `Path`、字节流和只读文件系统接口可以与现有的文本路径调用一起使用。处理宿主原生路径时，从 `cwdPath()` 或 `listDir(Path)` 取得 `Path`，把原生名称保留到真正需要显示时。

## C 接口

在低层绑定中可以按原 C 符号显式声明 `extern fn`。例如，Linux x86-64 的 libc `llabs` 使用 64 位整数：

```text
extern fn llabs(value: Int): Int;
fn main(): Unit { print(llabs(-12)) }
```

| Lyra 声明 | 本切片的 C ABI |
|---|---|
| `Int` | `int64_t`，不是常见的 32 位 C `int` |
| `Bool` | `uint8_t`，传 `0/1`，返回非零为真 |
| `CPtr` | 不透明的 C 指针；安全 Lyra 不解引用、不做指针算术 |
| `String` | Lyra 不可变、有长度的 UTF-8 字符串句柄，**不是 `char*`** |
| `Bytes` | Lyra 不可变、带长度的原始字节句柄，**不是 `unsigned char*`** |
| 返回 `Unit` | C `void`；不能作为形参 |

声明 C 函数属于受信任的底层边界，作者必须对照 C 头文件保证 ABI、线程和生命周期相符。用 SDK 的 `<lyra/string.h>` 读取 `String`、`Bytes` 的只读视图；视图只在这次 C 调用内借用。普通 class 或内联 struct 不能直接出入这个 ABI，同一 C 符号也不能声明成两份不相容的签名。绑定需要原生指针或出参时，由薄 C 适配层明确转换。可用 `lyra import-c` 显式生成头文件绑定；普通构建不自动查找第三方库，也不让 Lyra 异常越过 C 帧。
