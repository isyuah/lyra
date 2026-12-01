# Lyra RFC：注册中心协议 v1

**状态：** v1 客户端与注册中心的交互规范。依赖约束、模块和构建脚本语义见[模块、包与构建](modules-packages.md)。

注册中心提供可静态托管的读取面及版本化 API。读取方可以通过镜像完成包解析和构建，发布者通过 API 管理已发布版本。发布版本的内容不可变，包摘要记录可变的版本状态。

## 编码、地址与身份

- JSON 文档及包内 `lyra.json` 使用严格 UTF-8 JSON。读取方忽略未知字段，拒绝未知 schema、重复字段和未知状态。写 API 拒绝未知请求字段。v1 的文档结构见[JSON Schema](registry-v1.schema.json)。
- 时间戳使用 RFC 3339 UTC 秒精度，例如 `2026-11-30T12:00:00Z`。SHA-256 使用 64 位小写十六进制。版本采用严格 SemVer 2.0.0 的版本号和预发布段，禁止 `+` 构建元数据。
- 包名为小写 ASCII `scope/name`。每段以字母开头，以字母或数字结尾，中间可含连字符。scope 和 name 分别至多 39 和 64 字节。中心管理 scope 所有权和保留名称，初始保留 `lyra`、`pumpkin`、`std`、`core`、`admin`。
- 包身份由注册中心来源和完整包名组成。HTTP(S) 来源按小写 scheme 和 host、省略默认端口和末尾 `/` 规范化，禁止 userinfo、query 和 fragment。本地来源使用绝对路径，清单里的相对目录从清单所在目录解析。镜像的不同基地址形成不同包身份。
- 注册中心客户端禁止重定向。HTTPS 用于认证请求，loopback 可使用 HTTP 调试。其他 HTTP 地址仅支持公开匿名读取。发现文档的读取前缀是来源内的相对路径。使用 Bearer token 的 API 必须与发现文档来源同源。

## 发现文档和读取布局

所有来源在 `<base>/.well-known/lyra-registry.json` 提供发现文档。发现文档始终匿名可读，读取前缀相对于 `<base>`。缺失或无效返回 `registry_invalid`，不支持的协议返回 `protocol_unsupported`。

```json
{
  "schema": 1,
  "protocol": 1,
  "registry": {"name": "Pumpkin", "homepage": "https://pumpkin.example"},
  "access": "public",
  "auth": {"scheme": "bearer"},
  "read": {"packages": "packages/", "artifacts": "artifacts/"},
  "write": {"api": "https://pumpkin.example/v1"},
  "capabilities": ["publish", "yank", "search", "ban"],
  "search": {"filters": ["keyword", "license", "publisher"], "sorts": ["relevance", "recent", "name"]},
  "trust": {"publisherSignatures": "optional"},
  "keys": [],
  "limits": {"artifactBytes": 67108864, "readmeBytes": 1048576, "searchLimit": 100}
}
```

`access` 为 `public` 或 `restricted`。`auth.scheme` 固定为 `bearer`。`write` 缺省或为空表示没有 API。`keys` 可省略，v1 保留为空数组。`trust.publisherSignatures` 为 `optional` 或 `required`。`artifactBytes` 和 `readmeBytes` 是中心的上限，SDK 打包上限为 64 MiB。`searchLimit` 缺省为 100。公开镜像复制读取面，设 `write: null`、清空 `capabilities` 并省略 `search`。

声明 `search` capability 的中心可提供 `search` 对象。对象内的 `filters` 和 `sorts` 都是必需数组，允许为空，各自的元素必须唯一。`filters` 接受 `keyword`、`license` 和 `publisher`，`sorts` 接受 `relevance`、`recent` 和 `name`。未知的筛选名或排序值使发现文档无效，客户端返回 `registry_invalid`。基础搜索始终支持 `relevance` 和 `recent`。客户端发起请求前须确认每个筛选名和 `name` 排序均已在对应数组中声明。省略 `search` 对象的中心提供基础搜索。

