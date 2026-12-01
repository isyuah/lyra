module;
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <llvm/Support/JSON.h>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <userenv.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/landlock.h>
#include <linux/seccomp.h>
#include <netinet/in.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

export module lyra.generator_process;
import lyra.platform;
import lyra.source;

export namespace lyra {
void runGenerator(const std::filesystem::path& executable, const std::filesystem::path& work,
    const std::vector<std::string>& arguments, bool network);
}

namespace lyra {
namespace fs = std::filesystem;
namespace {

[[noreturn]] void isolation(std::string detail) { throw Diagnostic{"LYGEN0004", "无法隔离生成工具：" + detail}; }
struct ToolResult { int code; std::string output{}; };
constexpr unsigned logSize = 16384;

#ifdef _WIN32

struct Handle {
    HANDLE value;
    explicit Handle(HANDLE value) : value(value) {}
    Handle(const Handle&) = delete;
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};

struct Profile {
    std::wstring name;
    PSID sid{};
    explicit Profile(const fs::path& stage) : name(L"Lyra.Generate." + stage.filename().native()) {
        auto status = CreateAppContainerProfile(name.c_str(), L"Lyra Generate", L"Lyra generation workspace", nullptr, 0, &sid);
        if (FAILED(status)) isolation("创建 AppContainer 时出错（" + std::to_string(static_cast<unsigned>(status)) + "）");
    }
    ~Profile() { FreeSid(sid); DeleteAppContainerProfile(name.c_str()); }
};

void writableSandbox(const fs::path& path, PSID sid) {
    auto name = path.native();
    PACL original{};
    PSECURITY_DESCRIPTOR descriptor{};
    auto status = GetNamedSecurityInfoW(name.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &original, nullptr, &descriptor);
    if (status != ERROR_SUCCESS) isolation("读取暂存目录权限（" + std::to_string(status) + "）");
    EXPLICIT_ACCESSW permission{};
    permission.grfAccessPermissions = GENERIC_ALL;
    permission.grfAccessMode = GRANT_ACCESS;
    permission.grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
    BuildTrusteeWithSidW(&permission.Trustee, sid);
    PACL granted{};
    status = SetEntriesInAclW(1, &permission, original, &granted);
    if (status == ERROR_SUCCESS) status = SetNamedSecurityInfoW(name.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, granted, nullptr);
    LocalFree(granted);
    LocalFree(descriptor);
    if (status != ERROR_SUCCESS) isolation("设置暂存目录权限（" + std::to_string(status) + "）");

    PSECURITY_DESCRIPTOR low{};
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"S:(ML;OICI;NW;;;LW)", SDDL_REVISION_1, &low, nullptr))
        isolation("创建暂存目录的完整性标签");
    PACL label{};
    BOOL present{}, defaulted{};
    if (GetSecurityDescriptorSacl(low, &present, &label, &defaulted) && present)
        status = SetNamedSecurityInfoW(name.data(), SE_FILE_OBJECT, LABEL_SECURITY_INFORMATION, nullptr, nullptr, nullptr, label);
    else status = GetLastError();
    LocalFree(low);
    if (status != ERROR_SUCCESS) isolation("设置暂存目录完整性（" + std::to_string(status) + "）");
}

void quoted(std::wstring& command, std::wstring_view argument) {
    if (!command.empty()) command += L' ';
    command += L'"';
    std::size_t slashes = 0;
    for (auto ch : argument) {
        if (ch == L'\\') { ++slashes; continue; }
        command.append(ch == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        command += ch;
        slashes = 0;
    }
    command.append(slashes * 2, L'\\');
    command += L'"';
}

struct Startup {
    STARTUPINFOEXW info{};
    std::vector<std::byte> attributes;
    Startup() {
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 2, 0, &size);
        attributes.resize(size);
        info.StartupInfo.cb = sizeof(info);
        info.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
        if (!InitializeProcThreadAttributeList(info.lpAttributeList, 2, 0, &size)) isolation("初始化 Windows 进程属性");
    }
    ~Startup() { DeleteProcThreadAttributeList(info.lpAttributeList); }
    void add(DWORD_PTR key, void* values, SIZE_T size) {
        if (!UpdateProcThreadAttribute(info.lpAttributeList, 0, key, values, size, nullptr, nullptr))
            isolation("设置 Windows 进程属性（" + std::to_string(GetLastError()) + "）");
    }
};

