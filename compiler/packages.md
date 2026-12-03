# Lyra 包工具

## 两个本地包

```sh
lyra new demo/app --name acme/app
lyra new demo/config --name acme/config --lib
```

`new` 创建 `"kind": "app"` 的可执行包；`--lib` 创建 `"kind": "lib"` 的库，不需要入口 `main`。手写清单未指定 `kind` 时默认为应用。`lyra new hello` 默认使用包名 `local/hello`。在 `demo/lyra.json` 声明开发成员：

```json
{ "workspace": { "members": ["app", "config"] } }
```

在 `demo/app/lyra.json` 中增加依赖；简称 `cfg` 只在调用方生效，不是包名：

```json
{
  "name": "acme/app", "version": "0.1.0",
  "dependencies": {
    "cfg": { "name": "acme/config", "version": "^0.1.0", "path": "../config" }
  }
}
```

`lyra lock demo/app` 会为整个 workspace 生成 `demo/lyra.lock`。`lyra fetch demo --locked --offline` 校验同一张图；workspace 全部是本地依赖时不需要注册中心、缓存或 `curl`。本地成员的锁摘要针对清单；编辑本地 `.ly` 文件不需要重新锁，和已发布包的整包摘要不同。

`lyra.json` 使用严格 UTF-8 JSON，字段名和字符串使用双引号。包名采用小写 ASCII `scope/name`，各段以字母开头、以字母或数字结尾，中间允许数字和连字符。`scope` 最多 39 字节，`name` 最多 64 字节。依赖简称须是标识符，`self` 和 `std` 用作内置导入根。版本和范围都写成字符串，SemVer 禁止 `+` 构建元数据。版本约束支持精确版本、`^1.2.3`、`^0.2.3`、`^0.0.3`；预发布版要显式选择。解析器优先沿用满足条件的锁，对不兼容依赖会回溯尝试其他可行版本；没有解时给出依赖链。

## 分发源码包

```sh
lyra pack demo/config -o config.lypkg
lyra pack demo/config --registry ./center
```

第一条输出可按 SHA-256 校验的确定性归档，包含清单、`src/` 下的普通文件（包括 `.macros/`、`.typedMacros/`、`.decorators/`、`.expressions/` 中的实现）、`inputs/` 下由 `macroInputs` 明确声明的只读宏输入，以及 `native/` 下明确声明的 C/C++ 源码、头文件和静态库。打包拒绝符号链接。第二条写入 v1 发现文档、包摘要、版本文档和制品。重复打包相同内容会沿用该版本，修改制品内容后需更新版本号。发布依赖指向同一个中心时写 `"registry": "self"`，跨中心时写明确的 HTTP(S) 基地址。[宏输入说明](../std/meta/README.md)

在上例把 `cfg` 的 `path` 换成 `"registry": "../../center"`，用 `lyra lock demo` 锁定发布版本，再用 `lyra fetch demo --locked` 下载制品。将同一个目录树交给静态 HTTP(S) 服务后，可以将 `registry` 改为服务基地址并重新生成锁。协议布局见[注册中心 RFC](../rfc/registry-protocol.md)。

## 增删、更新和检查依赖

从包目录运行这些命令。工作区根下可以通过 `--package app` 选择成员。

| 命令 | 行为 |
|---|---|
| `lyra add acme/my-tool` | 从默认注册中心选最新 active 正式版本，写入 `^<版本>`，并下载整张依赖图。显式来源用 `--registry`。 |
| `lyra add --path ../config --as cfg` | 从目标清单读取包名和版本。也可以用 `--exact` 固定版本，或用 `--version` 指定范围。 |
| `lyra remove cfg` | 按依赖简称或完整包名移除一个直接依赖，并从锁中删去已不可达的包。 |
| `lyra update [目标]` | 保持清单范围，重选 active 版本。指定目标时，可以同时调整必要的传递依赖，其他仍兼容的直接依赖继续用锁定版本。 |
| `lyra tree` / `lyra why acme/json` | 查看锁定图或引入某包的依赖链。已下载的包可显示清单里的依赖简称。 |
| `lyra outdated [--all] [--exit-code]` | 显示当前版本、已知范围内的最高 active 版本和注册中心最高 active 版本。`--all` 包含传递依赖。 |
| `lyra lock [DIR]` | 只读元数据，生成格式 3 的锁。`--update` 重选 active 版本。 |
| `lyra fetch [DIR] --locked` | 验证锁并获取制品、展开源码和 README。 |