以下路径中的 `packages/` 和 `artifacts/` 由发现文档指定。

| 路径 | 内容 |
| --- | --- |
| `packages/<scope>/<name>.json` | 可变的包摘要 |
| `packages/<scope>/<name>/<version>.json` | 不可变的版本文档 |
| `packages/<scope>/<name>/<version>/readme.md` | 可选的 UTF-8 Markdown |
| `artifacts/<sha256>.lypkg` | `application/vnd.lyra.source-package`，`LYRA-PACK-1` 源码归档 |

源包可包含 `lyra.generated.json` 以及 `.lyra/resources-v1`。后者保存按原始路径排序的构建资源，包括大小写不同的名称和空目录。项目的生成任务声明可指定额外随包发布的输入路径。中心按整包字节计算 SHA-256，SDK 校验生成来源和资源条目后将编译所需的普通源码展开到磁盘。

包摘要由 `schema: 1`、`name`、`updatedAt`、`versions` 组成。`versions` 按 SemVer 升序排列，每项有 `version`、`sha256`、`publishedAt` 和 `status`。`yanked` 项必须给出 `yankedAt`，`banned` 项必须给出 `bannedAt` 和至多 500 字符的公开 `banReason`。

版本文档由 `schema: 1`、`name`、`version`、`sha256`、`kind`、`dependencies`、`publishedAt` 和可选的 `display`、`readme`、`signatures` 组成。`kind` 为 `app` 或 `lib`。依赖项含 `name`、`range`、`registry`，按这三个字段排序。`registry` 为 `self` 或规范化的 HTTP(S) 来源，`self` 继承当前包来源。清单里的依赖简称留在制品内。发布包只能依赖注册中心中的包。

`display` 可含 `description`、`license`、`keywords`、`repository`、`homepage`。描述最多 500 字符，许可证为至多 64 字符的 SPDX 表达式，关键词最多 10 个且每项最多 32 字符，链接为绝对 HTTPS URL。`readme` 指针包括固定的 `path: "readme.md"`、`sha256` 和 `bytes`。README 的媒体类型为 `text/markdown; charset=utf-8`，图片使用 HTTPS 外链，渲染方负责清洗 Markdown。

## 解析、验证与缓存