ToolResult execute(const fs::path& executable, const fs::path& work, const std::vector<std::string>& arguments, bool network) {
    Profile profile(work.parent_path());
    writableSandbox(work.parent_path(), profile.sid);
    alignas(DWORD) std::byte capability[SECURITY_MAX_SID_SIZE]{};
    DWORD size = sizeof(capability);
    SID_AND_ATTRIBUTES access{capability, SE_GROUP_ENABLED};
    if (network && !CreateWellKnownSid(WinCapabilityInternetClientSid, nullptr, capability, &size)) isolation("申请 Windows 网络能力");
    SECURITY_CAPABILITIES security{profile.sid, network ? &access : nullptr, network ? 1u : 0u, 0};
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    Handle input{CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr)};
    Handle output{CreateFileW((work.parent_path() / "tool.log").c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, &inherit, CREATE_NEW, 0, nullptr)};
    if (input.value == INVALID_HANDLE_VALUE || output.value == INVALID_HANDLE_VALUE) isolation("连接生成工具的输入和输出");
    HANDLE streams[]{input.value, output.value};
    Startup startup;
    startup.add(PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, &security, sizeof(security));
    startup.add(PROC_THREAD_ATTRIBUTE_HANDLE_LIST, streams, sizeof(streams));
    startup.info.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.info.StartupInfo.hStdInput = input.value;
    startup.info.StartupInfo.hStdOutput = startup.info.StartupInfo.hStdError = output.value;
    wchar_t system[MAX_PATH]{}, windowsDirectory[MAX_PATH]{};
    if (!GetSystemDirectoryW(system, MAX_PATH) || !GetWindowsDirectoryW(windowsDirectory, MAX_PATH)) isolation("定位 Windows 系统目录");
    std::wstring environment;
    auto variable = [&](std::wstring_view key, std::wstring_view value) {
        environment.append(key); environment += L'='; environment.append(value); environment += L'\0';
    };
    auto localAppData = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    if (!localAppData) isolation("定位 Windows AppContainer 配置目录");
    std::wstring profileParent(localAppData, L'\0');
    auto length = GetEnvironmentVariableW(L"LOCALAPPDATA", profileParent.data(), localAppData);
    if (!length || length >= localAppData) isolation("读取 Windows AppContainer 配置目录");
    profileParent.resize(length);
    // CreateProcess rewrites LOCALAPPDATA and temporary paths to the AppContainer profile.
    variable(L"LOCALAPPDATA", profileParent);
    variable(L"PATH", executable.parent_path().native() + L';' + system);
    variable(L"SystemRoot", windowsDirectory);
    variable(L"TEMP", (work.parent_path() / "tmp").native());
    variable(L"TMP", (work.parent_path() / "tmp").native());
    variable(L"USERPROFILE", work.native());
    environment += L'\0';
    std::wstring command;
    quoted(command, executable.native());
    for (const auto& argument : arguments) quoted(command, fromUtf8(argument).native());
    Handle job{CreateJobObjectW(nullptr, nullptr)};
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job.value || !SetInformationJobObject(job.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) isolation("创建 Windows 生成进程组");
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
        CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
        environment.data(), work.c_str(), &startup.info.StartupInfo, &process))
        isolation("启动 Windows 生成工具（" + std::to_string(GetLastError()) + "）");
    Handle child{process.hProcess}, thread{process.hThread};
    if (!AssignProcessToJobObject(job.value, child.value) || ResumeThread(thread.value) == static_cast<DWORD>(-1)) {
        TerminateProcess(child.value, 1);
        isolation("将生成工具加入 Windows 进程组");
    }
    DWORD status{};
    if (WaitForSingleObject(child.value, INFINITE) != WAIT_OBJECT_0 || !GetExitCodeProcess(child.value, &status)) isolation("等待 Windows 生成工具");
    if (!TerminateJobObject(job.value, 1)) isolation("关闭生成工具的 Windows 进程组");
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION accounting{};
    do {
        if (!QueryInformationJobObject(job.value, JobObjectBasicAccountingInformation, &accounting, sizeof(accounting), nullptr))
            isolation("确认生成进程已退出");
        if (accounting.ActiveProcesses) Sleep(1);
    } while (accounting.ActiveProcesses);
    ToolResult result{static_cast<int>(status)};
    if (status && SetFilePointer(output.value, 0, nullptr, FILE_BEGIN) != INVALID_SET_FILE_POINTER) {
        char buffer[logSize];
        DWORD count = 0;
        if (ReadFile(output.value, buffer, sizeof(buffer), &count, nullptr)) result.output.assign(buffer, count);
    }
    return result;
}

