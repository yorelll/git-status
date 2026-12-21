# Changelog

## 0.0.1 — 2026-12-21

首个公开发布版本。

### 功能

- Windows 资源管理器 git 状态覆盖图标：仓库内干净路径显示绿色圆圈，有改动/未跟踪路径显示红色感叹号。
- 被 `.gitignore` / `.git/info/exclude` 忽略的路径不显示图标（`git status --ignored=matching`，忽略目录整体折叠；git < 2.16 自动退回两态）。
- 后台缓存进程（命名管道 + `ReadDirectoryChangesW` 监视）：初始权威快照 + 增量更新，`.gitignore` 变更约 2 秒内全量重算。
- 混合大小写路径正确支持（保留磁盘原始大小写作为 `--literal-pathspecs` pathspec；仅大小写重命名可识别）。
- 单文件安装器 `setup.exe`：内嵌 DLL 与缓存进程，支持交互/静默安装、覆盖升级、安全卸载（只删本工具文件）。
- CLI 调试工具 `GitStatusCli.exe`（快照 / 查询 / 注册 / 轮询）与 COM 冒烟测试 `GitStatusComTest.exe`。
- 自动化测试 `GitStatusTests.exe`（`mingw32-make test`，204 项断言：路径工具、RepoState、git 引擎、CacheManager 监视器增量、仓库生命周期/失效回收、IPC 协议与启停）。

### 稳定性

- 修复自反馈重扫风暴、watcher/IPC 可确定性停止、仓库身份竞态、初始化事件丢失、管道并发查询偶发失败、资源泄漏等多轮审查发现的问题。
- 资源管理：新增后台维护线程，周期性清理已删除/改名仓库的失效条目与已停止监视器（释放句柄/线程/内存），长期运行不再累积残留；修复根目录被删除/改名后僵尸仓库条目与陈旧状态问题；补齐异常路径句柄回收与子进程孤儿防护。
- 通过 `vX.Y.Z` 标签触发 GitHub Actions 自动构建、测试并发布 Release。
