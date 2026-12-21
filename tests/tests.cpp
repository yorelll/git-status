// GitStatusTests.exe —— 自包含单元 + 集成测试（零第三方依赖，make test 运行）。
//
// 覆盖：
//   - pathutil 路径工具（大小写/斜杠/盘根/前缀判断/.git 探测）
//   - RepoState 聚合（脏/忽略/祖先忽略/子树替换/大小写）
//   - git 引擎扫描（真实临时仓库：修改/未跟踪/忽略/混合大小写/pathspec）
//   - CacheManager（受理+初始化、监视器增量、.gitignore 全量重扫、仅大小写重命名、
//     忽略目录事件、.git 删除 → 仓库移除、优雅 Shutdown）
//   - IpcServer + PipeQuery（注册/查询协议、畸形帧、并发查询、Stop/Start/生命周期）
//
// 测试使用独立临时目录与独立命名管道（环境变量 GITSTATUS_PIPE_NAME），不影响正在
// 运行的正式缓存进程与用户仓库。
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <atomic>
#include <cstdio>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "../src/cache/cache_manager.h"
#include "../src/cache/ipc_server.h"
#include "../src/common/ipc.h"
#include "../src/common/pathutil.h"
#include "../src/common/pipe_client.h"
#include "../src/common/status.h"
#include "../src/engine/git_status.h"
#include "../src/engine/repo_state.h"

using namespace gs;

static int g_checks = 0;
static int g_fails = 0;
static const wchar_t* g_currentTest = L"";

#define CHECK(cond)                                                              \
    do {                                                                         \
        ++g_checks;                                                              \
        if (!(cond)) {                                                           \
            ++g_fails;                                                           \
            wprintf(L"  [FAIL] %ls:%d: %hs\n", g_currentTest, __LINE__, #cond);  \
        }                                                                        \
    } while (0)

static const wchar_t* StatusName(StatusKind s) {
    switch (s) {
        case StatusKind::Clean: return L"Clean";
        case StatusKind::Modified: return L"Modified";
        case StatusKind::Ignored: return L"Ignored";
        case StatusKind::NotRepo: return L"NotRepo";
        default: return L"Unknown";
    }
}

#define CHECK_STATUS(got, want)                                                               \
    do {                                                                                      \
        ++g_checks;                                                                           \
        StatusKind _g = (got);                                                                \
        StatusKind _w = (want);                                                               \
        if (_g != _w) {                                                                       \
            ++g_fails;                                                                        \
            wprintf(L"  [FAIL] %ls:%d: status got %ls want %ls\n", g_currentTest, __LINE__, \
                    StatusName(_g), StatusName(_w));                                          \
        }                                                                                     \
    } while (0)

// ── 通用助手 ──────────────────────────────────────────
static std::wstring g_tmpBase;

static bool EnsureDir(const std::wstring& p) {
    if (CreateDirectoryW(p.c_str(), nullptr)) return true;
    return GetLastError() == ERROR_ALREADY_EXISTS;
}

static bool WriteText(const std::wstring& path, const std::string& text) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD n = 0;
    BOOL ok = WriteFile(h, text.data(), (DWORD)text.size(), &n, nullptr);
    CloseHandle(h);
    return ok && n == text.size();
}

static std::string ReadText(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return "";
    std::string s;
    char buf[4096];
    DWORD n = 0;
    while (ReadFile(h, buf, sizeof(buf), &n, nullptr) && n > 0) s.append(buf, n);
    CloseHandle(h);
    return s;
}

