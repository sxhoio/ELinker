#include <winsock2.h>

#include "shared_port.h"

#include <iphlpapi.h>

#include <algorithm>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "app_data.h"
#include "instances.h"

namespace shared_port {
namespace {

constexpr int kRounds = 10;
constexpr DWORD kRoundInterval = 50;  // 毫秒
constexpr DWORD kSlowOpen = 1000;     // 毫秒，超过就写日志

DWORD ListeningProcess(int port) {
    std::string data;
    ULONG size = 64 * 1024;
    DWORD error;
    do {
        data.resize(size);
        error = GetExtendedTcpTable(data.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0);
    } while (error == ERROR_INSUFFICIENT_BUFFER);
    if (error != NO_ERROR) {
        return 0;
    }
    const auto* const table = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(data.data());
    const auto* const end = table->table + table->dwNumEntries;
    const auto* const row = std::find_if(table->table, end, [&](const MIB_TCPROW_OWNER_PID& each) {
        return ntohs(static_cast<u_short>(each.dwLocalPort)) == port;
    });
    return row != end ? row->dwOwningPid : 0;
}

// 不让子进程继承：IDE 关闭后，它启动的程序还会占着端口，却没人处理连接。新建的一开始就不能继承，见 Listen。
// 还要是非阻塞的：被叫醒却没抢到连接时，接受连接不能停在那里等。
bool Prepare(SOCKET socket) {
    u_long non_blocking = 1;
    return SetHandleInformation(reinterpret_cast<HANDLE>(socket), HANDLE_FLAG_INHERIT, 0) &&
           ioctlsocket(socket, FIONBIO, &non_blocking) == 0;
}

// 独占监听。端口不可用时返回 0。
SOCKET Listen(int port) {
    // 先建再改成不能继承的话，IDE 可能正好在中间启动别的程序。没装 SP1 的 Windows 7 不认这个标志，只好先建再改。
    SOCKET socket = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (socket == INVALID_SOCKET) {
        socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    }
    if (socket == INVALID_SOCKET) {
        return 0;
    }
    const BOOL exclusive = TRUE;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<u_short>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (!Prepare(socket) ||
        setsockopt(socket, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) != 0 ||
        bind(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 || listen(socket, SOMAXCONN) != 0) {
        closesocket(socket);
        return 0;
    }
    return socket;
}

// 正在打开的进程。等的一方和打开的线程谁最后放手，谁关闭句柄。
struct Opening {
    ~Opening() {
        CloseHandle(done);
        if (process) {
            CloseHandle(process);
        }
    }
    const HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE process = nullptr;  // done 触发以后才能读
};

// 打开一个进程，准备复制它的句柄，或者等它退出。打不开或者取消了就返回空。
// 安全软件可能让一个进程第一次这样做时停几秒（实测 1.4 秒，之后几毫秒），而且没法中途取消。
// 所以放在单独的线程里：取消时不等它，它自己收尾。线程运行期间，C 运行库会让本模块留在进程里。
std::shared_ptr<Opening> Open(DWORD process_id, DWORD access, const Cancellation& cancellation) {
    const auto opening = std::make_shared<Opening>();
    std::thread([opening, process_id, access] {
        opening->process = OpenProcess(access, FALSE, process_id);
        SetEvent(opening->done);
    }).detach();
    const HANDLE events[] = {opening->done, cancellation.event()};
    DWORD result = WaitForMultipleObjects(2, events, FALSE, kSlowOpen);
    if (result == WAIT_TIMEOUT) {
        Log(L"加入共用端口：系统打开进程 " + std::to_wstring(process_id) + L" 超过 1 秒还没有完成，可能是安全软件在检查，继续等");
        result = WaitForMultipleObjects(2, events, FALSE, INFINITE);
    }
    return result == WAIT_OBJECT_0 && opening->process ? opening : nullptr;
}

// 从另一个 IDE 复制它正在监听的套接字，拿不到时返回 0。
//
// 没有用 WSADuplicateSocket：它要由对方调用，复制到我们的进程里，再把结果告诉我们。对方慢的时候我们不等了，
// 或者它刚复制完就退出，那一份就留在我们进程里，没有人知道，也没有人关。
// 微软不建议直接复制套接字的句柄，因为有的网络组件（LSP）会在外面再包一层；包过的过不了最后的检查，当作拿不到。
SOCKET Copy(const instances::Instance& from, const Cancellation& cancellation) {
    const auto opening = Open(from.process_id, PROCESS_DUP_HANDLE, cancellation);
    if (!opening) {
        return 0;
    }
    const std::uintptr_t listener = instances::Listener(from);  // 打开可能用了几秒，现在才取
    HANDLE copy = nullptr;
    if (listener == 0 || !DuplicateHandle(opening->process, reinterpret_cast<HANDLE>(listener), GetCurrentProcess(), &copy, 0,
                                          FALSE, DUPLICATE_SAME_ACCESS)) {
        return 0;
    }
    // 还登记着，说明复制的时候它没有关闭；否则这个编号可能已经是别的东西，不能当套接字用。
    if (instances::Listener(from) != listener) {
        CloseHandle(copy);
        return 0;
    }
    const SOCKET socket = reinterpret_cast<SOCKET>(copy);
    BOOL listening = FALSE;
    int size = sizeof(listening);
    if (!Prepare(socket) || getsockopt(socket, SOL_SOCKET, SO_ACCEPTCONN, reinterpret_cast<char*>(&listening), &size) != 0 ||
        !listening) {
        Log(L"从进程 " + std::to_wstring(from.process_id) + L" 复制的共用端口用不了，错误 " + std::to_wstring(WSAGetLastError()));
        CloseHandle(copy);
        return 0;
    }
    return socket;
}

}  // namespace

JoinResult Join(int own_port, const Cancellation& cancellation) {
    std::vector<DWORD> failed;  // 拿不到的，不再试
    for (int round = 0; round < kRounds; ++round) {
        if (round > 0 && WaitForSingleObject(cancellation.event(), kRoundInterval) == WAIT_OBJECT_0) {
            return {};
        }
        // 直接监听，以成败为准。先检查再监听的话，两个 IDE 同时启动会都以为自己是第一个。
        if (const SOCKET socket = Listen(instances::SharedPort())) {
            return {socket};
        }
        bool others = false;
        for (const instances::Instance& each : instances::List()) {
            if (each.port == own_port || std::ranges::find(failed, each.process_id) != failed.end()) {
                continue;
            }
            if (instances::Listener(each) == 0) {
                others = true;  // 也在启动，可能马上就有
                continue;
            }
            if (const SOCKET socket = Copy(each, cancellation)) {
                return {socket};
            }
            if (WaitForSingleObject(cancellation.event(), 0) == WAIT_OBJECT_0) {
                return {};
            }
            if (instances::Listener(each) == 0) {
                others = true;  // 刚刚退出或者停止了服务，再看一遍
            } else {
                failed.push_back(each.process_id);
            }
        }
        // 每个 IDE 都先登记再监听共用端口，所以没有别的 IDE 可等时，占着端口的不是它们。
        // 多试一次，是因为刚才占着的那个可能正好退出。
        if (!others && round > 0) {
            break;
        }
    }
    if (!failed.empty()) {
        return {0, Problem::kRefused, failed.back()};
    }
    // 占着的也可能是刚监听、还没来得及登记的 IDE，它登记以后会通知我们。
    const DWORD holder = ListeningProcess(instances::SharedPort());
    const bool is_other_ide = std::ranges::any_of(instances::List(), [&](const instances::Instance& each) {
        return each.process_id == holder && each.port != own_port;
    });
    return {0, is_other_ide ? Problem::kRefused : Problem::kOccupied, holder};
}

bool ExitWatch::Start(DWORD process_id, HWND window, UINT message, const Cancellation& cancellation) {
    Cancel();
    const auto opening = process_id != 0 ? Open(process_id, SYNCHRONIZE, cancellation) : nullptr;
    process_ = opening ? std::exchange(opening->process, nullptr) : nullptr;
    if (!process_ || WaitForSingleObject(process_, 0) != WAIT_TIMEOUT) {
        return false;
    }
    window_ = window;
    message_ = message;
    return RegisterWaitForSingleObject(&wait_, process_, OnExit, this, INFINITE, WT_EXECUTEINWAITTHREAD | WT_EXECUTEONLYONCE) != FALSE;
}

void ExitWatch::Cancel() {
    if (wait_) {
        UnregisterWaitEx(wait_, INVALID_HANDLE_VALUE);  // 正在执行的 OnExit 也等它结束，它只投一条消息
        wait_ = nullptr;
    }
    if (process_) {
        CloseHandle(process_);
        process_ = nullptr;
    }
}

void CALLBACK ExitWatch::OnExit(void* self, BOOLEAN) {
    const auto* const watch = static_cast<const ExitWatch*>(self);
    PostMessageW(watch->window_, watch->message_, 0, 0);
}

}  // namespace shared_port
