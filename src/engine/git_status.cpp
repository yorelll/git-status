#include "git_status.h"
#include "../common/pathutil.h"
#include <windows.h>
#include <atomic>
#include <cstdio>
#include <vector>

namespace gs {

// ── 命令行 ──────────────────────────────────────────────

static std::wstring QuoteArg(const std::wstring& s) {
    if (s.find_first_of(L" \t\"") == std::wstring::npos) return s;
    std::wstring r = L"\"";
    for (wchar_t c : s) {
        if (c == L'"') r += L"\\\"";
        else r += c;
    }
    r += L'"';
    return r;
}

static std::wstring BuildStatusCmd(const std::wstring& repoRoot,
                                   const std::vector<std::wstring>& pathspec,
                                   bool withIgnored) {
    // --no-optional-locks 至关重要：裸 git status 会创建/删除 .git/index.lock 并回写
    // .git/index，而这些文件事件又被 DirWatcher 捕获 → 触发再次全量重扫 → 自反馈死循环。
    std::wstring cmd = L"git --no-optional-locks --literal-pathspecs -c core.quotePath=true -C " +
                       QuoteArg(repoRoot) + L" status --porcelain -z --untracked-files=all";
    // --ignored=matching：只列"被某条规则匹配到"的顶层忽略项（忽略目录整体折叠为
    // 一条，不会展开 node_modules 里的海量文件），用于把忽略路径标成无图标。
    if (withIgnored) cmd += L" --ignored=matching";
    if (!pathspec.empty()) {
        cmd += L" --";
        for (auto& ps : pathspec) cmd += L" " + QuoteArg(ps);
    }
    return cmd;
}

// 运行 git 并捕获 stdout（轮询管道 + 双闸超时）。退出码非 0 → false。
static bool RunGit(const std::wstring& cmdLine, std::string& outBytes, std::wstring& errMsg) {
    HANDLE hRead = nullptr, hWrite = nullptr;
    SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) { errMsg = L"CreatePipe 失败"; return false; }
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

    // 显式下传 std 句柄时必须给有效 stdin：给 NUL，避免读取 stdin 的 git 子进程
    // （如 core.fsmonitor 钩子）拿到 NULL 句柄出错。
    HANDLE hNul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              &sa, OPEN_EXISTING, 0, nullptr);

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = (hNul != INVALID_HANDLE_VALUE) ? hNul : nullptr;
    si.StartupInfo.hStdOutput = hWrite;
    si.StartupInfo.hStdError = hWrite;

    // 只允许子进程继承这三个 std 句柄：bInheritHandles=TRUE 会继承进程内所有可继承
    // 句柄，多仓库并发扫描时 A 线程的 git 会继承到 B 线程的管道写端，B 的管道因此
    // 迟迟等不到 EOF，直到 A 的 git 退出（甚至超时误判失败）。
    HANDLE inheritList[2];
    DWORD inheritCount = 0;
    inheritList[inheritCount++] = hWrite;
    if (hNul != INVALID_HANDLE_VALUE) inheritList[inheritCount++] = hNul;
    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<unsigned char> attrBuf(attrSize ? attrSize : 1);
    LPPROC_THREAD_ATTRIBUTE_LIST attrList =
        reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    bool initOk = attrSize > 0 && InitializeProcThreadAttributeList(attrList, 1, 0, &attrSize);
    bool attrOk = initOk &&
                  UpdateProcThreadAttribute(attrList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                            inheritList, inheritCount * sizeof(HANDLE),
                                            nullptr, nullptr);
    if (initOk && !attrOk) DeleteProcThreadAttributeList(attrList);

    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmd(cmdLine.begin(), cmdLine.end());
    cmd.push_back(0);
    BOOL ok = FALSE;
    DWORD createErr = 0;
    if (attrOk) {
        si.lpAttributeList = attrList;
        ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                            CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr,
                            nullptr, &si.StartupInfo, &pi);
        if (!ok) createErr = GetLastError();
        DeleteProcThreadAttributeList(attrList);
    }
    CloseHandle(hWrite);
    if (hNul != INVALID_HANDLE_VALUE) CloseHandle(hNul);
    if (!ok) {
        CloseHandle(hRead);
        errMsg = attrOk ? (L"无法启动 git（错误码 " + std::to_wstring(createErr) + L"）")
                        : L"初始化进程属性列表失败";
        return false;
    }

    // CreatePipe 返回的是同步句柄（无 FILE_FLAG_OVERLAPPED）：对它传 OVERLAPPED 属 API
    // 未定义行为，且同步 ReadFile 会无限阻塞、使超时彻底失效。改为 PeekNamedPipe 轮询，
    // 双闸超时：
    //   - 空闲 30s：仅在已有输出后计时（首字节前不启用），读到数据即重置。porcelain 走
    //     stdio 全缓冲，大仓库可能整个扫描期零字节输出、结束才一次吐完——首字节前的
    //     计算阶段只受总超时约束，不能按"空闲"杀掉。
    //   - 总 90s：容纳 monorepo/-uall 的合法慢扫描（10~60s 常见），兼防病态无限占用。
    constexpr DWORD kIdleTimeoutMs = 30000;
    constexpr DWORD kTotalTimeoutMs = 90000;
    const DWORD startTick = GetTickCount();
    DWORD lastDataTick = startTick;
    bool sawData = false;
    std::string out;
    bool ioFail = false;
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(hRead, nullptr, 0, nullptr, &avail, nullptr)) {
            break;  // 写端已关（ERROR_BROKEN_PIPE）= git 正常结束；其它错误也按 EOF 处理
        }
        if (avail > 0) {
            char buf[8192];
            DWORD n = 0;
            if (!ReadFile(hRead, buf, sizeof(buf), &n, nullptr) || n == 0) break;
            out.append(buf, n);
            sawData = true;
            lastDataTick = GetTickCount();  // 有数据流动 → git 活着
            continue;
        }
        DWORD now = GetTickCount();  // 减法比较，回转安全
        bool idleExpired = sawData && (now - lastDataTick > kIdleTimeoutMs);
        if (idleExpired || now - startTick > kTotalTimeoutMs) {
            TerminateProcess(pi.hProcess, 1);  // 真挂死/病态 → 杀掉避免泄漏
            ioFail = true;
            break;
        }
        Sleep(20);  // 轮询间隔：响应性无差别，CPU 更省
    }
    CloseHandle(hRead);

    if (WaitForSingleObject(pi.hProcess, 5000) == WAIT_TIMEOUT) {
        // 极端情况：git 已关闭输出但进程未退出（忽略终止/挂起）→ 强杀后再等，
        // 避免留下脱离管理的孤儿 git 进程
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 2000);
    }
    DWORD exitCode = 0;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (ioFail || exitCode != 0) {
        errMsg = L"git 退出码 " + std::to_wstring(exitCode) + L"：" + Utf8ToWide(out);
        return false;
    }
    outBytes = std::move(out);
    return true;
}

