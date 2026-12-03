# std.fs：路径和目录

- `pathJoin(parts: String...): String` 使用本机分隔符连接非空片段；绝对路径替换已有部分，Windows 上没有盘符的根相对路径沿用已有卷。它只拼接，不解析 `.`、`..` 或符号链接，也不访问文件系统。
- `listDir(path): Result<List<String>, IoError>` 列出直接子项的名称而非完整路径，不含 `.` 和 `..`。顺序不作承诺。不能表示为 UTF-8 的名称使操作失败，不返回截断后的名单。
- `mkdirAll(path): Result<Unit, IoError>` 创建缺少的父目录，已存在的目录成功；同名文件或其他系统失败返回错误。`removeFile(path): Result<Unit, IoError>` 删除单个文件，不遍历目录。
- `stat(path, followSymlinks: true)` 返回 `Result<FileInfo?, IoError>`。缺失为 `Ok(None)`。`stat(file)` 从打开的句柄取样，路径重新指向其他文件时仍返回原句柄的信息。快照包含种类、大小、可用的时间、文件身份和硬链接数。`exists`、`isDir` 共享相同的路径检查。
- `diskSpace(path)` 查询已有文件或目录所在卷的总空间、空闲空间和调用方可用空间，单位为字节。Linux 的保留块和 Windows 的配额可能让可用空间小于空闲空间。
- `glob(pattern, root:)` 从根目录返回排序后的相对 `Path`。模式用 `/` 分段，`*`、`?`、`[a-z]`、`[!abc]` 匹配单段，独立的 `**` 可以跨目录。默认按字面大小写匹配，隐藏点文件需要显式前导 `.` 或 `includeHidden: true`。目录链接本身可以匹配，遍历跳过链接指向的子树。
- `rename(from, to, replace: false)` 是同文件系统的原子重命名，默认使用原生不覆盖操作；`copy(from, to, replace: false)` 复制文件，默认独占创建目标，不承诺原子替换或完整元数据复制。需要覆盖时显式指定 `replace: true`。
- `removeDir(path)` 只删除空目录，不递归。`cwd(): Result<String, IoError>` 读取当前进程的工作目录。
- `createTempFile(directory, prefix: String = "lyra-"): Result<TempFile, IoError>` 在指定目录独占创建文件，返回实际 `path` 和可写的 `file: File`，不关闭后再打开。前缀不可含 `/`、`\`、`:` 或 NUL。通过 `file.close()` 和 `removeFile(path)` 显式清理。
- `atomicWrite(path, bytes): Result<Unit, IoError>` 先写完并关闭同目录的独占临时文件，再通过原生重命名替换目标。读者不会看到部分写入；失败时清理临时文件并保留主错误。不复制原文件元数据，不承诺掉电持久性。

`tryFileLock(path, mode:, create:)` 尝试取得文件的共享锁或独占锁。已被占用时返回 `Ok(None)`，成功后可调用 `FileLock.close()`。`withFileLock` 在回调结束时释放锁，遇到竞争返回 `Busy`。`withFileLockAsync` 在阻塞池尝试获取锁，遇到竞争时可取消地等待，并在回调及子任务收尾后释放锁。

跨进程协作应锁定一个路径稳定的独立锁文件。Linux 使用 `flock`，Windows 锁定整个字节范围，其他句柄的读写也可能受限。锁的存续期跟随已打开的文件，替换锁文件会改变后续调用所锁定的对象。`create: true` 会保留已有文件内容。

`Path` 保留本机拼写和原生字节。Linux 可表示非 UTF-8 名称，Windows 在 UTF-8 和宿主的宽字符路径之间转换，保留卷相对路径、根相对路径和 UNC 语义。`join`、`parent`、`prefix`、`root`、`components`、`name`、`stem` 和 `extension` 按宿主规则拆分或组合路径。`components()` 保留字面的 `.` 和 `..`，从根与卷前缀之后开始。`withName` 和 `withExtension` 校验替换内容，扩展名带前导点，用空字节串移除。`normalized()` 按字面处理分隔符、`.` 和 `..`，无需访问磁盘。路径比较使用存储的拼写，已打开文件可通过 `FileInfo.identity` 比较身份。

`canonicalize()` 查找实际条目并跟随符号链接，返回绝对路径。`relativeTo(base)` 按字面处理路径组件，把 `base` 视为目录并计算到达目标的路径。跨根路径及无法抵消前导 `..` 的基准路径返回 `Invalid`。`toFileUri()` 与 `Path.fromFileUri()` 在绝对 `Path` 和 RFC 8089 URI 之间转换，保留 Linux 文件名的原始字节，Windows 使用盘符或 UNC 共享路径。

`cwdPath` 和 `listDir(Path)` 返回原生 `Path`。`mkdirAll`、`exists`、`isDir`、`copy`、`rename`、`removeFile`、`removeDir` 和 `atomicWrite` 都接受 `Path`。`walk` 从给定目录遍历并把符号链接作为独立条目。`createTempDir` 独占创建目录，`createTempFile` 可接收 `Path.bytes()` 并返回原生路径字节。`atomicWriteFrom` 接受 `Path` 和任意 `Reader`，可在发布前同步文件。

`readlink` 返回链接中存放的目标，`symlink` 和 `link` 分别创建软链接和硬链接。`chmod`、`chown` 和 `utimes` 显式选择是否跟随链接。Linux 文件元数据包含 `mode/uid/gid` 及可用的纳秒时间。Windows 单独提供文件属性和符号链接目标种类，并使用系统权限控制创建。时间精度由目标文件系统决定。

## 变更监听与内存映射

`withDirectoryWatch` 监听直接子项，`withFileWatch` 监听父目录中的指定名称，文件删除后重建也能继续收到事件。`FileWatcher.next()` 异步返回创建、修改、删除事件或 `Rescan`。读取可取消，监听随回调及其子任务结束。操作系统丢失事件或队列达到容量后继续到达新事件时，应在收到 `Rescan` 后重新枚举或查询条目状态。

`withMappedFile` 只读映射文件，`withWritableMappedFile` 显式创建共享可写映射。可以指定任意起始字节偏移和长度，`readAt` 与 `writeAt` 使用映射内偏移和调用方提供的缓冲区。映射在回调退出时释放。可写映射受原文件大小约束，可调用 `sync()` 请求持久化。映射期间应协调对同一文件的大小变更。

## 只读文件系统

`FileSystem.openRead` 返回独立的 `ReadFile`，由调用方关闭。`ReadDirFileSystem.readDir` 和 `StatFileSystem.stat` 提供独立的目录枚举和元数据能力。`stat` 查询缺失条目时返回 `Ok(None)`。`readFrom(filesystem, path, maxBytes)` 在限定字节数内收集并关闭文件。`DirectoryFileSystem`、`MemoryFileSystem` 和 `std.archive.mountArchive` 的返回值实现这三项能力。

相对 UTF-8 路径使用 `/`。`readDir` 和 `stat` 用单独的 `.` 表示根，拒绝绝对路径、空组件、`.` 或 `..` 子路径组件、反斜杠、冒号与 NUL。目录列表返回原始子项名称字节，顺序由实现决定。`FileMetadata` 为宿主、内存和归档共用的快照，来源缺失的字段为 `None`。

`DirectoryFileSystem` 从打开的根目录句柄访问后代。`stat` 可以查看最终链接自身，文件读取、目录枚举和中间路径都拒绝穿过链接。`createInRoot` 使用相同的路径规则独占创建普通文件。Linux 上这组操作使用 `openat2`，要求内核 5.6 或更新版本。Windows 使用相对根句柄打开，目录 junction 也受该规则约束。需要打开 Linux 非 UTF-8 路径时使用宿主 `Path` 接口。`MemoryFileSystem.put` 自动补齐父目录，`putDirectory` 可以注册空目录。文件系统操作是同步的，异步调用方可以把操作放进 `blocking`。

## 资源嵌入

```lyra
import std.fs.{EmbeddedFileSystem, FileSystem, readFrom}
import std.io.{TransferFailure}

const logo: Bytes = #embed("assets/logo.png")
const title: String = #embed("assets/title.txt")
const site: EmbeddedFileSystem = #embed("frontend/dist", exclude: ["**/*.map"])

fn index(): Result<Bytes, TransferFailure> {
    readFrom(site as dyn FileSystem, "index.html", 1048576)
}
```

`#embed` 使用声明所在包的根目录和 `/` 分隔的字面量。`Bytes` 保留原始文件内容，`String` 校验 UTF-8。目录常量以所选目录为根，保留路径大小写及空目录。`include` 和 `exclude` 在目录内匹配，`*`、`?` 匹配单段，`**` 可跨层。选中的资源随源码包分发，其内容和目录成员参与构建缓存校验。
