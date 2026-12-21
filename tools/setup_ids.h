#pragma once

// setup.exe 内嵌的负载资源 ID
// install.rc 顺序声明，故资源索引固定：
//   0 = GitStatusOverlay.dll
//   1 = GitStatusCache.exe
#define PAYLOAD_DLL    101   // RCDATA
#define PAYLOAD_CACHE  102   // RCDATA

// 本工具在 HKLM 卸载项里的注册表键名 / 显示名
#define UNINSTALL_KEY  L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\GitStatus"
#define APP_DISPLAY    L"GitStatus"

// 版本号：发版时同步更新（GitHub Actions 会校验其与 vX.Y.Z 标签一致）
#define GS_VERSION_A   "0.0.1"
#define GS_VERSION     L"0.0.1"
