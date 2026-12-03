[cfg(windows)]
extern fn lyraOsWindowsAceBuild(sid: String, mask: UInt32, flags: UInt8, deny: Bool): ManagedHandle;
[cfg(windows)]
extern fn lyraOsWindowsAceValidate(bytes: Bytes): Int;
[cfg(windows)]
extern fn lyraOsWindowsAceTrustee(bytes: Bytes): ManagedHandle;
[cfg(windows)]
extern fn lyraOsWindowsAceMask(bytes: Bytes): UInt32;
[cfg(windows)]
extern fn lyraOsWindowsAceStatus(result: ManagedHandle): Int;
[cfg(windows)]
extern fn lyraOsWindowsAceBytes(result: ManagedHandle): Bytes;
[cfg(windows)]
extern fn lyraOsWindowsAceText(result: ManagedHandle): String;
[cfg(windows)]
extern fn lyraOsWindowsReadDacl(path: String): ManagedHandle;
[cfg(windows)]
extern fn lyraOsWindowsDaclStatus(result: ManagedHandle): Int;
[cfg(windows)]
extern fn lyraOsWindowsDaclKind(result: ManagedHandle): Int;
[cfg(windows)]
extern fn lyraOsWindowsDaclRevision(result: ManagedHandle): Int;
[cfg(windows)]
extern fn lyraOsWindowsDaclCount(result: ManagedHandle): Int;
[cfg(windows)]
extern fn lyraOsWindowsDaclProtected(result: ManagedHandle): Bool;
[cfg(windows)]
extern fn lyraOsWindowsDaclEntry(result: ManagedHandle, index: Int): Bytes;
[cfg(windows)]
extern fn lyraOsWindowsAclEntries(count: Int): ManagedHandle;
[cfg(windows)]
extern fn lyraOsWindowsAclEntryAt(entries: ManagedHandle, index: Int, ace: Bytes): Unit;
[cfg(windows)]
extern fn lyraOsWindowsApplyDacl(path: String, entries: ManagedHandle, count: Int, revision: Int, inheritance: Int): Int;

/// Windows 文件系统 DACL 操作的错误。
[cfg(windows)]
pub enum WindowsAclError {
    /// 路径、SID、ACE 或 ACL 格式不合法。
    Invalid,
    /// 文件系统或写入方式不支持此操作。
    Unsupported,
    /// Win32 错误码。
    System(Int),
}

[cfg(windows)]
fn aclStatus(status: Int): Result<Unit, WindowsAclError> {
    match status {
        0 => Ok({}),
        -1 => Err(WindowsAclError.Invalid),
        -2 => Err(WindowsAclError.Unsupported),
        _ => Err(WindowsAclError.System(status)),
    }
}

/// DACL 中的访问控制条目类型。
[cfg(windows)]
pub enum WindowsAceKind {
    /// 基本允许条目。
    Allow,
    /// 基本拒绝条目。
    Deny,
    /// 其他 `ACE_HEADER.AceType` 值，例如对象或回调条目。
    Other(UInt8),
}

/// 一个 Windows ACE，保留顺序之外的所有原生条目数据。
[cfg(windows)]
pub class WindowsAce {
    /// 含 `ACE_HEADER` 的完整原生条目，可用于存储或重新导入。
    pub val nativeBytes: Bytes

    init(nativeBytes: Bytes) { this.nativeBytes = nativeBytes }

    /// 从包含 `ACE_HEADER` 的单个条目构造 ACE。
    pub static fn fromNative(bytes: Bytes): Result<WindowsAce, WindowsAclError> {
        aclStatus(lyraOsWindowsAceValidate(bytes))?
        Ok(WindowsAce(bytes))
    }

    /// 构造允许指定 SID 行使 `mask` 中权限的条目。`flags` 使用 Win32 `ACE_HEADER.AceFlags` 位。
    pub static fn allow(sid: String, mask: UInt32, flags: UInt8 = 0): Result<WindowsAce, WindowsAclError> {
        val entry = lyraOsWindowsAceBuild(sid, mask, flags, false)
        aclStatus(lyraOsWindowsAceStatus(entry))?
        Ok(WindowsAce(lyraOsWindowsAceBytes(entry)))
    }

    /// 构造拒绝指定 SID 行使 `mask` 中权限的条目。`flags` 使用 Win32 `ACE_HEADER.AceFlags` 位。
    pub static fn deny(sid: String, mask: UInt32, flags: UInt8 = 0): Result<WindowsAce, WindowsAclError> {
        val entry = lyraOsWindowsAceBuild(sid, mask, flags, true)
        aclStatus(lyraOsWindowsAceStatus(entry))?
        Ok(WindowsAce(lyraOsWindowsAceBytes(entry)))
    }