默认简称取包名末段，把连字符换成下划线。若已占用，尝试在前面加 scope 和下划线。两者都已占用时，用 `--as` 指定。再次添加同一身份会更新已有声明，显式指定新简称可为它增加一条声明。`add`、`remove` 将清单和锁成对写入。`add`、`update` 可用 `--no-fetch` 跳过下载，下载失败后可运行 `lyra fetch` 继续。

格式 3 在 `members` 记录工作区成员的相对路径和包身份。`packages` 记录确切版本、来源、摘要和直接依赖边。路径包的 `manifestSha256` 覆盖整个清单，改简称或空白后也要重锁。注册中心包的 `sha256` 对应制品。将格式 2 的旧锁移出工作区，运行 `lyra lock` 生成新锁后提交。

`--locked` 检查完整的锁定图，允许补下载缺失的制品。预热后可用 `lyra build . --locked --offline` 构建。`--offline` 禁用网络，可以读取本地静态注册中心。网络注册中心的离线状态取自最近的摘要。在线解析会重新检查撤回和封禁，已锁的撤回版本可按原摘要沿用，封禁版本不可构建。查询支持 `--json`，结构化诊断用 `--diagnostics=json` 写到 stderr。

## 依赖缓存

`lyra cache path` 显示实际位置。可用 `LYRA_CACHE` 覆盖，默认使用 Windows 的 `%LOCALAPPDATA%/Lyra/cache`、Linux 的 `$XDG_CACHE_HOME/lyra` 或 `~/.cache/lyra`。公开制品和展开源码按 SHA-256 跨项目共享，元数据按来源分区。受限资源在同一来源和凭据下跨项目共享。编辑器只读已展开的依赖，缺包时用 `lyra fetch` 预热。HTTP(S) 传输使用 SDK 自带的 libcurl helper，`LYRA_REGISTRY_CA_FILE` 可指定 PEM 信任链。

`lyra cache verify` 检查制品摘要和展开源码。用 `lyra fetch` 修复损坏条目。`lyra cache prune` 默认清理 30 天未使用的条目，可设置 `--older-than 7d` 或 `--max-size 2GiB`。正在使用或一小时内访问过的条目会保留。清理后如需离线构建，可先运行 `lyra fetch --locked`。

## 远程发布和搜索

```sh
lyra config set registry https://registry.example
lyra login
lyra publish demo/config --readme demo/config/README.md
lyra search config --keyword cli --keyword tools --license "MIT OR Apache-2.0" --publisher acme --sort name
lyra registry yank acme/config@0.1.0
```

`lyra config get registry` 显示默认中心，`lyra config unset registry` 清除它。用户配置文件是 Windows 的 `%LOCALAPPDATA%/Lyra/config.json` 或 Linux 的 `$XDG_CONFIG_HOME/Lyra/config.json`，后者在未设置 `XDG_CONFIG_HOME` 时使用 `~/.config/Lyra/config.json`。配置可直接写成 `{ "registry": "https://registry.example" }`。`publish`、`search` 和 `registry` 子命令可传 `--registry <URL>` 临时覆盖，`login` 和 `logout` 可以直接带 URL。包依赖按 `lyra.json` 和 `lyra.lock` 中的来源解析。

登录从终端或标准输入读取令牌。Windows 写入凭据管理器，Linux 写入用户独占的配置目录。CI 可同时设置 `LYRA_REGISTRY_SOURCE` 和 `LYRA_REGISTRY_TOKEN`。发布可通过 `--metadata <JSON>` 提供描述、许可证、关键词、链接和发布者签名。

搜索返回 JSON，每项可包含 `license`。`--keyword`、`--license` 和 `--publisher` 均可重复。同一种筛选的值满足任意一个即可，不同筛选和自由文本查询须同时满足。`--sort name` 按完整包名排序，既可搜索也可直接浏览。重复传入 `--sort` 时须使用同一个值。筛选和 `name` 排序需要注册中心在发现文档中声明支持。翻页时保留同一查询、筛选、排序和 `--limit`，把 `nextCursor` 传给 `--cursor`。调整查询条件时从第一页开始。

