#include "cache_manager.h"
#include "../common/pathutil.h"
#include "../engine/git_status.h"
#include <algorithm>
#include <iterator>
#include <mutex>

namespace gs {

CacheManager::CacheManager() {
    maintEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    maint_ = std::thread(&CacheManager::MaintenanceLoop, this);
}

CacheManager::~CacheManager() { Shutdown(); }

void CacheManager::DrainGraveyard(std::vector<std::unique_ptr<DirWatcher>>& out) {
    std::unique_lock lk(mtx_);
    if (graveyard_.empty()) return;
    out.insert(out.end(),
               std::make_move_iterator(graveyard_.begin()),
               std::make_move_iterator(graveyard_.end()));
    graveyard_.clear();
}

void CacheManager::Shutdown() {
    // 先停维护线程：之后才能安全关闭事件句柄并清理仓库表
    if (maint_.joinable()) {
        if (maintEvent_) SetEvent(maintEvent_);
        maint_.join();
    }
    if (maintEvent_) {
        CloseHandle(maintEvent_);
        maintEvent_ = nullptr;
    }
    std::vector<std::unique_ptr<DirWatcher>> watchers;
    {
        std::unique_lock lk(mtx_);
        for (auto& [k, r] : repos_)
            if (r->watcher) watchers.push_back(std::move(r->watcher));
        repos_.clear();
        for (auto& w : graveyard_) watchers.push_back(std::move(w));
        graveyard_.clear();
    }
    // 必须在锁外析构（join）：监视线程的回调需要拿 mtx_，持锁 join 会死锁
    watchers.clear();
}

// 维护线程：周期性清理失效仓库（根目录被删除/改名、监视线程已退出）并回收
// graveyard_ 中已停止的 watcher —— 长期运行不累积残留句柄/线程/内存。
void CacheManager::MaintenanceLoop() {
    while (maintEvent_ && WaitForSingleObject(maintEvent_, 2000) == WAIT_TIMEOUT) {
        SweepDeadRepos();
        std::vector<std::unique_ptr<DirWatcher>> reclaim;
        DrainGraveyard(reclaim);
        reclaim.clear();
    }
}

void CacheManager::SweepDeadRepos() {
    std::vector<std::unique_ptr<DirWatcher>> dead;
    {
        std::unique_lock lk(mtx_);
        for (auto it = repos_.begin(); it != repos_.end();) {
            Repo* rp = it->second.get();
            if (RepoHealthy(*rp)) {
                ++it;
                continue;
            }
            if (rp->watcher) {
                rp->watcher->RequestStop();
                dead.push_back(std::move(rp->watcher));
            }
            it = repos_.erase(it);
        }
    }
    dead.clear();  // 锁外析构 join
}

bool CacheManager::RepoHealthy(const Repo& rp) const {
    if (!rp.watcher || !rp.watcher->alive()) return false;
    if (!rp.watcher->rootMatches(rp.root)) return false;  // 路径已指向另一个目录对象
    return HasDotGit(rp.root);
}

size_t CacheManager::RepoCount() const {
    std::shared_lock lk(mtx_);
    return repos_.size();
}

CacheManager::Repo* CacheManager::FindRepo(const std::wstring& rootLower) const {
    auto it = repos_.find(rootLower);
    return it == repos_.end() ? nullptr : it->second.get();
}

void CacheManager::RemoveRepo(const std::wstring& rootLower, uint64_t expectId) {
    std::unique_lock lk(mtx_);
    auto it = repos_.find(rootLower);
    if (it == repos_.end() || it->second->id != expectId) return;
    if (it->second->watcher) {
        it->second->watcher->RequestStop();
        graveyard_.push_back(std::move(it->second->watcher));
    }
    repos_.erase(it);
}

StatusKind CacheManager::Query(const std::wstring& absPath) {
    std::wstring p = TrimTrailingSlash(ToLowerW(Backslash(absPath)));
    StatusKind st;
    std::wstring deadRoot;
    uint64_t deadId = 0;
    {
        std::shared_lock lk(mtx_);
        Repo* bestRepo = nullptr;
        size_t bestRootLen = 0;
        for (auto& [root, repo] : repos_) {
            if (IsPathPrefix(root, p) && root.size() >= bestRootLen) {
                bestRepo = repo.get();
                bestRootLen = root.size();
            }
        }
        if (!bestRepo) {
            st = StatusKind::NotRepo;
        } else if (!bestRepo->initialized || bestRepo->pendingFull) {
            // 初始快照未就绪 / 初始化期间的变更尚未补扫成功 → 无图标，避免呈现陈旧状态
            st = StatusKind::Unknown;
        } else {
            std::wstring rel;
            if (p.size() > bestRootLen) {
                size_t start = bestRootLen;
                // 盘根（如 "d:\"）本身以分隔符结尾，直接截取其后的相对路径
                if (bestRepo->root.back() != L'\\' && bestRepo->root.back() != L'/') ++start;
                rel = p.substr(start);
            }
            st = bestRepo->state.StatusFor(rel);
            // 节流校验仓库仍有效（根目录存在 + 监视线程存活）：根目录被删除/改名后
            // 不能继续返回旧快照，也不能让旧条目永久占资源；失效则锁外移除
            DWORD now = GetTickCount();
            DWORD last = bestRepo->lastCheckMs.load(std::memory_order_relaxed);
            if (now - last >= 1000) {  // 减法比较，回转安全
                bestRepo->lastCheckMs.store(now, std::memory_order_relaxed);
                if (!RepoHealthy(*bestRepo)) {
                    deadRoot = bestRepo->root;
                    deadId = bestRepo->id;
                    st = StatusKind::NotRepo;
                }
            }
        }
    }
    if (deadId) RemoveRepo(deadRoot, deadId);
    // 锁外顺手回收死 watcher（Query 只在 IPC 线程执行，绝不会是 watcher 回调线程，
    // 析构/join 无自死锁风险；graveyard 为空时仅多一次极短的锁往返）。
    // 注意不能在持有 shared_lock 时调用 DrainGraveyard（内部取 unique_lock，同线程
    // 先 shared 后 unique 属死锁）。
    std::vector<std::unique_ptr<DirWatcher>> reclaim;
    DrainGraveyard(reclaim);
    reclaim.clear();
    return st;
}

bool CacheManager::AcceptRepo(const std::wstring& root, uint64_t* idOut) {
    // 延迟回收失效 watcher：在非监视回调线程做析构/join，避免积累。
    std::vector<std::unique_ptr<DirWatcher>> reclaim;
    DrainGraveyard(reclaim);
    reclaim.clear();

    std::wstring r = TrimTrailingSlash(ToLowerW(Backslash(AbsPath(root))));
    if (r.size() < 3 || r[1] != L':') return false;
    if (!HasDotGit(r)) return false;  // 非仓库：快速拒绝（廉价文件属性检查，不跑 git）

    {
        std::unique_lock lk(mtx_);
        auto it = repos_.find(r);
        if (it != repos_.end()) {
            Repo* old = it->second.get();
            if (RepoHealthy(*old)) {
                if (idOut) *idOut = old->id;
                return true;
            }
            // 失效旧条目（根目录被删除/改名/替换或监视线程已退出）：丢弃后重建新条目
            if (old->watcher) {
                old->watcher->RequestStop();
                graveyard_.push_back(std::move(old->watcher));
            }
            repos_.erase(it);
        }
        // 先建并启动监视器，初始快照由 InitializeRepo 做：初始化（initialized=false）期间
        // 到达的事件由 OnRepoChanged 记为 pendingFull，快照装好后再补一次全量扫描。
        // 回调携带本 Repo 的身份 id：旧 watcher（已被替换/移除）的残留事件不会作用到新条目
        uint64_t id = nextRepoId_.fetch_add(1);
        auto watcher = std::make_unique<DirWatcher>(
            r, [this, id](const std::wstring& root2, const std::vector<std::wstring>& ev,
                          bool dotgit) { OnRepoChanged(root2, ev, dotgit, id); });
        if (!watcher->Start()) return false;  // 根目录打不开：不保留无法监视的条目
        auto repo = std::make_unique<Repo>();
        repo->root = r;
        repo->id = id;
        repo->lastFullScanMs = GetTickCount();  // 初始快照计入节流基准
        repo->watcher = std::move(watcher);
        Repo* rp = repo.get();
        repos_[r] = std::move(repo);
        if (idOut) *idOut = rp->id;
    }
    return true;
}

bool CacheManager::InitializeRepo(const std::wstring& root, uint64_t expectId) {
    std::wstring r = TrimTrailingSlash(ToLowerW(Backslash(AbsPath(root))));
    // 受理后根目录可能已被删除/改名，或监视线程已退出：直接移除失效条目
    {
        bool dead = false;
        {
            std::shared_lock lk(mtx_);
            Repo* rp = FindRepo(r);
            if (!rp || rp->id != expectId) return false;
            dead = !RepoHealthy(*rp);
        }
        if (dead) {
            RemoveRepo(r, expectId);
            return false;
        }
    }
    bool retryCatchup = false;
    {
        std::unique_lock lk(mtx_);
        Repo* rp = FindRepo(r);
        if (!rp || rp->id != expectId) return false;
        if (rp->initialized) {
            if (!rp->pendingFull) return true;
            retryCatchup = true;  // 上次补扫失败遗留：重试补扫
        } else if (rp->initRunning) {
            return true;  // 另一线程正在初始化，完成后即可查询
        } else {
            rp->initRunning = true;
        }
    }
    if (retryCatchup) return RunCatchup(r, expectId);

    // 初始权威快照（不持锁；此时 initialized=false，watcher 事件只置 pendingFull 不扫描，
    // 因此不会与其它扫描交错）
    std::vector<GitEntry> entries;
    std::wstring err;
    if (!GitStatusScan(r, {}, entries, err)) {
        RemoveRepo(r, expectId);  // 非仓库或 git 失败 → 移除，避免长期停在 Unknown
        return false;
    }
    bool catchup = false;
    {
        std::unique_lock lk(mtx_);
        Repo* rp = FindRepo(r);
        if (!rp || rp->id != expectId) return false;  // 扫描期间仓库被移除/重建
        rp->state.Reset(entries);
        rp->lastFullScanMs = GetTickCount();
        rp->initialized = true;
        rp->initRunning = false;
        catchup = rp->pendingFull;  // 注意不清 pendingFull：补扫成功后才清
    }
    if (catchup) RunCatchup(r, expectId);
    {
        std::shared_lock lk(mtx_);
        Repo* rp = FindRepo(r);
        if (!rp || rp->id != expectId) return false;  // 补扫发现 .git 已不在 → 已被移除
    }
    return true;
}

bool CacheManager::RunCatchup(const std::wstring& rootLower, uint64_t expectId) {
    // 补扫最多尝试 3 次；全失败则保留 pendingFull=true（Query 期间返回 Unknown），
    // 后续由事件或 overlay 的重新注册再次触发补扫，而不是静默丢掉初始化期间的变更。
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (FullRescanNow(rootLower, expectId)) {
            std::unique_lock lk(mtx_);
            Repo* rp = FindRepo(rootLower);
            if (rp && rp->id == expectId) rp->pendingFull = false;
            return true;
        }
        {
            std::shared_lock lk(mtx_);
            Repo* rp = FindRepo(rootLower);
            if (!rp || rp->id != expectId) return false;  // 已被移除/重建
        }
        if (!HasDotGit(rootLower)) {
            RemoveRepo(rootLower, expectId);
            return false;
        }
        Sleep(300);
    }
    return false;
}

