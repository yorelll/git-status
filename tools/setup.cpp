// setup.exe —— 单文件安装/卸载器
//   作为 setup.exe 运行：选目录 → 提权 → 释放负载 → 注册 → 写卸载项 → 启动
//   作为 uninstall.exe 运行：提权 → 停进程 → 注销 → 删文件 → 删卸载项 → 重启 explorer
// 负载（DLL + cache.exe）以 RCDATA 资源内嵌，故 setup.exe 是单文件分发包。
#include <windows.h>
#include <tlhelp32.h>
#include <shlobj.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <objbase.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "setup_ids.h"

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "shell32.lib")

// ── CLSID（与 src/shell/server.cpp 完全一致）────────
static const wchar_t* kCleanGuid = L"{0C310636-D401-43F1-9F07-FE578B72F5E9}";
static const wchar_t* kModGuid   = L"{F9B12B78-3178-47F7-9861-B6875E144EAE}";

// ── 通用助手 ───────────────────────────────────────
static void SetRegStr(HKEY root, const std::wstring& path, const wchar_t* name,
                      const std::wstring& value) {
    HKEY k = nullptr;
    if (RegCreateKeyExW(root, path.c_str(), 0, nullptr, 0, KEY_SET_VALUE,
                        nullptr, &k, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)value.c_str(),
                       (DWORD)((value.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(k);
    }
}
static void SetRegExpandStr(HKEY root, const std::wstring& path, const wchar_t* name,
                            const std::wstring& value) {
    HKEY k = nullptr;
    if (RegCreateKeyExW(root, path.c_str(), 0, nullptr, 0, KEY_SET_VALUE,
                        nullptr, &k, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(k, name, 0, REG_EXPAND_SZ, (const BYTE*)value.c_str(),
                       (DWORD)((value.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(k);
    }
}
static void DelRegTree(HKEY root, const std::wstring& path) {
    RegDeleteTreeW(root, path.c_str());
}

static bool IsAdmin() {
    BOOL admin = FALSE;
    SID_IDENTIFIER_AUTHORITY auth = SECURITY_NT_AUTHORITY;
    PSID sid = nullptr;
    if (AllocateAndInitializeSid(&auth, 2, SECURITY_BUILTIN_DOMAIN_RID,
                                  DOMAIN_ALIAS_RID_ADMINS, 0,0,0,0,0,0, &sid)) {
        CheckTokenMembership(nullptr, sid, &admin);
        FreeSid(sid);
    }
    return admin != FALSE;
}

// 自提权：原样带着命令行参数重新拉起自己，并把子进程退出码透传给调用方
static bool RelaunchAsAdmin(const std::wstring& exePath, const std::wstring& arg,
                            DWORD* childCode = nullptr) {
    SHELLEXECUTEINFOW sei{ sizeof(sei) };
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = exePath.c_str();
    std::wstring params = arg;
    sei.lpParameters = params.c_str();
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei)) return false;
    if (!sei.hProcess) return false;
    WaitForSingleObject(sei.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(sei.hProcess, &code);
    CloseHandle(sei.hProcess);
    if (childCode) *childCode = code;
    return code == 0;
}

static bool ExtractResource(int resId, const std::wstring& outPath) {
    HRSRC h = FindResourceW(nullptr, MAKEINTRESOURCEW(resId), RT_RCDATA);
    if (!h) return false;
    HGLOBAL g = LoadResource(nullptr, h);
    if (!g) return false;
    DWORD size = SizeofResource(nullptr, h);
    void* data = LockResource(g);
    if (!data || !size) return false;
    HANDLE f = CreateFileW(outPath.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    BOOL ok = WriteFile(f, data, size, &written, nullptr);
    CloseHandle(f);
    return ok && written == size;
}

// 目标文件被占用类错误（旧 DLL 被 Explorer 加载 / 旧文件句柄未释放）
static void StopExplorer();  // 定义在下方
static bool IsSharingError(DWORD e) {
    return e == ERROR_SHARING_VIOLATION || e == ERROR_USER_MAPPED_FILE ||
           e == ERROR_ACCESS_DENIED || e == ERROR_LOCK_VIOLATION;
}

// 清除只读属性（不存在/失败静默）：只读目标会让 MoveFileEx 报 ACCESS_DENIED
static void ClearReadOnly(const std::wstring& path) {
    DWORD att = GetFileAttributesW(path.c_str());
    if (att != INVALID_FILE_ATTRIBUTES && (att & FILE_ATTRIBUTE_READONLY))
        SetFileAttributesW(path.c_str(), att & ~FILE_ATTRIBUTE_READONLY);
}

// 移动/替换文件（每轮重试都先清只读属性）。allowStopExplorer=true 时，占用类错误
// 每 tries 次后停一次 Explorer 再继续（最多 rounds 轮）——只在确实遇到占用时才停，
// 磁盘满等无关错误直接失败，不重启 Explorer。
static bool MoveWithRetry(const std::wstring& src, const std::wstring& dst, DWORD flags,
                          bool allowStopExplorer, bool& explorerStopped,
                          int rounds, int tries) {
    int totalRounds = allowStopExplorer ? rounds : 1;
    for (int round = 0; round < totalRounds; ++round) {
        for (int i = 0; i < tries; ++i) {
            ClearReadOnly(dst);
            if (MoveFileExW(src.c_str(), dst.c_str(), flags)) return true;
            DWORD e = GetLastError();
            if (!IsSharingError(e)) return false;
            Sleep(200);
        }
        if (allowStopExplorer) {
            StopExplorer();
            explorerStopped = true;
        }
    }
    return false;
}

// 替换 DLL + cache，失败可回滚：
//   ① 旧 DLL 改名备份（加载中的镜像通常允许同卷改名；不允许则停 Explorer 再试）
//   ② 新 DLL 就位
//   ③ 替换 cache；失败则撤下新 DLL 并放回旧 DLL
// 全部成功后删除备份。*failStep: 1=释放 DLL 失败，2=释放缓存进程失败。
static bool InstallPayloads(const std::wstring& tmpDll, const std::wstring& tmpCache,
                            const std::wstring& dllPath, const std::wstring& cachePath,
                            bool& explorerStopped, int* failStep) {
    std::wstring bakDll = dllPath + L".bak." + std::to_wstring(GetCurrentProcessId());
    DeleteFileW(bakDll.c_str());  // 清掉上次崩溃可能遗留的备份
    bool hadOld = GetFileAttributesW(dllPath.c_str()) != INVALID_FILE_ATTRIBUTES;
    if (hadOld) {
        if (!MoveWithRetry(dllPath, bakDll, 0, true, explorerStopped, 3, 10)) {
            if (failStep) *failStep = 1;
            return false;
        }
    }
    if (!MoveWithRetry(tmpDll, dllPath, MOVEFILE_COPY_ALLOWED, false, explorerStopped, 1, 10)) {
        if (hadOld) MoveFileExW(bakDll.c_str(), dllPath.c_str(), 0);
        if (failStep) *failStep = 1;
        return false;
    }
    bool dummy = false;
    if (!MoveWithRetry(tmpCache, cachePath, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED,
                       false, dummy, 1, 10)) {
        // 回滚 DLL
        MoveFileExW(dllPath.c_str(), tmpDll.c_str(), MOVEFILE_REPLACE_EXISTING);
        if (hadOld) MoveFileExW(bakDll.c_str(), dllPath.c_str(), 0);
        if (failStep) *failStep = 2;
        return false;
    }
    DeleteFileW(bakDll.c_str());
    return true;
}

// 终止同名进程并等待其退出（释放文件句柄与单实例互斥体）
static void StopProcess(const wchar_t* exeName) {
    PROCESSENTRY32W pe{ sizeof(pe) };
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exeName) == 0) {
                HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID);
                if (h) {
                    TerminateProcess(h, 0);
                    WaitForSingleObject(h, 2000);
                    CloseHandle(h);
                }
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
}

// 停止并等待 explorer 退出（释放 DLL 句柄）
static void StopExplorer() {
    StopProcess(L"explorer.exe");
    // 等最多 3 秒让 explorer 退出，期间清图标缓存
    for (int i = 0; i < 30; ++i) {
        if (!FindWindowW(L"Shell_TrayWnd", nullptr)) break;
        Sleep(100);
    }
    wchar_t path[MAX_PATH] = {0};
    if (GetTempPathW(MAX_PATH, path)) {
        std::wstring cache = std::wstring(path) + L"iconcache_*";
        WIN32_FIND_DATAW fd{};
        HANDLE f = FindFirstFileW(cache.c_str(), &fd);
        if (f != INVALID_HANDLE_VALUE) {
            do { DeleteFileW((std::wstring(path) + fd.cFileName).c_str()); } while (FindNextFileW(f, &fd));
            FindClose(f);
        }
    }
}

// 卸载程序不能删正在运行的自己 → 用 cmd 排一个延迟：等自身退出后只删除本工具的
// 已知文件，目录仅在为空时用 rd（不带 /s）移除——绝不递归删除用户选的目录。
// 用 ping 做延迟（timeout 无 stdin 时不可靠）；del 失败时循环重试，直到自身退出。
static void ScheduleSelfDelete(const std::wstring& exePath) {
    std::wstring dir = exePath;
    size_t p = dir.find_last_of(L"\\/");
    if (p != std::wstring::npos) dir.resize(p);
    std::wstring cmd = L"/c ping 127.0.0.1 -n 2 >nul & (for /l %i in (1,1,60) do @if exist \"" +
                       exePath + L"\" (del /f /q \"" + exePath +
                       L"\" >nul 2>&1 & ping 127.0.0.1 -n 2 >nul)) & del /f /q \"" +
                       dir + L"\\GitStatusOverlay.dll\" \"" + dir +
                       L"\\GitStatusCache.exe\" >nul 2>&1 & rd \"" + dir + L"\" 2>nul";
    STARTUPINFOW si{ sizeof(si) };
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    CreateProcessW(L"C:\\Windows\\System32\\cmd.exe", buf.data(), nullptr, nullptr,
                   FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    if (pi.hProcess) CloseHandle(pi.hProcess);
    if (pi.hThread) CloseHandle(pi.hThread);
}

// ── 注册 / 注销（HKLM + HKCU 双根，与 DllRegisterServer 等价）──────
static void RegisterOverlay(const std::wstring& dllPath) {
    for (HKEY root : { HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE }) {
        SetRegStr(root, L"Software\\Classes\\CLSID\\" + std::wstring(kCleanGuid), nullptr, L"GitStatus Clean");
        SetRegStr(root, L"Software\\Classes\\CLSID\\" + std::wstring(kCleanGuid) + L"\\InprocServer32", nullptr, dllPath);
        SetRegStr(root, L"Software\\Classes\\CLSID\\" + std::wstring(kCleanGuid) + L"\\InprocServer32", L"ThreadingModel", L"Apartment");
        SetRegStr(root, L"Software\\Classes\\CLSID\\" + std::wstring(kModGuid), nullptr, L"GitStatus Modified");
        SetRegStr(root, L"Software\\Classes\\CLSID\\" + std::wstring(kModGuid) + L"\\InprocServer32", nullptr, dllPath);
        SetRegStr(root, L"Software\\Classes\\CLSID\\" + std::wstring(kModGuid) + L"\\InprocServer32", L"ThreadingModel", L"Apartment");
        // 前导空格让覆盖标识按字母序排最前 → 更高优先级
        SetRegStr(root, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\ShellIconOverlayIdentifiers\\  GitStatusClean", nullptr, kCleanGuid);
        SetRegStr(root, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\ShellIconOverlayIdentifiers\\  GitStatusMod", nullptr, kModGuid);
    }
}

static void UnregisterOverlay() {
    for (HKEY root : { HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE }) {
        DelRegTree(root, L"Software\\Classes\\CLSID\\" + std::wstring(kCleanGuid));
        DelRegTree(root, L"Software\\Classes\\CLSID\\" + std::wstring(kModGuid));
        DelRegTree(root, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\ShellIconOverlayIdentifiers\\  GitStatusClean");
        DelRegTree(root, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\ShellIconOverlayIdentifiers\\  GitStatusMod");
    }
}

// ── 浏览选目录 ─────────────────────────────────────
static std::wstring BrowseFolder(HWND owner) {
    std::wstring result;
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&dlg)))) return result;
    dlg->SetOptions(FOS_PICKFOLDERS);
    // 默认建议 Program Files\GitStatus，而不是 Program Files 本身（避免用户直接装进系统目录）
    std::wstring suggested;
    bool suggestedCreated = false;
    PWSTR defPath = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &defPath)) && defPath) {
        suggested = std::wstring(defPath) + L"\\GitStatus";
        suggestedCreated = CreateDirectoryW(suggested.c_str(), nullptr) != FALSE;
        IShellItem* def = nullptr;
        if (FAILED(SHCreateItemFromParsingName(suggested.c_str(), nullptr, IID_PPV_ARGS(&def)))) {
            SHCreateItemFromParsingName(defPath, nullptr, IID_PPV_ARGS(&def));  // 退化：Program Files
        }
        if (def) {
            dlg->SetFolder(def);
            dlg->SetDefaultFolder(def);
            def->Release();
        }
        CoTaskMemFree(defPath);
    }
    if (SUCCEEDED(dlg->Show(owner))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                result = path;
                CoTaskMemFree(path);
            }
            item->Release();
        }
    } else if (suggestedCreated) {
        RemoveDirectoryW(suggested.c_str());  // 用户取消：清掉预建的空目录（非空则失败，无害）
    }
    dlg->Release();
    return result;
}