1. `lyra lock` 获取发现文档、包摘要和选中版本的版本文档，生成完整依赖图。`lyra.lock` 格式 3 中的注册中心包记录 `id`、`source`、`name`、`version`、制品 `sha256` 及排序的依赖包 ID。路径包和工作区成员的锁结构见[模块与包 RFC](modules-packages.md#包身份解析和锁)。
2. `lyra fetch`、构建和检查按已解析的图获取制品。读取方核对摘要与版本文档的包名、版本、SHA-256，再校验制品摘要和包内清单的包名、版本、kind 及 `(name, range, registry)` 依赖集合。`fetch` 也获取版本文档引用的 README，并验证字节数和摘要。验证不符返回相应的完整性错误。
3. `--locked` 要求锁与当前清单及有效的锁定依赖图一致。在线读取者每次解析都重验包摘要，即使已有锁和制品缓存。有 ETag 时使用 `If-None-Match`，304 使用已验证的缓存，200 校验后更新缓存。
4. `--offline` 使用本地注册中心及最后一次取得的缓存。离线状态取决于最后取得的包摘要，因此只有重新联网重验才可发现新的撤回或封禁。缺项提示对应的资源、包名与已知版本和摘要。LSP 以只读离线方式使用已经展开的源码。

| 状态 | 解析及构建 |
| --- | --- |
| `active` | 可参与新解析与锁定构建 |
| `yanked` | 新解析跳过。已有锁精确匹配摘要时可沿用并告警 |
| `banned` | 新解析跳过。正在沿用的锁定版本报错并显示原因。中心的制品路径返回 404 |

发现文档使用 `public, max-age=300` 和强 ETag。公开摘要使用 `public, max-age=60, must-revalidate`。公开的不可变资源可使用 `public, max-age=31536000, immutable`。受限中心的相同资源须使用 `private` 及 `Vary: Authorization`，按来源和凭据隔离本地缓存。401 和 403 响应不进入读取缓存。读取正确性以条件请求和完整性校验为准。

## 鉴权及 API

公开中心的读取可以匿名完成，受限中心在摘要、版本文档、README、制品和搜索上要求 `read` 能力。Bearer token 由中心签发、可撤销，能力为 `read`、`publish`、`yank`、`admin`。客户端将凭据绑定到规范化后的来源。公开数据的匿名读取及发现请求不发送 token。

`lyra login [URL]` 从终端或标准输入接收 token 并保存至用户受限存储，有 API 时用 `GET <write.api>/me` 验证。响应包括 `account`（`handle` 和可选 `displayName`）、`capabilities`、`scopes` 和 `admin`。`lyra logout [URL]` 删除本机凭据。自动化可同时提供 `LYRA_REGISTRY_SOURCE` 和 `LYRA_REGISTRY_TOKEN`。

`lyra config set registry URL` 在用户的严格 JSON 配置中保存默认远程中心。`login`、`logout`、`publish`、`search` 和 `lyra registry` 的治理子命令在省略显式来源时使用默认值。包身份及依赖解析取清单、版本文档和锁文件中的来源。

### 发布与治理

`PUT <write.api>/packages/<scope>/<name>/versions/<version>` 使用 `multipart/form-data`。`artifact` 为必需的 `.lypkg`，媒体类型 `application/vnd.lyra.source-package`。可选 `metadata` 为 `application/json`，仅允许展示字段和 `signatures`。可选 `readme` 为 `text/markdown; charset=utf-8`。中心从归档的严格 JSON 清单提取包名、版本、kind 及依赖，并核对 URL、访问权限、上限、签名和制品摘要。

`publish` 能力和 scope 所有权授权发布。中心先验证制品、元数据和 README，再使新版本一起可见。首次写入返回 201，相同内容幂等重放返回 200，内容不同返回 409 `version_exists`。成功响应含 `name`、`version`、`sha256`、`status`、`publishedAt`、`summaryUrl`、`versionUrl`、可选 `readmeUrl` 和 `artifactUrl`，以及指向版本文档的 `Location`。

| `POST` 路径，相对于 `write.api` | 行为 |
| --- | --- |
| `/packages/<scope>/<name>/versions/<version>/yank`、`/unyank` | 所有者用 `yank` 能力切换 `active` 与 `yanked` |
| `/packages/<scope>/<name>/versions/<version>/ban`、`/unban` | 管理员封禁或恢复此版本 |
| `/packages/<scope>/<name>/ban`、`/unban` | 管理员封禁当前所有版本或恢复当前已封禁版本 |

封禁请求包含 `{ "reason": "..." }`，原因至多 500 字符。解封恢复封禁前的状态。包级动作只影响当时已有的版本。成功响应为受影响的状态对象或 `versions` 数组，重复调用返回当前状态。对 `banned` 版本调用撤回或取消撤回返回 409 `banned`。

CLI 发布命令为 `lyra publish DIR [--registry URL] [--metadata FILE] [--readme FILE]`。治理命令为 `lyra registry yank|unyank PACKAGE@VERSION`、`lyra registry ban PACKAGE[@VERSION] --reason TEXT` 及对应的 `unban`，均可传 `--registry URL`。本地 `lyra pack DIR --registry DIRECTORY` 生成公开静态读取面，先写不可变资源再原子更新摘要。

### 搜索

具备 `search` capability 的中心提供 `GET <write.api>/search`。`q` 保持自由文本查询语义，最多 200 字符。`limit` 默认 20，范围为 1 至 `limits.searchLimit`。`cursor` 是不透明字符串，省略或传空字符串时从第一页开始。

| 可选筛选参数 | 匹配规则 |
| --- | --- |
| `keyword` | 对包关键词做 Unicode 大小写折叠后精确匹配 |
| `license` | 按原字符串精确匹配 SPDX 表达式 |
| `publisher` | 按原字符串精确匹配发布者的 `handle` |

每个筛选可在 URL 中重复传入，例如 `keyword=cli&keyword=tools`。同名参数的值取 OR，不同筛选之间以及筛选与 `q` 之间取 AND。

| `sort` | 排序规则 |
| --- | --- |
| `relevance` | 相关性降序，同分时按 `recent` 的规则排序 |
| `recent` | 更新时间降序，同一时间按完整包名升序 |
| `name` | 按完整包名的 ASCII 字典序升序 |

有 `q` 时默认按 `relevance` 排序。空查询默认按 `recent` 浏览，显式指定 `relevance` 时也按 `recent` 处理。`sort=name` 同样适用于空查询。

中心只返回至少有一个 `active` 版本的包。每项包含包名、`latest`、更新时间、发布者及可选的 `description`、`keywords` 和 `license`。`latest` 按 SemVer 优先级取最高的 `active` 版本，展示字段来自该版本。`license` 使用与版本文档 `display.license` 相同的 SPDX 表达式。

响应包含 `items` 和 `nextCursor`，翻页结束时 `nextCursor` 为 `null`。游标绑定规范化后的查询。规范化使用 URL 解码后的 `q`（缺省视为空），以及 `limit` 和 `sort` 的生效值。`keyword` 折叠大小写后，每组筛选值分别去重和排序。`license` 和 `publisher` 保留原值。等价的筛选顺序、重复值和关键词大小写可复用游标。游标无效或对应的规范化查询发生变化时，中心返回 HTTP 400 `invalid_cursor`。

### 错误与重试

HTTP 错误使用 RFC 9457 `application/problem+json`，含稳定 `code` 和面向人的 `detail`。401 必须带 `WWW-Authenticate: Bearer`，429 必须带 `Retry-After`。客户端只对 408、425、429、500、502、503、504 有界重试，并处理 `Retry-After`。

| HTTP 状态 | `code` |
| --- | --- |
| 400 | `invalid_cursor` |
| 401 | `authentication_required` |
| 403 | `forbidden`、`read_only` |
| 404 | `package_not_found`、`version_not_found`、`artifact_not_found` |
| 409 | `version_exists`、`digest_mismatch`、`banned` |
| 413 | `payload_too_large`、`readme_too_large` |
| 415 | `unsupported_media_type` |
| 422 | `invalid_name`、`invalid_version`、`invalid_manifest`、`invalid_metadata`、`invalid_signature`、`signature_required` |
| 429 | `rate_limited` |
| 500 / 503 | `internal` / `unavailable` |

## 发布者签名

签名覆盖以下四行 UTF-8 文本，每行包括末尾 LF。

```text
lyra-release-v1
<name>
<version>
<sha256>
```

签名记录的 `algorithm` 为 `ed25519`。`publicKey` 为 32 字节公钥，`sig` 为 64 字节签名，`keyid` 为原始公钥的 SHA-256。三者均以无填充的 base64url 编码。提供的签名须验证，策略 `required` 要求至少一个有效签名。发布时由中心把公钥绑定到发布账号，版本文档携带公钥供读者验签。签名信任依赖中心，签名覆盖制品身份，展示内容由版本文档单独提供。

## 协议演进

协议主版本由发现文档声明，读取文档独立声明 schema。v1 可增加可选读取字段及通过发现文档协商的搜索选项。变更必需字段、枚举语义和写请求契约时需要版本化。组织和 scope 级可见性、中心签名及透明度日志、闭源制品留给后续协议。
