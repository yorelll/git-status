#pragma once
#include <windows.h>
#include <atomic>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace gs {

// 对仓库根目录做递归监视（ReadDirectoryChangesW，bWatchSubtree）。
// 每仓库一个实例、一个线程。变更打包回调，避免高频骚扰。
class DirWatcher {
public:
    using Callback = std::function<void(const std::wstring& root,
                                        const std::vector<std::wstring>& relEvents,
                                        bool dotGitTouched)>;
    DirWatcher(std::wstring root, Callback cb);
    ~DirWatcher();

    // 起监视线程（构造时不启，避免注册前收到事件）。根目录打不开时返回 false。
    bool Start();
    void RequestStop();  // 线程会在下次等待返回时退出；不能从回调线程内 join
    // 监视线程是否仍在运行（线程启动后为 true，线程因致命错误退出后为 false）。
    // 根目录被删除/改名时线程可能静默退出或继续盯着已移走的目录，因此上层还需配合
    // 根目录存在性检查。
    bool alive() const { return alive_.load(std::memory_order_acquire); }
    // path 当前指向的目录是否仍是本监视器打开的那个目录对象（卷序列号 + 文件索引）。
    // 目录被改名/移走、或原路径换上另一个目录（重建/替换）时返回 false。
    bool rootMatches(const std::wstring& path) const;

private:
    void ThreadMain();

    std::wstring root_;
    Callback cb_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> alive_{false};
    std::thread thread_;
    HANDLE dirHandle_ = INVALID_HANDLE_VALUE;
    HANDLE stopEvent_ = nullptr;
    // 打开 dirHandle_ 时记录的目录身份（GetFileInformationByHandle）
    bool hasIdentity_ = false;
    DWORD volumeSerial_ = 0;
    DWORD fileIndexHigh_ = 0;
    DWORD fileIndexLow_ = 0;
};

}  // namespace gs