// ── 安装流程 ───────────────────────────────────────
static int DoInstall(const std::wstring& exePath, std::wstring dir, bool silent) {
    if (dir.empty()) {
        // 1. 选目录
        dir = BrowseFolder(nullptr);
        if (dir.empty()) { MessageBoxW(nullptr, L"未选择安装目录，已取消。", APP_DISPLAY, MB_OK | MB_ICONINFORMATION); return 1; }
    }

    // 2. 确保目录存在
    CreateDirectoryW(dir.c_str(), nullptr);

    // 3. 先把负载释放到临时文件（校验内嵌资源可写/磁盘可用），全部成功后再替换到
    //    安装目录，避免出现"新 DLL 已就位但 cache/卸载程序失败"的半完成升级状态。
    //    覆盖安装/升级时旧缓存进程在跑（先停掉）；旧 DLL 被 Explorer 加载着，替换时
    //    遇到共享冲突才停 Explorer 重试（结束时拉起）。
    std::wstring dllPath = dir + L"\\GitStatusOverlay.dll";
    std::wstring cachePath = dir + L"\\GitStatusCache.exe";
    std::wstring uninstallPath = dir + L"\\uninstall.exe";
    StopProcess(L"GitStatusCache.exe");
    // 暂存文件放在目标同目录（同卷原子替换，且不受用户可写 TEMP 影响）
    std::wstring suffix = L".new." + std::to_wstring(GetCurrentProcessId());
    std::wstring tmpDll = dllPath + suffix;
    std::wstring tmpCache = cachePath + suffix;
    bool explorerStopped = false;
    auto cleanupTemp = [&]() {
        DeleteFileW(tmpDll.c_str());
        DeleteFileW(tmpCache.c_str());
    };
    auto failWith = [&](const wchar_t* msg) {
        cleanupTemp();
        if (!silent) MessageBoxW(nullptr, msg, APP_DISPLAY, MB_OK | MB_ICONERROR);
        if (explorerStopped) ShellExecuteW(nullptr, L"open", L"explorer.exe", nullptr, nullptr, SW_SHOWNORMAL);
    };
    if (!ExtractResource(PAYLOAD_DLL, tmpDll) || !ExtractResource(PAYLOAD_CACHE, tmpCache)) {
        failWith(L"释放负载失败。");
        return 2;
    }
    // 4. 复制自身为 uninstall.exe：放在替换 DLL/EXE 之前，它失败时还没有动现有安装
    if (!CopyFileW(exePath.c_str(), uninstallPath.c_str(), FALSE)) {
        failWith(L"创建卸载程序失败。");
        return 2;
    }
    int failStep = 0;
    if (!InstallPayloads(tmpDll, tmpCache, dllPath, cachePath, explorerStopped, &failStep)) {
        failWith(failStep == 2 ? L"释放缓存进程失败。" : L"释放 DLL 失败。");
        return 2;
    }
    cleanupTemp();

    // 5. 注册覆盖图标
    RegisterOverlay(dllPath);

    // 6. 开机自启缓存进程
    SetRegExpandStr(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", L"GitStatusCache", L"\"" + cachePath + L"\" -autorun");

    // 7. 写 HKLM 卸载项（控制面板"程序与功能"里可见）
    SetRegStr(HKEY_LOCAL_MACHINE, UNINSTALL_KEY, L"DisplayName", APP_DISPLAY);
    SetRegStr(HKEY_LOCAL_MACHINE, UNINSTALL_KEY, L"DisplayVersion", GS_VERSION);
    SetRegStr(HKEY_LOCAL_MACHINE, UNINSTALL_KEY, L"Publisher", L"GitStatus");
    SetRegStr(HKEY_LOCAL_MACHINE, UNINSTALL_KEY, L"DisplayIcon", dllPath);
    SetRegStr(HKEY_LOCAL_MACHINE, UNINSTALL_KEY, L"InstallLocation", dir);
    SetRegStr(HKEY_LOCAL_MACHINE, UNINSTALL_KEY, L"UninstallString", L"\"" + uninstallPath + L"\"");
    SetRegStr(HKEY_LOCAL_MACHINE, UNINSTALL_KEY, L"QuietUninstallString", L"\"" + uninstallPath + L"\" -silent");

    // 8. 启动缓存进程
    ShellExecuteW(nullptr, L"open", cachePath.c_str(), nullptr, nullptr, SW_HIDE);

    // 9. 刷新 explorer（覆盖图标需重载）
    if (explorerStopped) {
        // 升级时已停过 Explorer：立即拉起（新版 DLL 会被重新加载），无需再问
        ShellExecuteW(nullptr, L"open", L"explorer.exe", nullptr, nullptr, SW_SHOWNORMAL);
    } else if (!silent) {
        std::wstring msg = L"安装完成。\n\n安装目录：" + dir + L"\n\n点击确定重启资源管理器使覆盖图标生效（桌面会闪一下）。";
        if (MessageBoxW(nullptr, msg.c_str(), APP_DISPLAY, MB_OKCANCEL | MB_ICONINFORMATION) == IDOK) {
            StopExplorer();
            ShellExecuteW(nullptr, L"open", L"explorer.exe", nullptr, nullptr, SW_SHOWNORMAL);
        }
    }
    return 0;
}