#else

constexpr std::uint64_t readRules = LANDLOCK_ACCESS_FS_EXECUTE | LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR;

bool allowPath(int policy, const fs::path& path, std::uint64_t rights, bool optional = false) {
    int fd = open(path.c_str(), O_PATH | O_CLOEXEC);
    if (fd < 0) return optional && errno == ENOENT;
    landlock_path_beneath_attr rule{rights, fd};
    auto status = syscall(SYS_landlock_add_rule, policy, LANDLOCK_RULE_PATH_BENEATH, &rule, 0);
    close(fd);
    return status == 0;
}

bool filePolicy(const fs::path& stage, bool network) {
    auto abi = syscall(SYS_landlock_create_ruleset, nullptr, 0, LANDLOCK_CREATE_RULESET_VERSION);
    if (abi < 1) return false;
    // Each ABI extends the filesystem access mask, starting with the first 13 bits.
    auto bits = abi >= 5 ? 16 : abi >= 3 ? 15 : abi >= 2 ? 14 : 13;
    std::uint64_t rights = (std::uint64_t{1} << bits) - 1;
    // Passing only the filesystem field also works with kernels that predate network rules.
    int policy = syscall(SYS_landlock_create_ruleset, &rights, sizeof(rights), 0);
    if (policy < 0) return false;
    bool ok = allowPath(policy, stage, rights) &&
        allowPath(policy, "/dev/null", LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_WRITE_FILE) &&
        allowPath(policy, "/dev/urandom", LANDLOCK_ACCESS_FS_READ_FILE, true);
    for (auto path : {"/usr/bin", "/bin", "/usr/lib", "/usr/lib64", "/usr/local/lib", "/lib", "/lib64"})
        ok = ok && allowPath(policy, path, readRules, true);
    ok = ok && allowPath(policy, "/etc/ld.so.cache", LANDLOCK_ACCESS_FS_READ_FILE, true);
    if (network) {
        ok = ok && allowPath(policy, "/etc/ssl/certs", LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR, true);
        for (auto path : {"/etc/hosts", "/etc/resolv.conf", "/etc/nsswitch.conf"})
            ok = ok && allowPath(policy, path, LANDLOCK_ACCESS_FS_READ_FILE, true);
    }
    ok = ok && prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 && syscall(SYS_landlock_restrict_self, policy, 0) == 0;
    close(policy);
    return ok;
}

bool processPolicy(bool network) {
    auto architecture = arm64 ? AUDIT_ARCH_AARCH64 : AUDIT_ARCH_X86_64;
    constexpr auto deny = SECCOMP_RET_ERRNO | EPERM;
    std::vector<sock_filter> filter{
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, arch)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, architecture, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x40000000, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, deny),
    };
    for (auto call : {SYS_setpgid, SYS_setsid, SYS_setns, SYS_unshare, SYS_socketpair, SYS_ptrace,
        SYS_process_vm_readv, SYS_process_vm_writev, SYS_pidfd_getfd, SYS_pidfd_send_signal, SYS_kill,
        SYS_rt_sigqueueinfo, SYS_rt_tgsigqueueinfo, SYS_io_uring_setup, SYS_io_uring_enter, SYS_io_uring_register}) {
        filter.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, static_cast<unsigned>(call), 0, 1));
        filter.push_back(BPF_STMT(BPF_RET | BPF_K, deny));
    }
    if (network) {
        filter.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_socket, 0, 4));
        filter.push_back(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, args[0])));
        filter.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AF_INET, 2, 0));
        filter.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AF_INET6, 1, 0));
        filter.push_back(BPF_STMT(BPF_RET | BPF_K, deny));
    } else {
        filter.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_socket, 0, 1));
        filter.push_back(BPF_STMT(BPF_RET | BPF_K, deny));
    }
    filter.push_back(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));
    sock_fprog rules{static_cast<unsigned short>(filter.size()), filter.data()};
    return prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &rules) == 0;
}

