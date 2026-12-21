#pragma once
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>
#include "../common/status.h"
#include "../engine/repo_state.h"
#include "dir_watcher.h"

namespace gs {

// 仓库状态表：注册仓库 → 初始快照 → 起监视；查询/更新走聚合状态。
// 维护线程每 2 秒巡检：移除根目录已删除/改名或监视线程已退出的仓库，并回收
// graveyard_ 里已停止的 watcher（释放句柄/线程资源），保证长期运行不累积残留。
class CacheManager {
public:
    CacheManager();
    ~CacheManager();

    void Shutdown();
    StatusKind Query(const std::wstring& absPath);  // 非 const：顺路排空 graveyard
    // 同步注册（受理 + 初始权威快照）；供 CLI/harness 使用。IPC 走 AcceptRepo +
    // InitializeRepo 两步：先快速回"已受理"，初始化扫描在响应发出后进行。
    bool RegisterRepo(const std::wstring& root);
    // 快速受理：插入仓库条目并启动监视器（不跑 git）。已存在时返回其 id；
    // 若旧条目已失效（根目录没了/监视器死了）则清理后重建。
    bool AcceptRepo(const std::wstring& root, uint64_t* idOut = nullptr);
    // 对已受理仓库执行初始权威快照。只有第一个调用者真正扫描，完成后 initialized=true；
    // 扫描失败则移除该仓库并返回 false。
    bool InitializeRepo(const std::wstring& root, uint64_t expectId);
    void OnRepoChanged(const std::wstring& root, const std::vector<std::wstring>& relEvents,
                       bool dotGitTouched, uint64_t expectId = 0);
    // 当前登记的仓库数（诊断/测试用）
    size_t RepoCount() const;

private:
    void DrainGraveyard(std::vector<std::unique_ptr<DirWatcher>>& out);
    // 按身份移除仓库（需在锁外调用）；id 不匹配说明该仓库已被移除/重建，不动它
    void RemoveRepo(const std::wstring& rootLower, uint64_t expectId);
    void MaintenanceLoop();
    void SweepDeadRepos();

    struct Repo {
        std::wstring root;                      // 小写反斜杠，无尾斜杠（盘根为 "d:\\"）
        uint64_t id = 0;                        // 唯一身份：同名仓库被删除后重建时旧扫描据此失效
        RepoState state;
        std::unique_ptr<DirWatcher> watcher;
        DWORD lastFullScanMs = 0;               // 上次全量重扫时刻（节流用，GetTickCount 回转安全）
        bool initialized = false;               // 初始权威快照已装入 state
        bool initRunning = false;               // 已有线程在执行初始快照
        bool pendingFull = false;               // 初始化期间收到过事件 → 装好快照后补全量扫描
        // 上次有效性校验（根目录存在 + watcher 存活）时刻；Query 热路径按 1s 节流（GetTickCount 回转安全）
        std::atomic<DWORD> lastCheckMs{ 0 };
        // 每个仓库一把扫描锁：串行化"扫描 + 应用"，保证先完成的旧扫描不会后应用覆盖新状态
        // （catchup 全量、watcher 增量/全量、多个并发事件之间）。只锁扫描，不锁 mtx_。
        std::shared_ptr<std::mutex> scanMtx = std::make_shared<std::mutex>();
    };
    Repo* FindRepo(const std::wstring& rootLower) const;
    // 仓库条目是否仍然健康：监视器存活 + 当前路径仍指向监视器当初打开的那个目录对象
    // （卷序列号 + 文件索引）+ .git 仍在。改名/替换后同路径重建仓库时，仅凭"路径存在
    // 且有 .git"无法发现旧条目已经脱离新目录，必须比对目录身份。
    bool RepoHealthy(const Repo& rp) const;
    void FullRescan(const std::wstring& rootLower, uint64_t expectId);    // 带节流
    bool FullRescanNow(const std::wstring& rootLower, uint64_t expectId); // 立即扫描并装入
    // 初始化期间有事件时的补扫（带重试；成功后清 pendingFull，失败保留 pendingFull 待重试）
    bool RunCatchup(const std::wstring& rootLower, uint64_t expectId);
    bool IncrementalUpdate(const std::wstring& rootLower, uint64_t expectId,
                           const std::vector<std::wstring>& pathspecs);
    static std::vector<std::wstring> TopMostEvents(const std::vector<std::wstring>& events);
    static std::wstring ResolveDiskCase(const std::wstring& repoRoot, const std::wstring& rel);

    std::atomic<uint64_t> nextRepoId_{1};
    mutable std::shared_mutex mtx_;
    std::map<std::wstring, std::unique_ptr<Repo>> repos_;
    // 已停止、待线程退出的监视器（不能在回调线程内 join，移到这里延迟析构）
    std::vector<std::unique_ptr<DirWatcher>> graveyard_;
    // 维护线程：每 2 秒巡检失效仓库并回收 graveyard（maintEvent_ 置位即退出）
    std::thread maint_;
    HANDLE maintEvent_ = nullptr;
};

}  // namespace gs
