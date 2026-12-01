# std.fs：路径和目录

- `pathJoin(parts: String...): String` 使用本机分隔符连接非空片段；绝对路径替换已有部分，Windows 上没有盘符的根相对路径沿用已有卷。它只拼接，不解析 `.`、`..` 或符号链接，也不访问文件系统。
- `listDir(path): Result<List<String>, IoError>` 列出直接子项的名称而非完整路径，不含 `.` 和 `..`。顺序不作承诺。不能表示为 UTF-8 的名称使操作失败，不返回截断后的名单。
- `mkdirAll(path): Result<Unit, IoError>` 创建缺少的父目录，已存在的目录成功；同名文件或其他系统失败返回错误。`removeFile(path): Result<Unit, IoError>` 删除单个文件，不遍历目录。
- `stat(path, followSymlinks: true)` 返回 `Result<FileInfo?, IoError>`。缺失为 `Ok(None)`。`stat(file)` 从打开的句柄取样，路径重新指向其他文件时仍返回原句柄的信息。快照包含种类、大小、可用的时间、文件身份和硬链接数。`exists`、`isDir` 共享相同的路径检查。
- `rename(from, to, replace: false)` 是同文件系统的原子重命名，默认使用原生不覆盖操作；`copy(from, to, replace: false)` 复制文件，默认独占创建目标，不承诺原子替换或完整元数据复制。需要覆盖时显式指定 `replace: true`。
- `removeDir(path)` 只删除空目录，不递归。`cwd(): Result<String, IoError>` 读取当前进程的工作目录。
- `createTempFile(directory, prefix: String = "lyra-"): Result<TempFile, IoError>` 在指定目录独占创建文件，返回实际 `path` 和可写的 `file: File`，不关闭后再打开。前缀不可含 `/`、`\`、`:` 或 NUL。通过 `file.close()` 和 `removeFile(path)` 显式清理。
- `atomicWrite(path, bytes): Result<Unit, IoError>` 先写完并关闭同目录的独占临时文件，再通过原生重命名替换目标。读者不会看到部分写入；失败时清理临时文件并保留主错误。不复制原文件元数据，不承诺掉电持久性。

`Path` 保留本机拼写和原生字节。Linux 可表示非 UTF-8 名称，Windows 在 UTF-8 和宿主的宽字符路径之间转换，保留卷相对路径、根相对路径和 UNC 语义。`join`、`parent`、`prefix`、`root`、`components`、`name`、`stem` 和 `extension` 按宿主规则拆分或组合路径。`components()` 保留字面的 `.` 和 `..`，从根与卷前缀之后开始。`withName` 和 `withExtension` 校验替换内容，扩展名带前导点，用空字节串移除。`normalized()` 按字面处理分隔符、`.` 和 `..`，无需访问磁盘。路径比较使用存储的拼写，已打开文件可通过 `FileInfo.identity` 比较身份。

`cwdPath` 和 `listDir(Path)` 返回原生 `Path`。`mkdirAll`、`exists`、`isDir`、`copy`、`rename`、`removeFile`、`removeDir` 和 `atomicWrite` 都接受 `Path`。`walk` 从给定目录遍历并把符号链接作为独立条目。`createTempDir` 独占创建目录，`createTempFile` 可接收 `Path.bytes()` 并返回原生路径字节。`atomicWriteFrom` 接受 `Path` 和任意 `Reader`，可在发布前同步文件。

`readlink` 返回链接中存放的目标，`symlink` 和 `link` 分别创建软链接和硬链接。`chmod`、`chown` 和 `utimes` 显式选择是否跟随链接。Linux 文件元数据包含 `mode/uid/gid` 及可用的纳秒时间。Windows 单独提供文件属性和符号链接目标种类，并使用系统权限控制创建。时间精度由目标文件系统决定。

## 只读文件系统

`FileSystem.openRead` 返回独立的 `ReadFile`，由调用方关闭。`ReadDirFileSystem.readDir` 和 `StatFileSystem.stat` 提供独立的目录枚举和元数据能力。`stat` 查询缺失条目时返回 `Ok(None)`。`readFrom(filesystem, path, maxBytes)` 在限定字节数内收集并关闭文件。`DirectoryFileSystem`、`MemoryFileSystem` 和 `std.archive.mountArchive` 的返回值实现这三项能力。

相对 UTF-8 路径使用 `/`。`readDir` 和 `stat` 用单独的 `.` 表示根，拒绝绝对路径、空组件、`.` 或 `..` 子路径组件、反斜杠、冒号与 NUL。目录列表返回原始子项名称字节，顺序由实现决定。`FileMetadata` 为宿主、内存和归档共用的快照，来源缺失的字段为 `None`。

`DirectoryFileSystem` 从打开的根目录句柄访问后代。`stat` 可以查看最终链接自身，文件读取、目录枚举和中间路径都拒绝穿过链接。`createInRoot` 使用相同的路径规则独占创建普通文件。Linux 上这组操作使用 `openat2`，要求内核 5.6 或更新版本。Windows 使用相对根句柄打开，目录 junction 也受该规则约束。需要打开 Linux 非 UTF-8 路径时使用宿主 `Path` 接口。`MemoryFileSystem.put` 自动补齐父目录，`putDirectory` 可以注册空目录。文件系统操作是同步的，异步调用方可以把操作放进 `blocking`。