包所有者可用 `lyra registry unyank <包名>@<版本>` 取消撤回。管理员可用 `lyra registry ban <包名>[@<版本>] --reason <原因>` 封禁，再用 `lyra registry unban <包名>[@<版本>]` 恢复原状态。

`build`、`run` 和 `test` 在包解析后校验源码、宏输入、SDK 与原生目标文件、静态库的内容指纹。现有可执行文件及其 PDB 也匹配时，直接复用构建结果和警告，跳过解析、类型检查、LLVM lowering 和链接。每次直接校验项目输入与产物内容；未变化的 SDK 文件用文件身份、大小和系统变更时间复用其摘要。构建记录使用 `LYRA_CACHE/compiler/builds/`，未设置时写入输出目录的 `.lyra-cache/builds/`。删除或修改产物、输入变化、损坏或缺失记录会触发构建；`--rebuild` 可跳过构建结果和 SDK 摘要的复用。

对包内 `native.sources`，Clang 先按当前头文件搜索结果预处理，再以完整依赖、编译参数和 SDK 工具内容校验各 C/C++ 目标文件。缓存写入使用已经核对的文件快照。若无法用快照复现编译输入，则直接编译该源码。归档按有序的目标文件内容复用，最终产物按实际链接的归档内容校验。`build`、`run` 和各测试入口共享 `LYRA_CACHE/compiler/native/`，未设置时使用 workspace 的 `build/.lyra-cache/native/`。`--rebuild` 强制重编并重新归档。通过 `--link` 接入 GNU linker script 或 thin archive 的构建仍逐次链接。

原生目标文件缓存仍使用同一缓存根下的 `objects/`，键包含精确 LLVM IR、目标三元组、CPU、LLVM 版本及代码生成选项。前端重跑后若 LLVM IR 未变，仍可命中目标文件缓存。构建记录只用于同一输出路径，不把其他目录里的可执行文件或 PDB 恢复到这里。

## 随包分发原生库

```json
{
  "name": "acme/image", "version": "0.1.0", "kind": "lib",
  "native": {
    "sources": ["native/resize.c", "native/codec_adapter.cpp"],
    "headers": ["native/include/resize.h", "native/include/codec_adapter.hpp"],
    "includeDirs": ["native/include"],
    "archives": {
      "linux-x64": ["native/linux/libcodec.a"],
      "linux-arm64": ["native/linux-arm64/libcodec.a"],
      "windows-x64": ["native/windows/codec.lib"]
    }
  }
}
```

四项都可省略。仅随包编译源码时可省去 `archives`。声明目标静态库时，构建选择当前目标对应的列表。Linux 归档须包含当前架构的 ELF 目标文件，Windows 须包含 x64 COFF 目标文件。预编译 C++ 库需匹配 SDK 的目标 ABI 和标准库。Windows x64 使用 LLVM-MinGW UCRT 与 `libc++`，Linux x64 和 ARM64 使用 `libstdc++`。

`native.when` 可追加条件原生输入，例如 `[{"cfg":"windows","sources":["native/win.c"]},{"cfg":"unix","sources":["native/posix.c"]}]`。每个命中的对象按清单顺序在公共项之后叠加，重复路径只取首次出现的位置。条件读取当前包的 `cfg`，目标共用同一份依赖图和锁文件。发布时，源码包收录公共项及所有条件项声明的原生文件。

`build`、`run`、`test` 使用 SDK 自带的 Clang、目标头文件和归档器。`.c` 按 C17 编译，`.cpp`、`.cc` 和 `.cxx` 按 C++23 编译。同一个包可以混用两类源码。可用的标准库设施取决于 SDK 随附的 `libc++` 或 `libstdc++` 版本。编译器默认搜索包自己的 `native/` 和显式声明的头目录，下游构建会自动链接传递依赖的原生库。

`--release` 对 Lyra 代码和包内 C/C++ 源码按函数和数据分节，链接器回收未引用的节。Release SDK 同样为 runtime 和随 SDK 从源码编译的依赖分节。预编译静态库的回收粒度取决于其已有的节布局。