struct Descriptor {
    int fd;
    ~Descriptor() { if (fd >= 0) close(fd); }
};

ToolResult execute(const fs::path& executable, const fs::path& work, const std::vector<std::string>& arguments, bool network) {
    auto location = pathText(executable);
    std::vector<char*> args{location.data()};
    for (const auto& argument : arguments) args.push_back(const_cast<char*>(argument.c_str()));
    args.push_back(nullptr);
    auto path = "PATH=" + pathText(executable.parent_path()) + ":/usr/bin:/bin";
    auto home = "HOME=" + pathText(work);
    auto temp = "TMPDIR=" + pathText(work.parent_path() / "tmp");
    char language[] = "LANG=C.UTF-8";
    char* environment[]{path.data(), home.data(), temp.data(), language, nullptr};
    auto log = work.parent_path() / "tool.log";
    Descriptor output{open(log.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600)};
    if (output.fd < 0) isolation("连接 Linux 生成工具的输出");
    int previousSubreaper = 0;
    if (prctl(PR_GET_CHILD_SUBREAPER, &previousSubreaper) || prctl(PR_SET_CHILD_SUBREAPER, 1)) isolation("加入 Linux 生成进程组");
    auto child = fork();
    if (child < 0) isolation("创建 Linux 生成进程");
    if (!child) {
        auto input = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (input < 0 || dup2(input, STDIN_FILENO) < 0 || dup2(output.fd, STDOUT_FILENO) < 0 || dup2(output.fd, STDERR_FILENO) < 0 ||
            chdir(work.c_str()) || setpgid(0, 0) || prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0)) _exit(125);
        if (syscall(SYS_close_range, 3u, ~0u, 0) < 0 || !filePolicy(work.parent_path(), network) || !processPolicy(network)) _exit(125);
        execve(executable.c_str(), args.data(), environment);
        _exit(126);
    }
    siginfo_t info{};
    int result;
    do { result = waitid(P_PID, child, &info, WEXITED | WNOWAIT); } while (result < 0 && errno == EINTR);
    kill(-child, SIGKILL);
    int status = 0;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    int reaped;
    do { reaped = waitpid(-child, nullptr, 0); } while (reaped > 0 || (reaped < 0 && errno == EINTR));
    prctl(PR_SET_CHILD_SUBREAPER, previousSubreaper);
    if (result || !WIFEXITED(status)) return {1};
    if (WEXITSTATUS(status) == 125) isolation("Linux Landlock 或 seccomp 不可用");
    if (WEXITSTATUS(status) == 126) isolation("无法启动声明的可执行文件");
    ToolResult tool{WEXITSTATUS(status)};
    if (tool.code) {
        char buffer[logSize];
        auto count = pread(output.fd, buffer, sizeof(buffer), 0);
        if (count > 0) tool.output.assign(buffer, count);
    }
    return tool;
}

#endif

}

void runGenerator(const fs::path& executable, const fs::path& work, const std::vector<std::string>& arguments, bool network) {
    auto result = execute(executable, work, arguments, network);
    if (result.code) {
        auto message = "生成工具退出状态 " + std::to_string(result.code);
        if (!result.output.empty()) message += '\n' + llvm::json::fixUTF8(result.output);
        throw Diagnostic{"LYGEN0005", std::move(message)};
    }
}

}
