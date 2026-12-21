#include "ipc.h"
#include <windows.h>

namespace gs {

static std::wstring UserName() {
    wchar_t user[256] = {0};
    DWORD n = sizeof(user) / sizeof(user[0]);
    GetUserNameW(user, &n);
    return std::wstring(user);
}

std::wstring PipeName() {
    static std::wstring name = [] {
        // 测试隔离：环境变量 GITSTATUS_PIPE_NAME 可覆盖管道名（测试进程设置后不会与
        // 正在运行的正式缓存进程冲突）；正式运行不设置该变量，行为不变。
        wchar_t buf[300] = {0};
        DWORD n = GetEnvironmentVariableW(L"GITSTATUS_PIPE_NAME", buf, 300);
        if (n > 0 && n < 300) return std::wstring(buf, n);
        return L"\\\\.\\pipe\\GitStatusCache_" + UserName();
    }();
    return name;
}

std::wstring InstanceMutexName() {
    static std::wstring m = L"Local\\GitStatusCache_" + UserName();
    return m;
}

}  // namespace gs