要从 Lyra 调用 C++，在封装里用 `extern "C"` 导出函数，再用 Lyra 的 `extern fn` 绑定。可以用 `CPtr` 传递对象句柄，由 C++ 封装创建和销毁对象，并把 C++ 异常转换成错误返回值。

C/C++ 代码和静态库以原生代码运行，由包作者负责内存安全。构建直接编译声明的文件，不运行包提供的脚本，也不读取宿主 Clang 配置。`--link` 可接入包外已经构建好的库。

## 构建脚本

包可以声明 `"scripts": { "prepare": { "command": "generate-inputs", "outputs": ["src/generated.ly"] } }`。构建报告包名、版本、来源、声明命令和缺失产物。脚本授权的边界见[模块与包 RFC](../rfc/modules-packages.md)。

## 代码生成

在 `lyra.json` 的 `generate` 对象中声明具名任务。下面的 `openapi` 任务把描述文件传给 `my-openapi-generator`，生成 `self.generated.api` 模块。

```json
{
  "generate": {
    "openapi": {
      "tool": "my-openapi-generator",
      "args": ["api/openapi.yml", "src/generated/api"],
      "inputs": ["api/openapi.yml"],
      "outputs": ["src/generated/api/"],
      "publishInputs": ["api/openapi.yml"]
    }
  }
}
```

```lyra
import generated("openapi") self.generated.api.{Client}
```

`tool` 可以是 `PATH` 中的可执行文件名，或包内路径，例如 `tools/openapi.exe`。参数直接传给可执行文件。目录输入和输出以 `/` 结尾。同一任务可以声明多个输出，目录输出中的文件由该任务负责。不同任务的输出路径不能重叠。一个生成模块的 `.ly` 源文件由同一任务负责，其他包通过公开 API 导入。

在包目录运行 `lyra generate openapi --plan` 查看工具、输入输出、权限及授权摘要，再运行 `lyra generate openapi --allow <摘要>`。可以用 `--package <目录>` 从其他目录运行。`lyra generate` 按输入输出关系执行所有任务，每个任务有自己的授权摘要。指定任务时，其上游产物应已生成且通过校验。工具发生变更时使用新摘要授权。可以用 `toolDigests` 按 `windows-x64`、`linux-x64` 或 `linux-arm64` 固定工具 SHA-256。

工具在独立暂存目录运行，相对路径沿用包内拼写。工具获得声明输入的副本。Windows 使用 AppContainer，Linux 使用 Landlock 与 seccomp。`network: true` 声明网络需求，`--offline` 关闭网络并使用对应的授权摘要。工具成功并校验产物后，Lyra 一起发布任务的输出及 `lyra.generated.json`。进程中断留下的发布事务由下次生成恢复。将生成源码和来源记录一同提交，可以在无需安装生成工具的环境构建。

任务可声明 `"cfg": "all(windows, profile = \"release\")"`。构建和检查校验当前启用的任务。即使旧的生成产物还在磁盘，停用任务的输出也会从源码、资源和原生输入中排除。活跃任务的输入依赖停用产物时，诊断会指出产物和生产任务的条件。`lyra generate --target <目标> --release --cfg <键=值> --plan` 可以查看其他配置的任务计划，生成工具由宿主执行。为 `test` 条件生成时加 `--test`。

`pack` 会校验所有声明任务的输入、输出和来源记录。源码包包含生成源码、产物和记录。`publishInputs` 中的输入也随包交付，其他仅供重新生成的输入可保留在作者工程中。

任务可将 `sourceMap` 指向其声明的 JSON 产物。映射按行记录，行号从 1 开始。省略 `lineCount` 时映射一行。

```json
{
  "version": 1,
  "mappings": [
    {"generated": "src/generated/api/client.ly", "generatedLine": 12, "input": "api/openapi.yml", "inputLine": 40, "lineCount": 3}
  ]
}
```

编辑器的定义跳转打开生成的 Lyra 声明。VS Code 中的 **Lyra: Show Generation Origin** 显示任务、工具摘要和原始输入，有位置映射时可跳到对应输入行。 [设计记录](../docs/adr/0008-explicit-embed-and-generation.md)
