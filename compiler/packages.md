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

`lyra.json` 使用严格 UTF-8 JSON，字段名和字符串使用双引号。包名采用小写 ASCII `scope/name`，各段以字母开头、以字母或数字结尾，中间允许数字和连字符。`scope` 最多 39 字节，`name` 最多 64 字节。依赖简称须是标识符。版本和范围都写成字符串，SemVer 禁止 `+` 构建元数据。版本约束支持精确版本、`^1.2.3`、`^0.2.3`、`^0.0.3`；预发布版要显式选择。解析器优先沿用满足条件的锁，对不兼容依赖会回溯尝试其他可行版本；没有解时给出依赖链。

## 分发源码包

```sh
lyra pack demo/config -o config.lypkg
lyra pack demo/config --registry ./center
```

第一条输出可按 SHA-256 校验的确定性归档，包含清单、`src/` 下的普通文件（包括 `.macros/`、`.typedMacros/`、`.decorators/`、`.expressions/` 中的实现）、`inputs/` 下由 `macroInputs` 明确声明的只读宏输入，以及 `native/` 下明确声明的 C/C++ 源码、头文件和静态库。打包拒绝符号链接。第二条写入 v1 发现文档、包摘要、版本文档和制品。重复打包相同内容会沿用该版本，修改制品内容后需更新版本号。发布依赖指向同一个中心时写 `"registry": "self"`，跨中心时写明确的 HTTP(S) 基地址。[宏输入说明](../std/meta/README.md)

在上例把 `cfg` 的 `path` 换成 `"registry": "../../center"`，用 `lyra lock demo` 锁定发布版本，再用 `lyra fetch demo --locked` 下载制品。将同一个目录树交给静态 HTTP(S) 服务后，可以将 `registry` 改为服务基地址并重新生成锁。协议布局见[注册中心 RFC](../rfc/registry-protocol.md)。

| 命令 | 行为 |
|---|---|
| `lyra lock DIR` | 只读取元数据生成格式 2 锁，已有且可用的锁优先。 |
| `lyra lock DIR --update` | 主动重选满足约束的 active 版本。 |
| `lyra fetch DIR --locked` | 校验锁与清单，获取并展开锁定制品，校验版本文档引用的 README。 |
| `lyra fetch DIR --locked --offline` | 使用本地路径、静态中心和已校验的缓存，缺项时报所需资源和对应版本。 |

公开包缓存默认在 `<workspace>/.lyra/cache/`，可用 `LYRA_CACHE` 改路径。受限资源使用用户级缓存，按规范化来源和凭据隔离。HTTP(S) 传输使用 SDK 自带的 libcurl 程序，`LYRA_REGISTRY_CA_FILE` 可指定 PEM 信任链。在线解析重验摘要，包括使用已缓存制品的构建。离线构建只能看到最后获取的撤回或封禁状态。旧格式锁需要删除后重新运行 `lyra lock`，新锁可提交到源码管理。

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

含 C/C++ 源码的依赖、GNU linker script 和 thin archive 可引用额外文件。在能完整记录这些依赖前，涉及这些输入的构建不复用整个产物。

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

`build`、`run`、`test` 使用 SDK 自带的 Clang、目标头文件和归档器。`.c` 按 C17 编译，`.cpp`、`.cc` 和 `.cxx` 按 C++23 编译。同一个包可以混用两类源码。可用的标准库设施取决于 SDK 随附的 `libc++` 或 `libstdc++` 版本。编译器默认搜索包自己的 `native/` 和显式声明的头目录，下游构建会自动链接传递依赖的原生库。

要从 Lyra 调用 C++，在封装里用 `extern "C"` 导出函数，再用 Lyra 的 `extern fn` 绑定。可以用 `CPtr` 传递对象句柄，由 C++ 封装创建和销毁对象，并把 C++ 异常转换成错误返回值。

C/C++ 代码和静态库以原生代码运行，由包作者负责内存安全。构建直接编译声明的文件，不运行包提供的脚本，也不读取宿主 Clang 配置。`--link` 可接入包外已经构建好的库。

## 构建脚本

包可以声明 `"scripts": { "prepare": { "command": "generate-inputs", "outputs": ["src/generated.ly"] } }`。构建报告包名、版本、来源、声明命令和缺失产物。脚本授权的边界见[模块与包 RFC](../rfc/modules-packages.md)。
