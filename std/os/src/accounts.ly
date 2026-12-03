extern fn lyraOsAccountByName(name: String, group: Bool): ManagedHandle;
extern fn lyraOsAccountById(number: UInt, name: String, sid: Bool, group: Bool): ManagedHandle;
extern fn lyraOsAccountCurrent(group: Bool): ManagedHandle;
extern fn lyraOsAccountStatus(account: ManagedHandle): Int;
[cfg(unix)] extern fn lyraOsAccountNumber(account: ManagedHandle): UInt;
extern fn lyraOsAccountName(account: ManagedHandle): String;
[cfg(windows)] extern fn lyraOsAccountSid(account: ManagedHandle): String;

/// 宿主用户标识。
pub enum UserId {
    /// Linux 数字 UID。
    Uid(UInt),
    /// Windows 安全标识符。查询结果使用规范化的 `S-1-…` 文本。
    Sid(String),
}

/// 宿主组标识。
pub enum GroupId {
    /// Linux 数字 GID。
    Gid(UInt),
    /// Windows 安全标识符。查询结果使用规范化的 `S-1-…` 文本。
    Sid(String),
}

/// 宿主账户服务返回的用户记录。
pub struct UserAccount(
    /// 用户的宿主标识。
    pub val id: UserId,
    /// 主机账户名。Windows 在宿主提供域名时返回 `DOMAIN\name`。
    pub val name: String,
) {}

/// 宿主账户服务返回的组记录。
pub struct GroupAccount(
    /// 组的宿主标识。
    pub val id: GroupId,
    /// 主机组名。Windows 在宿主提供域名时返回 `DOMAIN\name`。
    pub val name: String,
) {}

/// 查询宿主账户失败的原因。
pub enum AccountError {
    /// 名称为空、含 NUL，或标识格式不合法。
    Invalid,
    /// 标识类型不适用于当前平台。
    Unsupported,
    /// 账户名无法表示为 UTF-8。
    InvalidUtf8,
    /// 系统调用失败，载荷为原生错误码。
    System(Int),
}

fn accountFound(account: ManagedHandle): Result<Bool, AccountError> {
    match lyraOsAccountStatus(account) {
        0 => Ok(true),
        -1 => Err(AccountError.Invalid),
        -2 => Ok(false),
        -3 => Err(AccountError.Unsupported),
        -4 => Err(AccountError.InvalidUtf8),
        status => Err(AccountError.System(status)),
    }
}

fn accountUserId(account: ManagedHandle): UserId {
    #if(windows) { UserId.Sid(lyraOsAccountSid(account)) }
    else { UserId.Uid(lyraOsAccountNumber(account)) }
}

fn accountGroupId(account: ManagedHandle): GroupId {
    #if(windows) { GroupId.Sid(lyraOsAccountSid(account)) }
    else { GroupId.Gid(lyraOsAccountNumber(account)) }
}

fn userAccount(account: ManagedHandle): Result<UserAccount?, AccountError> {
    if accountFound(account)? { Ok(Some(UserAccount(accountUserId(account), lyraOsAccountName(account)))) }
    else { Ok(None) }
}

fn groupAccount(account: ManagedHandle): Result<GroupAccount?, AccountError> {
    if accountFound(account)? { Ok(Some(GroupAccount(accountGroupId(account), lyraOsAccountName(account)))) }
    else { Ok(None) }
}

/// 返回 Linux 的有效 UID 或 Windows 进程访问令牌的用户 SID。
pub fn currentUserId(): Result<UserId, AccountError> {
    val account = lyraOsAccountCurrent(false)
    val _ = accountFound(account)?
    Ok(accountUserId(account))
}

/// 返回 Linux 的有效 GID 或 Windows 进程访问令牌的主组 SID。
pub fn currentGroupId(): Result<GroupId, AccountError> {
    val account = lyraOsAccountCurrent(true)
    val _ = accountFound(account)?
    Ok(accountGroupId(account))
}

/// 通过宿主账户服务查找用户。缺少此账户时返回 `None`。
pub async fn findUserByName(name: String): Result<UserAccount?, AccountError> {
    userAccount(await blocking { lyraOsAccountByName(name, false) })
}

/// 按 UID 或 SID 查找用户。缺少此账户时返回 `None`。
pub async fn findUserById(id: UserId): Result<UserAccount?, AccountError> {
    userAccount(await blocking {
        match id {
            Uid(number) => lyraOsAccountById(number, "", false, false),
            UserId.Sid(sid) => lyraOsAccountById(0, sid, true, false),
        }
    })
}

/// 通过宿主账户服务查找组。缺少此账户时返回 `None`。
pub async fn findGroupByName(name: String): Result<GroupAccount?, AccountError> {
    groupAccount(await blocking { lyraOsAccountByName(name, true) })
}

/// 按 GID 或 SID 查找组。缺少此账户时返回 `None`。
pub async fn findGroupById(id: GroupId): Result<GroupAccount?, AccountError> {
    groupAccount(await blocking {
        match id {
            Gid(number) => lyraOsAccountById(number, "", false, true),
            GroupId.Sid(sid) => lyraOsAccountById(0, sid, true, true),
        }
    })
}
