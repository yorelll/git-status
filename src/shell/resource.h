#pragma once
// 覆盖图标资源。注意 GetOverlayInfo 返回的是 0 基图标索引（0=clean, 1=modified，
// 与 .rc 中的声明顺序一致），不是这里的资源 ID。
#define IDI_CLEAN    101
#define IDI_MODIFIED 102
