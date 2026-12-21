#pragma once
#include <string>
#include <vector>

namespace gs {

// 一条 git status 记录（相对仓库根，反斜杠分隔，未转小写）
struct GitEntry {
    std::wstring relpath;
    bool untracked;  // ?? 未跟踪（两态下同样算脏）
    bool ignored;    // !! 被忽略（matching 模式，忽略目录整体折叠为一条）
};

// 快照 / 单路径扫描：
//   git --literal-pathspecs -c core.quotePath=true -C <root> status --porcelain -z
//       --untracked-files=all --ignored=matching [-- <pathspec...>]
// pathspec 为空 = 全仓库；给定则限定子树（增量更新用）。注意 git 的
// --literal-pathspecs 在 Windows 上也区分大小写，pathspec 必须保留磁盘上的原始大小写。
// 启动时探测一次 git 版本：< 2.16 不支持 --ignored=matching 时改用不含该选项的命令
// （此时无忽略信息，忽略路径会按普通干净路径显示）。
// 成功返回 true 并填充 out；失败返回 false 并给出 errMsg。
bool GitStatusScan(const std::wstring& repoRoot,
                   const std::vector<std::wstring>& pathspec,
                   std::vector<GitEntry>& out,
                   std::wstring& errMsg);

}  // namespace gs
