# GitStatus — Agent 工作约定

本文件约束在本仓库内工作的所有 agent。

## 必须遵守：改完功能/修完 bug 必须跑测试

- 任何代码改动完成后（新功能、bug 修复、重构、依赖/构建脚本调整），**必须**更新或补充 `tests/tests.cpp`（如行为有变化），然后运行：

  ```
  mingw32-make test
  ```

  要求 `ALL PASS`、0 failed 才能结束任务；若测试失败，先修复代码或测试再交付。
- 改动 DLL / 缓存 / 安装器源码后，还要跑 `mingw32-make` 确认全部目标能构建（注意 Explorer 可能锁住 `bin/GitStatusOverlay.dll`，必要时按 README 说明处理）；报告构建与测试的真实结果，不得只声称通过。
- 改动涉及 git 行为（status 解析、路径大小写、忽略规则、监视器事件）时，测试必须覆盖对应的真实场景（临时 git 仓库 + 真实监视器等待），不能只做纯函数断言。
- 测试必须隔离：使用 `%TEMP%` 下临时目录与独立管道名（环境变量 `GITSTATUS_PIPE_NAME`，`PipeQuery(..., ensureRunning=false)`），不得干扰用户正在运行的缓存进程或真实仓库。

## 项目要点

- 纯 C++20 + Win32，MinGW-w64 g++ + `mingw32-make`，无第三方依赖（测试同样自带极简断言框架，不引入 gtest 等）。
- 构建产物在 `bin/`，中间文件在 `build/`；`make test` 产出并运行 `bin/GitStatusTests.exe`。
- 命令行：`make` 构建全部、`make test` 跑测试、`install.cmd`/`uninstall.cmd` 就地注册/注销（需管理员）。
- `git status` 调用必须带 `--no-optional-locks`（否则自反馈重扫风暴）；事件路径必须保留磁盘原始大小写（`--literal-pathspecs` 区分大小写）——详见源码注释与 README。
- `.cmd` 脚本必须保持纯 ASCII（cmd.exe 按 OEM 代码页解析，UTF-8 中文会破坏解析）。
- 版本发布：通过 `vX.Y.Z` 标签触发 GitHub Actions（`.github/workflows/release.yml`）构建并发布 Release；发版前先更新 README / User guide / 版本说明并提交。
- 本仓库会跟踪 `bin/` 下的构建产物；重建后确认二进制时间戳晚于源码修改时间。