bool CacheManager::RegisterRepo(const std::wstring& root) {
    uint64_t id = 0;
    if (!AcceptRepo(root, &id)) return false;
    return InitializeRepo(root, id);
}

// 取相对路径的文件名（小写），用于识别 .gitignore 事件
static std::wstring BaseNameLower(const std::wstring& rel) {
    size_t p = rel.find_last_of(L"\\/");
    return ToLowerW(p == std::wstring::npos ? rel : rel.substr(p + 1));
}

// 把事件去重为最顶层子树（父目录已覆盖则丢弃子项）。大小写不敏感比较（Windows
// 路径），但返回原始大小写的路径——它们会作为 git --literal-pathspecs 的 pathspec，
// 不能转小写（literal pathspec 在 Windows 上同样区分大小写）。
std::vector<std::wstring> CacheManager::TopMostEvents(const std::vector<std::wstring>& events) {
    auto lowerOf = [](const std::wstring& s) {
        std::wstring k = Backslash(s);
        while (!k.empty() && k.back() == L'\\') k.pop_back();
        return ToLowerW(k);
    };
    std::vector<std::wstring> v;
    v.reserve(events.size());
    for (auto& e : events) {
        std::wstring low = lowerOf(e);
        if (low.empty() || low == L".git" || low.rfind(L".git\\", 0) == 0) continue;
        v.push_back(e);
    }
    std::sort(v.begin(), v.end(), [&](const std::wstring& a, const std::wstring& b) {
        return lowerOf(a) < lowerOf(b);
    });
    v.erase(std::unique(v.begin(), v.end(), [&](const std::wstring& a, const std::wstring& b) {
        return lowerOf(a) == lowerOf(b);
    }), v.end());
    std::vector<std::wstring> tops;
    std::vector<std::wstring> topsLower;
    for (auto& x : v) {
        std::wstring xl = lowerOf(x);
        bool covered = false;
        for (auto& y : topsLower)
            if (IsPathPrefix(y, xl)) { covered = true; break; }
        if (!covered) {
            tops.push_back(x);
            topsLower.push_back(xl);
        }
    }
    return tops;
}