static void DeleteTree(const std::wstring& dir) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..") continue;
            std::wstring full = dir + L"\\" + name;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                DeleteTree(full);
            } else {
                SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(full.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    SetFileAttributesW(dir.c_str(), FILE_ATTRIBUTE_NORMAL);
    RemoveDirectoryW(dir.c_str());
}

static int RunGit(const std::wstring& cwd, const std::wstring& args) {
    std::wstring cmd = L"git -C \"" + cwd + L"\" " + args;
    STARTUPINFOW si{ sizeof(si) };
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    int rc = -1;
    if (CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                       nullptr, nullptr, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 30000);
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        rc = (int)code;
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    return rc;
}

static bool WaitFor(const std::function<bool()>& pred, DWORD timeoutMs = 8000) {
    DWORD start = GetTickCount();
    for (;;) {
        if (pred()) return true;
        if (GetTickCount() - start >= timeoutMs) return false;
        Sleep(50);
    }
}

static bool MakeRepo(const std::wstring& root) {
    if (!EnsureDir(root)) return false;
    if (RunGit(root, L"init -q") != 0) return false;
    RunGit(root, L"config user.email test@example.com");
    RunGit(root, L"config user.name test");
    RunGit(root, L"config core.autocrlf false");
    return true;
}

static bool CommitAll(const std::wstring& root) {
    if (RunGit(root, L"add -A") != 0) return false;
    return RunGit(root, L"commit -q -m init") == 0;
}

static std::wstring NormRel(const std::wstring& p) {
    std::wstring k = ToLowerW(Backslash(p));
    while (!k.empty() && k.back() == L'\\') k.pop_back();
    return k;
}

static const GitEntry* FindEntry(const std::vector<GitEntry>& v, const std::wstring& rel) {
    std::wstring k = NormRel(rel);
    for (auto& e : v)
        if (NormRel(e.relpath) == k) return &e;
    return nullptr;
}

// ── 1. pathutil ───────────────────────────────────────
static void TestPathUtil() {
    g_currentTest = L"pathutil";
    CHECK(Backslash(L"a/b\\c") == L"a\\b\\c");
    CHECK(ToLowerW(L"AbC") == L"abc");
    CHECK(TrimTrailingSlash(L"C:\\a\\") == L"C:\\a");
    CHECK(TrimTrailingSlash(L"C:\\") == L"C:\\");
    CHECK(TrimTrailingSlash(L"C:\\a\\\\") == L"C:\\a");
    CHECK(ParentDir(L"C:\\a\\b") == L"C:\\a");
    CHECK(ParentDir(L"C:\\a") == L"C:\\");
    CHECK(ParentDir(L"C:\\") == L"C:\\");
    CHECK(ParentDir(L"C:\\a\\b\\") == L"C:\\a");

    CHECK(IsPathPrefix(L"", L"anything"));
    CHECK(IsPathPrefix(L"c:\\repo", L"c:\\repo"));
    CHECK(IsPathPrefix(L"c:\\repo", L"c:\\repo\\sub"));
    CHECK(!IsPathPrefix(L"c:\\repo", L"c:\\repofoo"));
    CHECK(!IsPathPrefix(L"c:\\repo", L"c:\\rep"));
    CHECK(IsPathPrefix(L"d:\\", L"d:\\"));
    CHECK(IsPathPrefix(L"d:\\", L"d:\\x"));
    CHECK(IsPathPrefix(L"d:\\", L"d:\\x\\y"));
    CHECK(!IsPathPrefix(L"d:\\", L"e:\\x"));
    // 正斜杠边界也算分隔符
    CHECK(IsPathPrefix(L"c:\\repo", L"c:\\repo/sub"));

    std::wstring dir = g_tmpBase + L"\\pathutil";
    DeleteTree(dir);
    EnsureDir(dir);
    CHECK(!HasDotGit(dir));
    EnsureDir(dir + L"\\.git");
    CHECK(HasDotGit(dir));
    DeleteTree(dir);
    EnsureDir(dir);
    WriteText(dir + L"\\.git", "gitdir: somewhere");
    CHECK(HasDotGit(dir));  // .git 文件（worktree/子模块）也算仓库
    DeleteTree(dir);

    std::wstring abs = AbsPath(L".");
    CHECK(abs.size() >= 3 && abs[1] == L':');
}

// ── 2. RepoState ──────────────────────────────────────
static void TestRepoState() {
    g_currentTest = L"RepoState";
    RepoState st;
    std::vector<GitEntry> entries = {
        { L"src\\A.cpp", true, false },
        { L"src\\sub", false, false },
        { L"RootFile.txt", false, false },
        { L"target\\", false, true },
        { L"docs\\ignored.md", false, true },
    };
    st.Reset(entries);
    CHECK(st.DirtyCount() == 3);
    CHECK(st.IgnoredCount() == 2);
    CHECK_STATUS(st.StatusFor(L""), StatusKind::Modified);
    CHECK_STATUS(st.StatusFor(L"src"), StatusKind::Modified);
    CHECK_STATUS(st.StatusFor(L"src\\a.cpp"), StatusKind::Modified);  // 大小写不敏感
    CHECK_STATUS(st.StatusFor(L"SRC\\SUB"), StatusKind::Modified);
    CHECK_STATUS(st.StatusFor(L"other"), StatusKind::Clean);
    CHECK_STATUS(st.StatusFor(L"Target"), StatusKind::Ignored);          // 去尾斜杠 + 大小写
    CHECK_STATUS(st.StatusFor(L"target\\debug\\x.dll"), StatusKind::Ignored);  // 祖先被忽略
    CHECK_STATUS(st.StatusFor(L"docs\\ignored.md"), StatusKind::Ignored);
    CHECK_STATUS(st.StatusFor(L"docs"), StatusKind::Clean);  // 目录含忽略文件不等于被忽略

    // ReplaceSubtree：把 src 变干净
    st.ReplaceSubtree(L"src", {});
    CHECK_STATUS(st.StatusFor(L"src"), StatusKind::Clean);
    CHECK_STATUS(st.StatusFor(L"src\\a.cpp"), StatusKind::Clean);
    CHECK_STATUS(st.StatusFor(L""), StatusKind::Modified);  // RootFile 仍脏
    CHECK(st.DirtyCount() == 1);

    // pathspec 落在被忽略目录内部时，git 返回顶层忽略祖先（不是 pathspec 的孩子），
    // 不能被误删
    st.ReplaceSubtree(L"target\\debug", { { L"target\\", false, true } });
    CHECK_STATUS(st.StatusFor(L"target"), StatusKind::Ignored);
    CHECK_STATUS(st.StatusFor(L"target\\debug\\x.dll"), StatusKind::Ignored);

    // 子树内重新扫描：忽略项可被移除/新增
    st.ReplaceSubtree(L"target", {});
    CHECK_STATUS(st.StatusFor(L"target"), StatusKind::Clean);
    st.ReplaceSubtree(L"docs", { { L"docs\\ignored.md", false, true },
                                 { L"docs\\new.txt", true, false } });
    CHECK_STATUS(st.StatusFor(L"docs"), StatusKind::Modified);
    CHECK_STATUS(st.StatusFor(L"docs\\new.txt"), StatusKind::Modified);
    CHECK_STATUS(st.StatusFor(L"docs\\ignored.md"), StatusKind::Ignored);

    // 根子树替换 = 全量
    st.ReplaceSubtree(L"", { { L"only\\x", false, false } });
    CHECK(st.DirtyCount() == 1);
    CHECK(st.IgnoredCount() == 0);
    CHECK_STATUS(st.StatusFor(L"src"), StatusKind::Clean);
    CHECK_STATUS(st.StatusFor(L"only"), StatusKind::Modified);
}

// ── 3. git 引擎扫描 ───────────────────────────────────
static void TestGitEngine() {
    g_currentTest = L"GitEngine";
    std::wstring root = g_tmpBase + L"\\eng";
    DeleteTree(root);
    CHECK(MakeRepo(root));
    CHECK(WriteText(root + L"\\.gitignore", "*.log\nIgnoredDir/\nbuild/\n"));
    CHECK(WriteText(root + L"\\Tracked.txt", "a\n"));
    EnsureDir(root + L"\\Sub");
    CHECK(WriteText(root + L"\\Sub\\Keep.txt", "b\n"));
    CHECK(WriteText(root + L"\\Sub\\NewFile.txt", "c\n"));
    CHECK(CommitAll(root));

    // 干净快照 → 空
    {
        std::vector<GitEntry> e;
        std::wstring err;
        CHECK(GitStatusScan(root, {}, e, err));
        CHECK(e.empty());
    }

    // 制造各种状态
    CHECK(WriteText(root + L"\\Tracked.txt", "a\nmodified\n"));
    CHECK(WriteText(root + L"\\Untracked.txt", "u\n"));
    CHECK(WriteText(root + L"\\MixedCase.TXT", "m\n"));
    CHECK(WriteText(root + L"\\Sub\\NewFile.log", "l\n"));
    EnsureDir(root + L"\\IgnoredDir");
    CHECK(WriteText(root + L"\\IgnoredDir\\a.txt", "i\n"));
    EnsureDir(root + L"\\Sub\\IgnoredDir");
    CHECK(WriteText(root + L"\\Sub\\IgnoredDir\\b.txt", "i\n"));
    EnsureDir(root + L"\\build");
    EnsureDir(root + L"\\build\\out");
    CHECK(WriteText(root + L"\\build\\out\\bin.txt", "i\n"));

    std::vector<GitEntry> all;
    std::wstring err;
    CHECK(GitStatusScan(root, {}, all, err));

    const GitEntry* p = FindEntry(all, L"Tracked.txt");
    CHECK(p && !p->ignored && !p->untracked);
    p = FindEntry(all, L"Untracked.txt");
    CHECK(p && !p->ignored && p->untracked);
    p = FindEntry(all, L"Sub\\NewFile.log");
    CHECK(p && p->ignored);
    p = FindEntry(all, L"IgnoredDir");
    CHECK(p && p->ignored);
    p = FindEntry(all, L"Sub\\IgnoredDir");
    CHECK(p && p->ignored);
    p = FindEntry(all, L"build");
    CHECK(p && p->ignored);
    p = FindEntry(all, L"MixedCase.TXT");
    CHECK(p && p->untracked && !p->ignored);
    if (p) CHECK(p->relpath == L"MixedCase.TXT");  // 必须保留磁盘原始大小写
    CHECK(FindEntry(all, L"Sub\\Keep.txt") == nullptr);  // 已提交且未改动

    // pathspec 限定子树
    {
        std::vector<GitEntry> sub;
        CHECK(GitStatusScan(root, { L"Sub" }, sub, err));
        CHECK(FindEntry(sub, L"Sub\\NewFile.log") != nullptr);
        CHECK(FindEntry(sub, L"Sub\\IgnoredDir") != nullptr);
        CHECK(FindEntry(sub, L"Tracked.txt") == nullptr);
        CHECK(FindEntry(sub, L"Untracked.txt") == nullptr);
    }
    // pathspec 落在被忽略目录内 → 返回顶层忽略祖先
    {
        std::vector<GitEntry> in;
        CHECK(GitStatusScan(root, { L"IgnoredDir\\a.txt" }, in, err));
        const GitEntry* q = FindEntry(in, L"IgnoredDir");
        CHECK(q && q->ignored);
    }
    // --literal-pathspecs 区分大小写：错误大小写匹配不到，正确大小写匹配到
    {
        std::vector<GitEntry> wrong, right;
        CHECK(GitStatusScan(root, { L"mixedcase.txt" }, wrong, err));
        CHECK(wrong.empty());
        CHECK(GitStatusScan(root, { L"MixedCase.TXT" }, right, err));
        CHECK(FindEntry(right, L"MixedCase.TXT") != nullptr);
    }

    DeleteTree(root);
}

// ── 4. CacheManager（真实监视器）────────────────────────
static void TestCacheManager() {
    g_currentTest = L"CacheManager";
    std::wstring root = g_tmpBase + L"\\cm";
    DeleteTree(root);
    CHECK(MakeRepo(root));
    CHECK(WriteText(root + L"\\.gitignore", "*.log\nIgnoredDir/\n"));
    CHECK(WriteText(root + L"\\Tracked.txt", "a\n"));
    EnsureDir(root + L"\\Sub");
    CHECK(WriteText(root + L"\\Sub\\Keep.txt", "b\n"));
    CHECK(CommitAll(root));

    std::wstring notRepo = g_tmpBase + L"\\notrepo";
    DeleteTree(notRepo);
    EnsureDir(notRepo);

    {
        CacheManager mgr;
        uint64_t id = 0;
        CHECK(mgr.AcceptRepo(root, &id));
        CHECK(id != 0);
        CHECK_STATUS(mgr.Query(root), StatusKind::Unknown);  // 初始化前不误报干净
        uint64_t id2 = 0;
        CHECK(mgr.AcceptRepo(root, &id2));  // 幂等
        CHECK(id2 == id);
        CHECK(!mgr.AcceptRepo(notRepo, nullptr));  // 非仓库快速拒绝

        CHECK(mgr.InitializeRepo(root, id));
        CHECK_STATUS(mgr.Query(root), StatusKind::Clean);
        CHECK_STATUS(mgr.Query(root + L"\\Tracked.txt"), StatusKind::Clean);
        CHECK_STATUS(mgr.Query(root + L"\\Sub"), StatusKind::Clean);
        CHECK_STATUS(mgr.Query(L"C:\\GS_NoSuchRepo_XYZ\\foo"), StatusKind::NotRepo);
        CHECK(!mgr.InitializeRepo(root, id + 12345));  // 错误身份被拒绝

        // ① 新建混合大小写未跟踪文件 → Modified
        CHECK(WriteText(root + L"\\NewFile.TXT", "x\n"));
        CHECK(WaitFor([&] { return mgr.Query(root + L"\\NewFile.TXT") == StatusKind::Modified; }));
        CHECK_STATUS(mgr.Query(root), StatusKind::Modified);

        // ② 再次追加（事件路径与磁盘大小写不同也要保持 Modified，不能回落 Clean）
        CHECK(WriteText(root + L"\\NewFile.TXT", "x\ny\n"));
        Sleep(500);
        CHECK_STATUS(mgr.Query(root + L"\\NewFile.TXT"), StatusKind::Modified);

        // ③ 修改 .gitignore 忽略该文件 → 全量重扫后变 Ignored（.gitignore 自身被改 → 根仍 Modified）
        {
            std::string gi = ReadText(root + L"\\.gitignore");
            gi += "NewFile.TXT\n";
            CHECK(WriteText(root + L"\\.gitignore", gi));
        }
        CHECK(WaitFor([&] { return mgr.Query(root + L"\\NewFile.TXT") == StatusKind::Ignored; }));
        CHECK_STATUS(mgr.Query(root), StatusKind::Modified);

        // ④ 还原 .gitignore → 文件回到未跟踪 Modified
        CHECK(RunGit(root, L"checkout -- .gitignore") == 0);
        CHECK(WaitFor([&] { return mgr.Query(root + L"\\NewFile.TXT") == StatusKind::Modified; }));

        // ⑤ 删除未跟踪文件 → 根恢复 Clean
        DeleteFileW((root + L"\\NewFile.TXT").c_str());
        CHECK(WaitFor([&] { return mgr.Query(root) == StatusKind::Clean; }));

        // ⑥ 仅大小写重命名：case-a.tmp → CASE-A.TMP，仍是 Modified
        CHECK(WriteText(root + L"\\case-a.tmp", "1\n"));
        CHECK(WaitFor([&] { return mgr.Query(root + L"\\case-a.tmp") == StatusKind::Modified; }));
        CHECK(MoveFileExW((root + L"\\case-a.tmp").c_str(), (root + L"\\CASE-A.TMP").c_str(), 0));
        CHECK(WaitFor([&] { return mgr.Query(root + L"\\CASE-A.TMP") == StatusKind::Modified; }));
        Sleep(400);
        CHECK_STATUS(mgr.Query(root + L"\\CASE-A.TMP"), StatusKind::Modified);
        DeleteFileW((root + L"\\CASE-A.TMP").c_str());
        CHECK(WaitFor([&] { return mgr.Query(root) == StatusKind::Clean; }));

        // ⑦ 忽略目录的创建/内部变更/删除
        EnsureDir(root + L"\\IgnoredDir");
        CHECK(WriteText(root + L"\\IgnoredDir\\a.txt", "z\n"));
        CHECK(WaitFor([&] { return mgr.Query(root + L"\\IgnoredDir") == StatusKind::Ignored; }));
        CHECK_STATUS(mgr.Query(root + L"\\IgnoredDir\\a.txt"), StatusKind::Ignored);
        CHECK_STATUS(mgr.Query(root), StatusKind::Clean);  // 忽略内容不弄脏目录
        DeleteTree(root + L"\\IgnoredDir");
        CHECK(WaitFor([&] { return mgr.Query(root + L"\\IgnoredDir") == StatusKind::Clean; }));

        // ⑧ 子目录内的忽略文件（*.log）：文件 Ignored，所属目录仍 Clean
        CHECK(WriteText(root + L"\\Sub\\New.LOG", "l\n"));
        CHECK(WaitFor([&] { return mgr.Query(root + L"\\Sub\\New.LOG") == StatusKind::Ignored; }));
        CHECK_STATUS(mgr.Query(root + L"\\Sub"), StatusKind::Clean);
        DeleteFileW((root + L"\\Sub\\New.LOG").c_str());
        CHECK(WaitFor([&] { return mgr.Query(root + L"\\Sub\\New.LOG") == StatusKind::Clean; }));

        // ⑨ .git 被删 → 仓库移除 → NotRepo
        DeleteTree(root + L"\\.git");
        CHECK(WaitFor([&] { return mgr.Query(root) == StatusKind::NotRepo; }));

        DWORD t0 = GetTickCount();
        mgr.Shutdown();
        CHECK(GetTickCount() - t0 < 3000);
    }
    DeleteTree(notRepo);
    DeleteTree(root);
}

// ── 5. IPC 服务 + 客户端 ───────────────────────────────
static void TestIpc() {
    g_currentTest = L"Ipc";
    std::wstring root = g_tmpBase + L"\\ipc";
    DeleteTree(root);
    CHECK(MakeRepo(root));
    CHECK(WriteText(root + L"\\File.txt", "a\n"));
    CHECK(CommitAll(root));

    std::wstring notRepo = g_tmpBase + L"\\ipc_notrepo";
    DeleteTree(notRepo);
    EnsureDir(notRepo);

    CacheManager mgr;
    IpcServer srv(mgr);
    srv.Start();
    Sleep(100);

    StatusKind resp = StatusKind::Unknown;
    CHECK(PipeQuery(root, kIpcRegisterRepo, resp, false));
    CHECK((uint8_t)resp == 0);  // 已受理

    // 初始化是异步的：轮询直到返回确定状态
    StatusKind st = StatusKind::Unknown;
    CHECK(WaitFor([&] {
        if (!PipeQuery(root, kIpcQueryStatus, st, false)) return false;
        return st == StatusKind::Clean || st == StatusKind::Modified;
    }));
    CHECK_STATUS(st, StatusKind::Clean);

    // 仓库内文件 / 非仓库路径
    CHECK(PipeQuery(root + L"\\File.txt", kIpcQueryStatus, st, false));
    CHECK_STATUS(st, StatusKind::Clean);
    CHECK(PipeQuery(L"C:\\GS_NoSuchRepo_XYZ\\x", kIpcQueryStatus, st, false));
    CHECK_STATUS(st, StatusKind::NotRepo);

    // 非仓库注册 → 1
    CHECK(PipeQuery(notRepo, kIpcRegisterRepo, resp, false));
    CHECK((uint8_t)resp == 1);

    // 畸形帧：非法 type / 非法 pathLen → 服务端断开连接但继续存活
    auto sendRaw = [](const std::vector<uint8_t>& bytes) {
        HANDLE h = CreateFileW(PipeName().c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                               OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return;
        DWORD w = 0;
        WriteFile(h, bytes.data(), (DWORD)bytes.size(), &w, nullptr);
        CloseHandle(h);
    };
    {
        uint32_t badType[2] = { 99, 8 };
        sendRaw({ (uint8_t*)badType, (uint8_t*)badType + sizeof(badType) });
        Sleep(100);
        uint32_t badLen[2] = { kIpcQueryStatus, 1 };  // pathLen 不是 wchar 的整数倍
        sendRaw({ (uint8_t*)badLen, (uint8_t*)badLen + sizeof(badLen) });
        Sleep(100);
        CHECK(PipeQuery(root + L"\\File.txt", kIpcQueryStatus, st, false));
        CHECK_STATUS(st, StatusKind::Clean);
    }

    // 并发查询
    {
        std::atomic<int> bad{ 0 };
        std::vector<std::thread> ts;
        for (int i = 0; i < 8; ++i) {
            ts.emplace_back([&] {
                for (int k = 0; k < 10; ++k) {
                    StatusKind s2 = StatusKind::Unknown;
                    if (!PipeQuery(root + L"\\File.txt", kIpcQueryStatus, s2, false) ||
                        s2 != StatusKind::Clean) {
                        bad.fetch_add(1);
                    }
                }
            });
        }
        for (auto& t : ts) t.join();
        CHECK(bad.load() == 0);
    }

    // Stop：等待监听线程与在途处理线程退出
    DWORD t0 = GetTickCount();
    srv.Stop();
    CHECK(GetTickCount() - t0 < 3000);

    // Stop 后可重新 Start（stop_ 复位），并重新注册
    srv.Start();
    Sleep(100);
    CHECK(PipeQuery(root, kIpcRegisterRepo, resp, false));
    CHECK((uint8_t)resp == 0);
    CHECK(WaitFor([&] {
        if (!PipeQuery(root, kIpcQueryStatus, st, false)) return false;
        return st == StatusKind::Clean || st == StatusKind::Modified;
    }));
    CHECK_STATUS(st, StatusKind::Clean);
    srv.Stop();
    mgr.Shutdown();

    DeleteTree(notRepo);
    DeleteTree(root);
}

// ── 6. 仓库生命周期 / 失效回收（防僵尸条目与资源泄漏）──────
static void TestRepoLifecycle() {
    g_currentTest = L"RepoLifecycle";
    CacheManager mgr;

    // A. 整树删除（根目录连同 .git 一起删）：不再返回旧状态，条目被清理
    std::wstring r1 = g_tmpBase + L"\\life1";
    DeleteTree(r1);
    CHECK(MakeRepo(r1));
    CHECK(WriteText(r1 + L"\\a.txt", "a\n"));
    CHECK(CommitAll(r1));
    uint64_t id1 = 0;
    CHECK(mgr.AcceptRepo(r1, &id1) && mgr.InitializeRepo(r1, id1));
    CHECK_STATUS(mgr.Query(r1), StatusKind::Clean);
    DeleteTree(r1);
    CHECK(WaitFor([&] { return mgr.Query(r1) == StatusKind::NotRepo; }, 5000));
    CHECK(WaitFor([&] { return mgr.RepoCount() == 0; }, 8000));

    // B. 根目录改名/移动：旧路径失效并被清理；旧路径重建仓库必须获得新身份并正确扫描
    std::wstring r2 = g_tmpBase + L"\\life2";
    std::wstring r2m = g_tmpBase + L"\\life2_moved";
    DeleteTree(r2);
    DeleteTree(r2m);
    CHECK(MakeRepo(r2));
    CHECK(WriteText(r2 + L"\\a.txt", "a\n"));
    CHECK(CommitAll(r2));
    uint64_t id2 = 0;
    CHECK(mgr.AcceptRepo(r2, &id2) && mgr.InitializeRepo(r2, id2));
    CHECK_STATUS(mgr.Query(r2), StatusKind::Clean);
    CHECK(MoveFileExW(r2.c_str(), r2m.c_str(), 0));
    CHECK(WaitFor([&] { return mgr.Query(r2) == StatusKind::NotRepo; }, 5000));
    CHECK(WaitFor([&] { return mgr.RepoCount() == 0; }, 8000));

    CHECK(MakeRepo(r2));
    CHECK(WriteText(r2 + L"\\dirty.txt", "d\n"));
    uint64_t id3 = 0;
    CHECK(mgr.AcceptRepo(r2, &id3));
    CHECK(id3 != id2);  // 必须重建为新条目（旧僵尸条目不能复用）
    CHECK(mgr.InitializeRepo(r2, id3));
    CHECK_STATUS(mgr.Query(r2), StatusKind::Modified);
    CHECK_STATUS(mgr.Query(r2 + L"\\dirty.txt"), StatusKind::Modified);
    DeleteTree(r2);
    CHECK(WaitFor([&] { return mgr.Query(r2) == StatusKind::NotRepo; }, 5000));

    // C. 多仓库整树删除后，即使没有任何查询请求，维护线程也能回收失效条目与 graveyard
    std::vector<std::wstring> many;
    for (int i = 0; i < 3; ++i) {
        std::wstring rr = g_tmpBase + L"\\life_many_" + std::to_wstring(i);
        DeleteTree(rr);
        CHECK(MakeRepo(rr));
        CHECK(WriteText(rr + L"\\f.txt", "f\n"));
        CHECK(CommitAll(rr));
        uint64_t id = 0;
        CHECK(mgr.AcceptRepo(rr, &id) && mgr.InitializeRepo(rr, id));
        many.push_back(rr);
    }
    for (auto& rr : many) DeleteTree(rr);
    CHECK(WaitFor([&] { return mgr.RepoCount() == 0; }, 8000));

    // D. 改名后"立刻"在同路径重建仓库（中间没有 Query/巡检间隙）：旧 watcher 仍存活、
    //    新路径也有 .git，必须靠目录身份（卷序列号+文件索引）识别旧条目失效并重建
    std::wstring r3 = g_tmpBase + L"\\life3";
    std::wstring r3m = g_tmpBase + L"\\life3_moved";
    DeleteTree(r3);
    DeleteTree(r3m);
    CHECK(MakeRepo(r3));
    CHECK(WriteText(r3 + L"\\a.txt", "a\n"));
    CHECK(CommitAll(r3));
    uint64_t id4 = 0;
    CHECK(mgr.AcceptRepo(r3, &id4) && mgr.InitializeRepo(r3, id4));
    CHECK_STATUS(mgr.Query(r3), StatusKind::Clean);
    CHECK(MoveFileExW(r3.c_str(), r3m.c_str(), 0));
    CHECK(MakeRepo(r3));
    CHECK(WriteText(r3 + L"\\dirty.txt", "d\n"));
    uint64_t id5 = 0;
    CHECK(mgr.AcceptRepo(r3, &id5));
    CHECK(id5 != id4);  // 必须识别旧条目已脱离新目录并重建
    CHECK(mgr.InitializeRepo(r3, id5));
    CHECK_STATUS(mgr.Query(r3), StatusKind::Modified);
    CHECK_STATUS(mgr.Query(r3 + L"\\dirty.txt"), StatusKind::Modified);
    // 旧目录里的后续变更（旧 watcher 的残留事件）不得污染新仓库状态
    CHECK(WriteText(r3m + L"\\stale.tmp", "s\n"));
    Sleep(500);
    CHECK_STATUS(mgr.Query(r3), StatusKind::Modified);
    CHECK_STATUS(mgr.Query(r3 + L"\\dirty.txt"), StatusKind::Modified);
    DeleteTree(r3);
    CHECK(WaitFor([&] { return mgr.Query(r3) == StatusKind::NotRepo; }, 5000));
    DeleteTree(r3m);

    DWORD t0 = GetTickCount();
    mgr.Shutdown();
    CHECK(GetTickCount() - t0 < 3000);

    DeleteTree(r2m);
}

// ── main ─────────────────────────────────────────────
static void Run(const wchar_t* name, void (*fn)()) {
    g_currentTest = name;
    int before = g_fails;
    DWORD t0 = GetTickCount();
    fn();
    wprintf(L"[%ls] %ls (%lu ms)\n", g_fails == before ? L" OK " : L"FAIL", name,
            GetTickCount() - t0);
}

int wmain() {
    _setmode(_fileno(stdout), _O_U8TEXT);
    _setmode(_fileno(stderr), _O_U8TEXT);

    wchar_t tmp[MAX_PATH] = {0};
    GetTempPathW(MAX_PATH, tmp);
    g_tmpBase = std::wstring(tmp) + L"GitStatusTests_" + std::to_wstring(GetCurrentProcessId());
    DeleteTree(g_tmpBase);
    EnsureDir(g_tmpBase);

    // 独立管道名：绝不连到/干扰正在运行的正式缓存进程
    std::wstring pipeName = L"\\\\.\\pipe\\GitStatusTest_" + std::to_wstring(GetCurrentProcessId());
    _wputenv_s(L"GITSTATUS_PIPE_NAME", pipeName.c_str());
    SetSelfModule(GetModuleHandleW(nullptr));

    Run(L"pathutil", TestPathUtil);
    Run(L"RepoState", TestRepoState);
    Run(L"GitEngine", TestGitEngine);
    Run(L"CacheManager", TestCacheManager);
    Run(L"RepoLifecycle", TestRepoLifecycle);
    Run(L"Ipc", TestIpc);

    DeleteTree(g_tmpBase);

    wprintf(L"\n%ls: %d checks, %d failed\n", g_fails == 0 ? L"ALL PASS" : L"FAILURES",
            g_checks, g_fails);
    return g_fails == 0 ? 0 : 1;
}