    /// 条目的 Win32 类型。
    pub val kind: WindowsAceKind get() {
        match nativeBytes[0] { 0 => WindowsAceKind.Allow, 1 => WindowsAceKind.Deny, value => WindowsAceKind.Other(value) }
    }

    /// 条目的 Win32 `ACE_HEADER.AceFlags` 位，包含继承状态。
    pub val flags: UInt8 get() { nativeBytes[1] }

    /// 基本允许或拒绝条目的 Win32 `ACCESS_MASK`。
    pub fn accessMask(): UInt32? {
        match kind { Other(_) => None, _ => Some(lyraOsWindowsAceMask(nativeBytes)) }
    }

    /// 基本允许或拒绝条目的规范化 SID。其他类型可通过 `nativeBytes` 访问。
    pub fn trustee(): Result<String?, WindowsAclError> {
        if let WindowsAceKind.Other(_) = kind { return Ok(None) }
        val result = lyraOsWindowsAceTrustee(nativeBytes)
        aclStatus(lyraOsWindowsAceStatus(result))?
        Ok(Some(lyraOsWindowsAceText(result)))
    }
}

/// 实际存在的 Windows ACL。空条目列表不会授予任何访问权限。
[cfg(windows)]
pub struct WindowsAcl(
    /// 原生 ACL 修订号。基本 ACE 使用 `2`，对象 ACE 使用 `4`。
    pub val revision: Int,
    /// 原生访问检查顺序中的条目。
    pub val entries: FrozenList<WindowsAce>,
) {}

/// Windows 安全描述符的自主访问控制列表（DACL）。
[cfg(windows)]
pub enum WindowsDacl {
    /// 描述符省略 DACL。此状态可由查询返回。
    Absent,
    /// 存在空指针 DACL，允许所有自主访问。
    Null,
    /// 按条目顺序执行访问控制。
    Entries(WindowsAcl),
}

/// Windows 文件或目录 DACL 的快照。
[cfg(windows)]
pub struct WindowsDaclSnapshot(
    /// 描述符中取样的 DACL。
    pub val dacl: WindowsDacl,
    /// Windows 是否禁止此对象从父目录继承 ACE。
    pub val inheritanceProtected: Bool,
) {}

/// 写入 Windows DACL 时采用的继承策略。
[cfg(windows)]
pub enum WindowsAclInheritance {
    /// 保留现有的继承保护状态。
    Keep,
    /// 阻止从父目录继承 ACE。
    Protect,
    /// 启用从父目录继承 ACE。
    Inherit,
}

/// 查询 Windows 文件或目录的 DACL 和继承保护位。符号链接按宿主规则解析到目标。
[cfg(windows)]
pub async fn readWindowsDacl(path: String): Result<WindowsDaclSnapshot, WindowsAclError> {
    val result = await blocking { lyraOsWindowsReadDacl(path) }
    aclStatus(lyraOsWindowsDaclStatus(result))?
    val dacl = match lyraOsWindowsDaclKind(result) {
        0 => WindowsDacl.Absent,
        1 => WindowsDacl.Null,
        _ => {
            val entries: List<WindowsAce> = []
            for index in 0..<lyraOsWindowsDaclCount(result) { entries.add(WindowsAce(lyraOsWindowsDaclEntry(result, index))) }
            WindowsDacl.Entries(WindowsAcl(lyraOsWindowsDaclRevision(result), FrozenList(entries)))
        },
    }
    Ok(WindowsDaclSnapshot(dacl, lyraOsWindowsDaclProtected(result)))
}

/// 写入 Windows 文件或目录的 DACL。Windows 负责处理和传播可继承的 ACE。
/// `WindowsDacl.Absent` 无法通过文件 DACL 接口写入，返回 `Unsupported`。
[cfg(windows)]
pub async fn applyWindowsDacl(path: String, dacl: WindowsDacl,
    inheritance: WindowsAclInheritance = WindowsAclInheritance.Keep): Result<Unit, WindowsAclError> {
    val policy = match inheritance { Keep => 0, Protect => 1, Inherit => 2 }
    match dacl {
        WindowsDacl.Absent => Err(WindowsAclError.Unsupported),
        WindowsDacl.Null => aclStatus(await blocking { lyraOsWindowsApplyDacl(path, lyraOsWindowsAclEntries(0), 0, 0, policy) }),
        WindowsDacl.Entries(acl) => {
            val entries = lyraOsWindowsAclEntries(acl.entries.size)
            for index in 0..<acl.entries.size { lyraOsWindowsAclEntryAt(entries, index, acl.entries[index].nativeBytes) }
            if acl.revision < 2 || acl.revision > 4 { return Err(WindowsAclError.Invalid) }
            aclStatus(await blocking { lyraOsWindowsApplyDacl(path, entries, acl.entries.size, acl.revision, policy) })
        },
    }
}