// 探测 git 是否支持 status --ignored=matching（git >= 2.16），结果缓存。
// 只探测一次；扫描失败直接上报（保留旧状态），不再盲目重跑一次不带该选项的扫描——
// 那会让旧版 git 每次扫描都跑两遍 git，也会在瞬时失败时丢掉已有忽略状态。
// 探测本身失败或版本输出无法解析时不缓存、本次按"支持"处理：避免一次瞬时失败
// 把忽略功能在整个进程生命周期内永久关掉（普通扫描会带上选项，旧 git 则会正常报错）。
static bool GitSupportsIgnoredMatching() {
    static std::atomic<int> cached{ -1 };  // -1 未探测 / 0 不支持 / 1 支持
    int v = cached.load(std::memory_order_acquire);
    if (v >= 0) return v == 1;
    std::string out;
    std::wstring err;
    if (!RunGit(L"git --version", out, err)) return true;
    size_t p = out.find("version ");
    int maj = 0, min = 0;
    if (p == std::string::npos || sscanf(out.c_str() + p + 8, "%d.%d", &maj, &min) != 2)
        return true;
    bool support = (maj > 2) || (maj == 2 && min >= 16);
    cached.store(support ? 1 : 0, std::memory_order_release);
    return support;
}

// ── 解析 porcelain -z ──────────────────────────────────

// 还原 git 对非常规路径的 C 引用（\" \\ \ooo）
static std::string UnquotePath(const std::string& tok) {
    if (tok.empty() || tok[0] != '"') return tok;
    std::string r;
    size_t i = 1;
    while (i < tok.size() && tok[i] != '"') {
        if (tok[i] == '\\' && i + 1 < tok.size()) {
            char c = tok[i + 1];
            if (c == '"' || c == '\\') {
                r += c;
                i += 2;
            } else if (c >= '0' && c <= '7') {
                int v = 0, cnt = 0;
                size_t j = i + 1;
                while (j < tok.size() && cnt < 3 && tok[j] >= '0' && tok[j] <= '7') {
                    v = v * 8 + (tok[j] - '0');
                    j++;
                    cnt++;
                }
                r += (char)v;
                i = j;
            } else {
                r += tok[i];
                i++;
            }
        } else {
            r += tok[i];
            i++;
        }
    }
    return r;
}

static void ParsePorcelainZ(const std::string& data, std::vector<GitEntry>& out) {
    // 按 NUL 切分
    std::vector<std::string> toks;
    size_t i = 0;
    while (i < data.size()) {
        size_t nul = data.find('\0', i);
        if (nul == std::string::npos) {
            toks.push_back(data.substr(i));
            break;
        }
        toks.push_back(data.substr(i, nul - i));
        i = nul + 1;
    }
    for (size_t t = 0; t < toks.size(); ++t) {
        const std::string& tok = toks[t];
        if (tok.size() < 3 || tok[2] != ' ') continue;   // 形如 "XY <path>"
        char x = tok[0], y = tok[1];
        if (x == ' ' && y == ' ') continue;
        std::string bytes = UnquotePath(tok.substr(3));
        if (bytes.empty()) continue;
        GitEntry p;
        p.relpath = Backslash(Utf8ToWide(bytes));
        p.untracked = (x == '?' || y == '?');
        p.ignored = (x == '!' && y == '!');
        out.push_back(p);
        // 重命名/复制：-z 模式下源名后还跟着一条裸目标字段
        if ((x == 'R' || x == 'C') && t + 1 < toks.size()) {
            std::string dst = UnquotePath(toks[t + 1]);
            if (!dst.empty()) {
                GitEntry q;
                q.relpath = Backslash(Utf8ToWide(dst));
                q.untracked = false;
                q.ignored = false;
                out.push_back(q);
            }
            ++t;
        }
    }
}

bool GitStatusScan(const std::wstring& repoRoot,
                   const std::vector<std::wstring>& pathspec,
                   std::vector<GitEntry>& out,
                   std::wstring& errMsg) {
    std::string bytes;
    if (!RunGit(BuildStatusCmd(repoRoot, pathspec, GitSupportsIgnoredMatching()), bytes, errMsg))
        return false;
    ParsePorcelainZ(bytes, out);
    return true;
}

}  // namespace gs
