#include "repo_state.h"
#include "../common/pathutil.h"

namespace gs {

// 统一化 key：反斜杠 + 小写 + 去尾斜杠
std::wstring RepoState::Key(const std::wstring& rel) {
    std::wstring k = Backslash(rel);
    while (!k.empty() && k.back() == L'\\') k.pop_back();
    return ToLowerW(k);
}

void RepoState::UpdateDirCounts(const std::wstring& rel, int delta) {
    if (rel.empty()) return;
    std::wstring cur = rel;
    for (;;) {
        size_t p = cur.find_last_of(L'\\');
        cur = (p == std::wstring::npos) ? L"" : cur.substr(0, p);  // 变为父目录
        auto it = dirCount_.find(cur);
        int v = (it == dirCount_.end() ? 0 : it->second) + delta;
        if (v <= 0) dirCount_.erase(cur);
        else dirCount_[cur] = v;
        if (cur.empty()) break;
    }
}

void RepoState::AddDirty(const std::wstring& rel, bool /*untracked*/) {
    std::wstring k = Key(rel);
    if (k.empty()) return;
    if (dirtyPaths_.insert(k).second) UpdateDirCounts(k, +1);
}

void RepoState::RemoveDirty(const std::wstring& rel) {
    std::wstring k = Key(rel);
    auto it = dirtyPaths_.find(k);
    if (it != dirtyPaths_.end()) {
        dirtyPaths_.erase(it);
        UpdateDirCounts(k, -1);
    }
}

void RepoState::Reset(const std::vector<GitEntry>& entries) {
    dirtyPaths_.clear();
    ignoredPaths_.clear();
    dirCount_.clear();
    for (auto& e : entries) {
        if (e.ignored) {
            std::wstring k = Key(e.relpath);
            if (!k.empty()) ignoredPaths_.insert(k);
        } else {
            AddDirty(e.relpath, e.untracked);
        }
    }
}

void RepoState::ReplaceSubtree(const std::wstring& subtreeRel,
                               const std::vector<GitEntry>& current) {
    std::wstring sub = Key(subtreeRel);

    // ① 脏路径
    std::vector<std::wstring> toRemove;
    for (auto& p : dirtyPaths_)
        if (IsPathPrefix(sub, p)) toRemove.push_back(p);
    std::unordered_set<std::wstring> newDirty;
    for (auto& e : current)
        if (!e.ignored) newDirty.insert(Key(e.relpath));
    for (auto& p : toRemove)
        if (!newDirty.count(p)) RemoveDirty(p);
    for (auto& e : current)
        if (!e.ignored && !IsDirty(e.relpath)) AddDirty(e.relpath, e.untracked);

    // ② 忽略路径。注意：pathspec 落在被忽略目录内部时，git 返回的是顶层的忽略
    // 祖先（如扫描 target\debug 返回 "target/"），它不是 sub 的孩子，因此不会被
    // 上面的"子树内删除"误删，只需幂等插入。
    std::vector<std::wstring> ignRemove;
    for (auto& p : ignoredPaths_)
        if (IsPathPrefix(sub, p)) ignRemove.push_back(p);
    std::unordered_set<std::wstring> newIgn;
    for (auto& e : current)
        if (e.ignored) {
            std::wstring k = Key(e.relpath);
            if (!k.empty()) newIgn.insert(k);
        }
    for (auto& p : ignRemove)
        if (!newIgn.count(p)) ignoredPaths_.erase(p);
    for (auto& p : newIgn) ignoredPaths_.insert(p);
}

bool RepoState::IsDirty(const std::wstring& relpath) const {
    return dirtyPaths_.count(Key(relpath)) > 0;
}

bool RepoState::IsIgnored(const std::wstring& relpath) const {
    std::wstring k = Key(relpath);
    while (!k.empty()) {
        if (ignoredPaths_.count(k)) return true;
        size_t p = k.find_last_of(L'\\');
        if (p == std::wstring::npos) break;
        k.resize(p);
    }
    return false;
}

StatusKind RepoState::StatusFor(const std::wstring& relpath) const {
    std::wstring k = Key(relpath);
    if (IsIgnored(k)) return StatusKind::Ignored;
    if (dirtyPaths_.count(k)) return StatusKind::Modified;
    auto it = dirCount_.find(k);
    if (it != dirCount_.end() && it->second > 0) return StatusKind::Modified;
    return StatusKind::Clean;
}

}  // namespace gs
