#include "ipc_server.h"
#include "../common/ipc.h"
#include <windows.h>
#include <vector>

namespace gs {

IpcServer::IpcServer(CacheManager& mgr) : mgr_(mgr) {}
IpcServer::~IpcServer() { Stop(); }

void IpcServer::Start() {
    if (!clientSlots_) {
        clientSlots_ = CreateSemaphoreW(nullptr, 64, 64, nullptr);  // 并发请求上限
    }
    activeHandlers_ = std::make_shared<std::atomic<int>>(0);
    stop_ = false;
    thread_ = std::thread(&IpcServer::ListenerLoop, this);
}
void IpcServer::Stop() {
    stop_ = true;
    if (thread_.joinable()) {
        // 唤醒可能阻塞在 ConnectNamedPipe 的监听线程：反复连哑客户端直到线程退出。
        // 用 listenerAlive_ 判定退出，覆盖"线程已过循环条件但还没建立管道"的窗口。
        while (listenerAlive_.load()) {
            HANDLE h = CreateFileW(PipeName().c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                                   nullptr, OPEN_EXISTING, 0, nullptr);
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
            Sleep(5);
        }
        thread_.join();
    }
    // 等在途客户端处理线程结束（含注册请求的初始扫描）：它们引用 mgr_ 与 this 的
    // clientSlots_，必须归零后 Stop 才能返回，否则析构 CacheManager 会造成 use-after-free
    if (activeHandlers_) {
        while (activeHandlers_->load() > 0) Sleep(5);
    }
    // 注意：不能在此 CloseHandle(clientSlots_)。detached 处理线程在 Stop() 后仍可能
    // 调用 ReleaseSemaphore，提前关闭句柄会造成 use-after-close（句柄可能被系统复用）。
    // 本进程是生命周期单例（由 taskkill 终止），信号量句柄由系统在进程退出时统一回收，
    // 泄漏一个句柄无害；这也使 Stop() 后再 Start() 能安全复用同一信号量。
}

// 带超时的整段读取（避免连接方只发半帧就挂起）
static bool ReadExactly(HANDLE h, void* buf, DWORD len, DWORD timeoutMs) {
    char* p = (char*)buf;
    DWORD got = 0;
    DWORD start = GetTickCount();
    while (got < len) {
        DWORD avail = 0;
        if (!PeekNamedPipe(h, nullptr, 0, nullptr, &avail, nullptr)) return false;
        if (avail == 0) {
            if (GetTickCount() - start > timeoutMs) return false;
            Sleep(10);
            continue;
        }
        DWORD n = 0;
        if (!ReadFile(h, p + got, len - got, &n, nullptr)) return false;
        got += n;
    }
    return true;
}

void IpcServer::ListenerLoop() {
    listenerAlive_ = true;
    while (!stop_.load()) {
        HANDLE h = CreateNamedPipeW(
            PipeName().c_str(), PIPE_ACCESS_DUPLEX,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            PIPE_UNLIMITED_INSTANCES, 8192, 8192, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) { Sleep(50); continue; }
        BOOL ok = ConnectNamedPipe(h, nullptr);
        if (!ok && GetLastError() != ERROR_PIPE_CONNECTED) {
            CloseHandle(h);
            Sleep(20);  // 防错误路径忙等
            continue;
        }
        if (stop_.load()) {  // Stop() 用哑客户端唤醒后直接退出
            DisconnectNamedPipe(h);
            CloseHandle(h);
            break;
        }
        if (!clientSlots_ || WaitForSingleObject(clientSlots_, 0) != WAIT_OBJECT_0) {
            uint8_t busy = (uint8_t)StatusKind::Unknown;
            DWORD written = 0;
            WriteFile(h, &busy, 1, &written, nullptr);
            FlushFileBuffers(h);
            DisconnectNamedPipe(h);
            CloseHandle(h);
            continue;
        }
        HANDLE slots = clientSlots_;
        auto active = activeHandlers_;
        if (active) active->fetch_add(1);
        try {
            std::thread([this, h, slots, active]() {
                HandleClient(h);
                if (slots) ReleaseSemaphore(slots, 1, nullptr);
                if (active) active->fetch_sub(1);
            }).detach();
        } catch (...) {
            // 线程创建失败（资源耗尽等）：回收管道句柄与信号量名额，监听线程继续
            if (active) active->fetch_sub(1);
            if (slots) ReleaseSemaphore(slots, 1, nullptr);
            DisconnectNamedPipe(h);
            CloseHandle(h);
        }
    }
    listenerAlive_ = false;
}

void IpcServer::HandleClient(HANDLE pipe) {
    RequestHeader hdr{};
    if (!ReadExactly(pipe, &hdr, sizeof(hdr), 2000)) { CloseHandle(pipe); return; }

    if ((hdr.type != kIpcQueryStatus && hdr.type != kIpcRegisterRepo) ||
        hdr.pathLen < sizeof(wchar_t) || hdr.pathLen > kMaxPathBytes ||
        (hdr.pathLen % sizeof(wchar_t)) != 0) {
        CloseHandle(pipe);
        return;
    }

    std::vector<wchar_t> pathBuf(hdr.pathLen / sizeof(wchar_t) + 1, 0);
    if (!ReadExactly(pipe, pathBuf.data(), hdr.pathLen, 2000)) { CloseHandle(pipe); return; }
    size_t pathChars = hdr.pathLen / sizeof(wchar_t);
    if (pathChars == 0 || pathBuf[pathChars - 1] != L'\0') { CloseHandle(pipe); return; }
    std::wstring path(pathBuf.data(), pathChars - 1);

    uint64_t repoId = 0;
    bool accepted = false;
    uint8_t resp = (uint8_t)StatusKind::NotRepo;
    if (hdr.type == kIpcQueryStatus) {
        resp = (uint8_t)mgr_.Query(path);
    } else if (hdr.type == kIpcRegisterRepo) {
        // 快速受理：插入仓库 + 启动 watcher（不跑 git）就立刻回包，避免客户端 100ms
        // 读超时；初始权威快照随后在本处理线程完成（完成前 Query 返回 Unknown 无图标）。
        accepted = mgr_.AcceptRepo(path, &repoId);
        resp = accepted ? 0 : 1;
    }

    DWORD written = 0;
    WriteFile(pipe, &resp, 1, &written, nullptr);
    FlushFileBuffers(pipe);
    DisconnectNamedPipe(pipe);
    CloseHandle(pipe);

    if (hdr.type == kIpcRegisterRepo && accepted) {
        mgr_.InitializeRepo(path, repoId);
    }
}

}  // namespace gs