// 用磁盘上的真实大小写解析相对路径（逐级 FindFirstFile）。大小写不敏感文件系统上
// 事件可能携带旧大小写（如仅大小写重命名产生 foo.txt→FOO.txt 两个事件，去重后可能
// 只留旧写法），而 git --literal-pathspecs 区分大小写，旧写法会匹配落空。
// 路径不存在（已删除）时保留原样。加 \\?\ 前缀以支持超长路径。
std::wstring CacheManager::ResolveDiskCase(const std::wstring& repoRoot,
                                           const std::wstring& rel) {
    std::wstring out;
    std::wstring cur = repoRoot;
    size_t i = 0;
    while (i < rel.size()) {
        size_t sep = rel.find_first_of(L"\\/", i);
        std::wstring comp = (sep == std::wstring::npos) ? rel.substr(i) : rel.substr(i, sep - i);
        if (!comp.empty()) {
            std::wstring probe = L"\\\\?\\" + cur + L"\\" + comp;
            WIN32_FIND_DATAW fd{};
            HANDLE h = FindFirstFileW(probe.c_str(), &fd);
            if (h != INVALID_HANDLE_VALUE) {
                FindClose(h);
                comp = fd.cFileName;
            }
            cur += L"\\" + comp;
            if (!out.empty()) out += L"\\";
            out += comp;
        }
        if (sep == std::wstring::npos) break;
        i = sep + 1;
    }
    return out.empty() ? rel : out;
}

