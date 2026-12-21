#include "dir_watcher.h"
#include "../common/pathutil.h"
#include <windows.h>
#include <vector>

namespace gs {

DirWatcher::DirWatcher(std::wstring root, Callback cb)
    : root_(std::move(root)), cb_(std::move(cb)) {
    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    // 必须 FILE_FLAG_OVERLAPPED：ReadDirectoryChangesW 传入 OVERLAPPED 时，句柄若未以
    // 重叠方式打开会在调用点同步阻塞，stopEvent_ 无法唤醒它（RequestStop/join 挂死）。
    dirHandle_ = CreateFileW(root_.c_str(), FILE_LIST_DIRECTORY,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING,
                             FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
    if (dirHandle_ != INVALID_HANDLE_VALUE) {
        BY_HANDLE_FILE_INFORMATION info{};
        if (GetFileInformationByHandle(dirHandle_, &info)) {
            hasIdentity_ = true;
            volumeSerial_ = info.dwVolumeSerialNumber;
            fileIndexHigh_ = info.nFileIndexHigh;
            fileIndexLow_ = info.nFileIndexLow;
        }
    }
}

bool DirWatcher::rootMatches(const std::wstring& path) const {
    if (!hasIdentity_) return false;
    HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    bool ok = GetFileInformationByHandle(h, &info) != FALSE;
    CloseHandle(h);
    return ok && info.dwVolumeSerialNumber == volumeSerial_ &&
           info.nFileIndexHigh == fileIndexHigh_ && info.nFileIndexLow == fileIndexLow_;
}

DirWatcher::~DirWatcher() {
    RequestStop();
    if (thread_.joinable()) thread_.join();
    if (dirHandle_ != INVALID_HANDLE_VALUE) CloseHandle(dirHandle_);
    if (stopEvent_) CloseHandle(stopEvent_);
}

bool DirWatcher::Start() {
    if (dirHandle_ == INVALID_HANDLE_VALUE) return false;
    // 在起线程前置 alive_：避免上层刚 Start 就检查 alive() 时线程尚未运行的竞态；
    // 线程创建失败（资源耗尽）时复位并回报失败，不让异常逃逸
    alive_ = true;
    try {
        thread_ = std::thread(&DirWatcher::ThreadMain, this);
    } catch (...) {
        alive_ = false;
        return false;
    }
    return true;
}

void DirWatcher::RequestStop() {
    stop_ = true;
    // 取消在途的异步读并唤醒等待；线程会在等待处醒来退出。
    if (dirHandle_ != INVALID_HANDLE_VALUE) CancelIoEx(dirHandle_, nullptr);
    if (stopEvent_) SetEvent(stopEvent_);
}

void DirWatcher::ThreadMain() {
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE waiters[2] = { stopEvent_, ov.hEvent };
    std::vector<uint8_t> buf(64 * 1024);

    while (!stop_.load()) {
        ResetEvent(ov.hEvent);
        DWORD bytes = 0;
        BOOL ok = ReadDirectoryChangesW(
            dirHandle_, buf.data(), (DWORD)buf.size(), TRUE,
            FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
                FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_SIZE |
                FILE_NOTIFY_CHANGE_LAST_WRITE,
            &bytes, &ov, nullptr);
        if (!ok) {
            DWORD e = GetLastError();
            if (e == ERROR_NOTIFY_ENUM_DIR) { cb_(root_, {}, true); continue; }
            if (e != ERROR_IO_PENDING) break;  // 目录被删/句柄失效等
        }
        // 无论 ok 为 TRUE 还是 ERROR_IO_PENDING，统一等 hEvent 再取结果：实测重叠句柄的
        // ReadDirectoryChangesW 在 I/O 仍挂起时也可能返回 TRUE 且 bytes=0，不能把
        // ok==TRUE 当作已完成。
        {
            DWORD wr = WaitForMultipleObjects(2, waiters, FALSE, INFINITE);
            if (wr == WAIT_OBJECT_0) {
                // stop：取消在途读并等它落定，避免 OVERLAPPED/缓冲区在异步 I/O 仍引用时销毁
                CancelIoEx(dirHandle_, &ov);
                DWORD n = 0;
                GetOverlappedResult(dirHandle_, &ov, &n, TRUE);
                break;
            }
            if (wr != WAIT_OBJECT_0 + 1) break;
            DWORD transferred = 0;
            if (!GetOverlappedResult(dirHandle_, &ov, &transferred, FALSE)) {
                DWORD ge = GetLastError();
                if (ge == ERROR_OPERATION_ABORTED) break;  // 停止/取消
                // 缓冲区溢出也可能以 FALSE+ERROR_NOTIFY_ENUM_DIR 报告
                if (ge == ERROR_NOTIFY_ENUM_DIR) {
                    cb_(root_, {}, true);
                    continue;
                }
                Sleep(50);   // 其它瞬态错误：重新投递读请求
                continue;
            }
            // 缓冲区溢出：重叠句柄下实测 GetOverlappedResult 会返回 TRUE 且 transferred=0
            // （而非 FALSE+ERROR_NOTIFY_ENUM_DIR）→ 本批事件丢失，必须强制全量重扫兜底，
            // 且绝不能退出线程——退出会让该仓库的状态从此静默失效。
            if (transferred == 0) {
                cb_(root_, {}, true);
                continue;
            }
            bytes = transferred;
        }
        if (bytes == 0) continue;

        std::vector<std::wstring> pending;
        bool dotGit = false;
        const FILE_NOTIFY_INFORMATION* fni =
            reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(buf.data());
        for (;;) {
            std::wstring name(fni->FileName, fni->FileNameLength / sizeof(wchar_t));
            if (!name.empty()) {
                // 保留磁盘上的原始大小写：git 的 --literal-pathspecs 不折叠大小写，
                // 增量扫描若传小写路径，混合大小写文件名会匹配落空；仅比较时转小写。
                std::wstring rel = Backslash(name);
                pending.push_back(rel);
                std::wstring low = ToLowerW(rel);
                // index.lock 是 git 操作的瞬态锁文件（我们自己的扫描也会制造它），
                // 把它算作变更会造成"扫描→锁文件事件→再扫描"死循环。
                if ((low == L".git" || low.rfind(L".git\\", 0) == 0) &&
                    low != L".git\\index.lock") {
                    dotGit = true;
                }
            }
            if (fni->NextEntryOffset == 0) break;
            fni = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(
                reinterpret_cast<const uint8_t*>(fni) + fni->NextEntryOffset);
        }
        if (!pending.empty()) cb_(root_, pending, dotGit);
    }
    // 线程退出（正常停止或致命错误）：标记非存活，上层据此清理仓库条目
    alive_ = false;
    CloseHandle(ov.hEvent);
}

}  // namespace gs