// ── 卸载流程 ───────────────────────────────────────
static int DoUninstall(const std::wstring& exePath, bool silent) {
    // exePath 即 uninstall.exe，安装目录 = 其所在目录
    std::wstring dir = exePath;
    size_t p = dir.find_last_of(L"\\/");
    if (p != std::wstring::npos) dir.resize(p);
    std::wstring dllPath = dir + L"\\GitStatusOverlay.dll";
    std::wstring cachePath = dir + L"\\GitStatusCache.exe";

    // 1. 停缓存进程
    StopProcess(L"GitStatusCache.exe");

    // 2. 注销覆盖图标（显式 reg delete，不依赖 DLL 是否还在）
    UnregisterOverlay();

    // 3. 删开机自启
    {
        HKEY k = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER,
                          L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                          0, KEY_SET_VALUE, &k) == ERROR_SUCCESS) {
            RegDeleteValueW(k, L"GitStatusCache");
            RegCloseKey(k);
        }
    }

    // 4. 删卸载项
    DelRegTree(HKEY_LOCAL_MACHINE, UNINSTALL_KEY);

    // 5. 停 explorer 释放 DLL 句柄，再删文件
    StopExplorer();
    DeleteFileW(dllPath.c_str());
    DeleteFileW(cachePath.c_str());

    // 6. 重启 explorer
    ShellExecuteW(nullptr, L"open", L"explorer.exe", nullptr, nullptr, SW_SHOWNORMAL);

    if (!silent) {
        MessageBoxW(nullptr, L"卸载完成。", APP_DISPLAY, MB_OK | MB_ICONINFORMATION);
    }

    // 7. 最后再调度删除自身：必须在弹框之后，否则用户还没点确定时 uninstall.exe
    //    仍在运行，延迟删除会失败留下残余文件
    ScheduleSelfDelete(exePath);
    return 0;
}