void CacheManager::FullRescan(const std::wstring& rootLower, uint64_t expectId) {
    // 节流兜底：同一仓库最多约 0.5 次/秒全量扫描。即使上游（--no-optional-locks、
    // index.lock 排除）全部失效，这里也保证自反馈重扫风暴不会打满 CPU。
    // 与"窗内直接丢弃"不同：等到窗口期满后照常扫描，保证最后一次变更不丢——
    // 否则 .gitignore 先创建再写入的两批事件中第二批被丢，忽略规则会停在旧快照。
    DWORD waitMs = 0;
    {
        std::shared_lock lk(mtx_);
        Repo* r = FindRepo(rootLower);
        if (!r || r->id != expectId) return;
        DWORD elapsed = GetTickCount() - r->lastFullScanMs;  // 减法比较，回转安全
        if (elapsed < 2000) waitMs = 2000 - elapsed;
    }
    if (waitMs) Sleep(waitMs);
    if (!FullRescanNow(rootLower, expectId) && !HasDotGit(rootLower)) {
        // 扫描失败且仓库根已不存在（目录被删/改名）：立即清理，不等维护线程巡检
        RemoveRepo(rootLower, expectId);
    }
}

bool CacheManager::FullRescanNow(const std::wstring& rootLower, uint64_t expectId) {
    std::shared_ptr<std::mutex> scanMtx;
    {
        std::shared_lock lk(mtx_);
        Repo* r = FindRepo(rootLower);
        if (!r || r->id != expectId) return false;
        scanMtx = r->scanMtx;
    }
    std::lock_guard scan(*scanMtx);
    {
        std::shared_lock lk(mtx_);
        Repo* r = FindRepo(rootLower);
        if (!r || r->id != expectId) return false;  // 等待期间仓库已被移除/重建
    }
    std::vector<GitEntry> entries;
    std::wstring err;
    if (!GitStatusScan(rootLower, {}, entries, err)) return false;
    std::unique_lock lk(mtx_);
    Repo* r = FindRepo(rootLower);
    if (!r || r->id != expectId) return false;  // 扫描期间仓库被移除/重建
    r->state.Reset(entries);
    r->lastFullScanMs = GetTickCount();
    return true;
}

