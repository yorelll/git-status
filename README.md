# GitStatus — 资源管理器 git 状态覆盖图标（小乌龟式）

轻量、零依赖的 Windows 资源管理器扩展：在 git 仓库内，**干净的目录/文件显示绿色圆圈 🟢，有改动的显示红色感叹号 🔴**（未跟踪文件同样视为脏），被 `.gitignore` 忽略的路径不显示图标，非仓库目录不显示任何图标。无需安装 TortoiseGit。

纯 **C++（MinGW-w64 g++）+ Win32** 编写，无 MSVC/CMake/vcpkg，无第三方运行时依赖，仅依赖系统已安装的 `git`。当前版本：**0.0.1**。

---

## 下载与安装（普通用户）

前往 [GitHub Releases](https://github.com/yorelll/git-status/releases) 下载最新版本的 `GitStatus-Setup-vX.Y.Z.exe`，双击运行即可（详见下方"安装 / 卸载（用户）"）。

要求：Windows 10/11 x64，且 `git` 已在 PATH 中。

## 版本管理与发布

- 版本号遵循语义化版本 `v主.次.修订`（如 `v0.0.1`），以 git 标签管理：推送 `vX.Y.Z` 标签会触发 GitHub Actions（`.github/workflows/release.yml`）在 Windows 上重新构建、运行 `make test`，并创建对应的 GitHub Release，附带：
  - `GitStatus-Setup-vX.Y.Z.exe`（单文件安装器，推荐）
  - `GitStatus-vX.Y.Z-portable.zip`（便携包：DLL、缓存进程、CLI 与文档）
- 发布新版本流程：更新 `tools/setup_ids.h` 中的 `GS_VERSION_A`/`GS_VERSION`（工作流会校验与标签一致）与 README/User guide 的版本说明 → 提交 → `git tag vX.Y.Z` → `git push origin vX.Y.Z`。
- 标签与 Release 一一对应；Release 说明包含下载、安装、卸载与使用摘要。

---

## 构建

要求：MinGW-w64 g++（≥ C++20）与 `mingw32-make` 在 PATH 中，`git` 在 PATH 中。

```bat
mingw32-make
```

产物（`bin\`）：

| 文件 | 作用 |
|------|------|
| **`setup.exe`**       | **单文件安装器**（内嵌 DLL + 缓存进程，双击选目录安装/卸载，用户分发只需此文件） |
| `GitStatusOverlay.dll` | COM 覆盖图标扩展（Explorer 加载） |
| `GitStatusCache.exe`  | 后台缓存进程（维护各仓库状态聚合） |
| `GitStatusCli.exe`    | 测试/调试工具（见下） |
| `GitStatusComTest.exe`| COM 冒烟测试 |

**图标由用户提供**：把两个 `.ico` 文件放到 `icons\` 下即可，每个需含 16/32/48/256px 帧：

| 文件 | 含义 | 覆盖图标索引 |
|------|------|------|
| `icons\clean.ico` | 干净（默认左下角绿实心圆） | 0 |
| `icons\modified.ico` | 已修改（默认左下角红实心圆） | 1 |

顺序固定（`.rc` 中 clean 在前、modified 在后）；缺失时 `mingw32-make` 会报错提示。
仓库附带的 `icons\` 是两枚默认占位图标，可直接替换。

## 安装 / 卸载（用户）

```bat
setup.exe                          :: 双击：选安装目录 → UAC 提权 → 自动安装（写入程序与功能）
安装目录\uninstall.exe             :: 双击卸载；或在"控制面板→程序与功能"里卸载 GitStatus
setup.exe -silent -installdir "<目录>"   :: 静默安装（自动化；静默模式必须显式给出目录）
安装目录\uninstall.exe -silent      :: 静默卸载
```

`setup.exe` 是自包含单文件：内嵌覆盖 DLL 与缓存进程，安装时释放到所选目录、
注册覆盖图标（HKLM+HKCU 双根）、写开机自启与"程序与功能"卸载项；卸载时精确删除
本工具全部注册表项（不影响 OneDrive 等其它覆盖软件）、停缓存、重启资源管理器、
删除安装目录。

## 安装 / 卸载（开发者就地，不经 setup.exe）

```bat
install.cmd    :: 提权（UAC）→ 就地注册 bin\ 下产物（HKLM+HKCU）→ 写开机自启 → 启动缓存 → 重启资源管理器
uninstall.cmd  :: 停缓存 → 注销 DLL（精确删除本工具的 CLSID 与覆盖标识，不影响 OneDrive 等）→ 删自启 → 删 bin\build 产物 → 重启资源管理器
```

> **需要管理员权限**：实测 Windows 11 上 Explorer 只加载注册在 `HKLM` 的覆盖图标，所以
> `install.cmd` 会请求 UAC 提权。注册后**必须重启资源管理器**（桌面会闪一下）才生效；脚本已自动处理。
> 升级 DLL 后同样需重启资源管理器。

## 使用

- 任何 `git` 仓库内的目录/文件自动出现覆盖图标；状态变化在约 1 秒内刷新。
- 仓库内的 `.git` 目录内部不显示图标；被 `.gitignore` / `.git/info/exclude` 忽略的路径也不显示图标。
- 修改 `.gitignore` 后约 2 秒内全量重算忽略/脏状态。
- 删除仓库的 `.git` 目录后图标消失；新建仓库后自动出现（约 15 秒内）。

## 架构

```
GitStatusOverlay.dll               GitStatusCache.exe
┌──────────────────────────┐        ┌─────────────────────────────┐
│ IShellIconOverlayIdent   │ 管道    │ ipc_server 命名管道监听     │
│  Clean / Modified 两实例 │───────▶│ cache_manager 状态聚合表     │
│  repo_lookup 向上找 .git │        │ dir_watcher 每仓库一线程     │
│  pipe_client 100ms 超时  │◀───────│ git CLI 快照 + 增量更新      │
└──────────────────────────┘        └─────────────────────────────┘
```

- **状态检测**：初始用 `git status --porcelain -z --untracked-files=all --ignored=matching` 做权威快照（同时取脏路径与忽略路径；git < 2.16 不支持该选项时自动退回不含忽略项的扫描，此时忽略路径按干净显示）；随后 `ReadDirectoryChangesW` 递归监视仓库根，变更时对该路径子树跑一次 `git status`（pathspec 限定，保留原始大小写——`--literal-pathspecs` 在 Windows 上也区分大小写），增量更新"每目录脏计数"与忽略集合聚合；`.gitignore` 变更触发全量重扫。
- **绝不卡 UI**：`IsMemberOf` 仅做 80–100ms 的管道查询，超时则返回"无图标"；查询结果带 250ms 短缓存。
- **单实例缓存**：命名互斥体保证一个缓存进程；DLL 发现管道不通会自动拉起它。
- **注册**：CLSID 与覆盖标识同时写 `HKCU` 与 `HKLM`；Windows 11 上 Explorer 依赖 `HKLM` 加载，故安装需管理员。

## 测试 / 调试工具

```bat
mingw32-make test                      :: 自动化测试（单元 + 集成，独立临时目录/管道，不影响运行中的缓存）
bin\GitStatusTests.exe                 :: 直接运行测试（等价于上一行）
bin\GitStatusCli.exe <repoRoot>        :: 快照扫描，打印脏路径 + 目录聚合状态
bin\GitStatusCli.exe --query <absPath> :: 经管道查询当前缓存中的状态
bin\GitStatusCli.exe --register <path> :: 通知缓存注册某仓库
bin\GitStatusCli.exe --poll <root> <path> <秒> :: 注册后每 0.5s 轮询
bin\GitStatusComTest.exe <干净> <脏> <非仓库>  :: COM 覆盖判定冒烟测试（需 DLL 已注册）
```

`tests/tests.cpp` 覆盖：pathutil 路径工具、RepoState 脏/忽略聚合与子树替换、git 引擎在真实临时仓库上的扫描（修改/未跟踪/忽略/混合大小写/pathspec）、CacheManager 监视器增量（`.gitignore` 全量重扫、仅大小写重命名、忽略目录事件、`.git` 删除、优雅 Shutdown）、IpcServer + PipeQuery 协议（注册/查询、畸形帧、并发查询、Stop/Start）。测试通过环境变量 `GITSTATUS_PIPE_NAME` 使用独立管道名，不会碰到正在运行的正式缓存进程。

状态码：`0=Clean(绿)`、`1=Modified(红)`、`253=Ignored(无图标)`、`255=NotRepo`、`254=Unknown`。

## 已知边界

- Windows 每进程最多显示 15 个覆盖图标；本工具注册名带前导空格 + 优先级 0，优先于 OneDrive/Dropbox 等，但被过多覆盖软件抢占时可能不显示。
- x64 资源管理器正常；个别 32 位进程（旧对话框）不加载 x64 DLL，无图标。
- 覆盖图标仅在资源管理器重启后重新加载（Explorer 进程级缓存）。
- 网络驱动器 / 超大仓库的性能未做专项优化（增量更新已事件驱动，空闲 CPU≈0）。
