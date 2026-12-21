#pragma once
#include <windows.h>
#include <atomic>
#include <memory>
#include <thread>
#include "cache_manager.h"

namespace gs {

// 命名管道服务：监听、每连接一线程、短连接（查询→响应→断开）。
class IpcServer {
public:
    explicit IpcServer(CacheManager& mgr);
    ~IpcServer();
    void Start();
    void Stop();

private:
    void ListenerLoop();
    void HandleClient(HANDLE pipe);

    CacheManager& mgr_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> listenerAlive_{false};
    // 在途客户端处理线程计数（shared_ptr 由 detach 线程按值持有，Stop 等它归零再返回）
    std::shared_ptr<std::atomic<int>> activeHandlers_;
    HANDLE clientSlots_ = nullptr;
    std::thread thread_;
};

}  // namespace gs