// ── 入口 ───────────────────────────────────────────
// 拆分命令行（支持双引号包裹的含空格参数）
static std::vector<std::wstring> SplitArgs(const std::wstring& s) {
    std::vector<std::wstring> out;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == L' ' || s[i] == L'\t')) ++i;
        if (i >= s.size()) break;
        std::wstring tok;
        if (s[i] == L'"') {
            ++i;
            while (i < s.size() && s[i] != L'"') tok += s[i++];
            if (i < s.size()) ++i;
        } else {
            while (i < s.size() && s[i] != L' ' && s[i] != L'\t') tok += s[i++];
        }
        out.push_back(tok);
    }
    return out;
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR cmdLine, int show) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    wchar_t exePath[MAX_PATH * 2] = {0};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH * 2);
    std::wstring exe(exePath);
    std::wstring name = exe;
    size_t p = name.find_last_of(L"\\/");
    if (p != std::wstring::npos) name = name.substr(p + 1);

    std::wstring args(cmdLine ? cmdLine : L"");
    bool silent = false;
    bool uninstallFlag = false;
    std::wstring installDir;
    {
        std::vector<std::wstring> toks = SplitArgs(args);
        for (size_t i = 0; i < toks.size(); ++i) {
            if (_wcsicmp(toks[i].c_str(), L"-silent") == 0) silent = true;
            else if (_wcsicmp(toks[i].c_str(), L"-uninstall") == 0) uninstallFlag = true;
            else if (_wcsicmp(toks[i].c_str(), L"-installdir") == 0 && i + 1 < toks.size())
                installDir = toks[++i];
        }
    }

    // 按文件名判定：uninstall.exe → 卸载；否则 → 安装
    bool isUninstaller = (_wcsicmp(name.c_str(), L"uninstall.exe") == 0) || uninstallFlag;

    // 参数校验放在提权之前：静默安装必须显式给 -installdir，否则无人可操作目录选择框；
    // 无效参数直接返回 2，不弹 UAC，退出码也与是否已提权无关
    if (!isUninstaller && silent && installDir.empty()) {
        CoUninitialize();
        return 2;
    }

    // 必须管理员：原样保留整条命令行重新提权（-silent / -installdir 等不丢），
    // 并把子进程退出码原样返回
    if (!IsAdmin()) {
        DWORD childCode = 0;
        bool ok = RelaunchAsAdmin(exe, args, &childCode);
        CoUninitialize();
        return ok ? 0 : (childCode ? (int)childCode : 1);
    }

    int ret = isUninstaller ? DoUninstall(exe, silent)
                            : DoInstall(exe, installDir, silent);
    CoUninitialize();
    return ret;
}