bool CacheManager::IncrementalUpdate(const std::wstring& rootLower, uint64_t expectId,
                                     const std::vector<std::wstring>& pathspecs) {
    std::shared_ptr<std::mutex> scanMtx;
    {
        std::shared_lock lk(mtx_);
        Repo* r = FindRepo(rootLower);
        if (!r || r->id != expectId) return false;
        scanMtx = r->scanMtx;
    }
    std::lock_guard scan(*scanMtx);
    {
        std::shared_lock lk(mtx_);
        Repo* r = FindRepo(rootLower);
        if (!r || r->id != expectId) return false;
    }
    // pathspec 用磁盘真实大小写（见 ResolveDiskCase）
    bool anyOk = true;
    for (auto& ps : pathspecs) {
        std::wstring psDisk = ResolveDiskCase(rootLower, ps);
        std::vector<GitEntry> entries;
        std::wstring err;
        if (!GitStatusScan(rootLower, { psDisk }, entries, err)) { anyOk = false; continue; }
        std::unique_lock lk(mtx_);
        Repo* r = FindRepo(rootLower);
        if (!r || r->id != expectId) return false;
        r->state.ReplaceSubtree(psDisk, entries);
    }
    return anyOk;
}

void CacheManager::OnRepoChanged(const std::wstring& root,
                                 const std::vector<std::wstring>& relEvents,
                                 bool dotGitTouched, uint64_t expectId) {
    std::wstring r = TrimTrailingSlash(ToLowerW(Backslash(root)));

    // 记下事件所属仓库的身份：回调携带 watcher 创建时的 id（expectId），若该路径已换成
    // 新仓库（旧 watcher 残留事件）则 id 不匹配，直接忽略；后续所有操作都校验 id
    uint64_t id = expectId;
    bool exists = false;
    {
        std::shared_lock lk(mtx_);
        Repo* rp = FindRepo(r);
        if (rp && (id == 0 || rp->id == id)) {
            if (id == 0) id = rp->id;
            exists = true;
        }
    }
    if (!exists) return;

    // .git 目录本身没了 → 仓库失效，移除。必须放在"初始化中"判定之前：初始化期间
    // .git 被删也要立刻失效，不能被 pendingFull 吞掉。
    if (!HasDotGit(r)) {
        RemoveRepo(r, id);
        return;
    }

    // 初始快照尚未装入：state 还是空的，不能应用增量，只记下"期间有变更"，
    // 由 InitializeRepo 装好快照后补一次全量扫描。已初始化但 pendingFull 未补成功
    // （上次补扫瞬时失败）：任何新事件顺手触发补扫重试。
    bool pendingRetry = false;
    {
        std::unique_lock lk(mtx_);
        Repo* rp = FindRepo(r);
        if (!rp || rp->id != id) return;
        if (!rp->initialized) {
            rp->pendingFull = true;
            return;
        }
        pendingRetry = rp->pendingFull;
    }
    if (pendingRetry) {
        RunCatchup(r, id);
        return;
    }

    if (dotGitTouched) {
        FullRescan(r, id);
        return;
    }
    // .gitignore 变更会改变任意路径的忽略/未跟踪归类，只扫 .gitignore 自身会留下
    // 陈旧状态（新忽略的文件仍是红/绿旧态）→ 必须全量重扫。
    for (auto& e : relEvents) {
        if (BaseNameLower(e) == L".gitignore") {
            FullRescan(r, id);
            return;
        }
    }
    std::vector<std::wstring> tops = TopMostEvents(relEvents);
    if (tops.empty()) return;
    IncrementalUpdate(r, id, tops);
}

}  // namespace gs
