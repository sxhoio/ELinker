#pragma once

#include <windows.h>

#include <cstdint>

// 几个 IDE 共用一个监听套接字：第一个独占监听共用端口，后来的从已经在的那里复制一份。
// 所有副本地位相同，谁先接到就是谁的；只要还有一个进程拿着，端口就一直能连。
//
// 由要的一方自己去复制，不请对方给。对方冻住了也能拿到；什么时候不要了都可以，不会有迟到的一份留在自己进程里。
// 那样的一份没有人接连接，却让端口一直能连上，后来的 IDE 也用不了。
namespace shared_port {

// 为什么用不了共用端口。
enum class Problem {
    kNone,
    kJoining,   // 还没有结果：系统打开另一个 IDE 的进程可能要几秒
    kOccupied,  // 被旧版 ELinker 或者别的程序占着
    kRefused,   // 占着它的 IDE 打不开，例如它以管理员身份运行，这个 IDE 不是
};

// 让 Join 和 ExitWatch::Start 马上返回。
class Cancellation {
public:
    Cancellation() : event_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ~Cancellation() { CloseHandle(event_); }
    Cancellation(const Cancellation&) = delete;
    Cancellation& operator=(const Cancellation&) = delete;

    void Cancel() { SetEvent(event_); }
    HANDLE event() const { return event_; }

private:
    const HANDLE event_;
};

struct JoinResult {
    std::uintptr_t socket = 0;  // 正在监听、非阻塞的套接字，由调用方关闭。用不了时为 0
    Problem problem = Problem::kNone;
    DWORD holder = 0;  // 用不了时，占着端口的进程；查不到时为 0
};

// 监听共用端口，或者从别的 IDE 复制一份。own_port 是自己的端口，必须已经登记（Registration::Announce）。
// 通常几毫秒；装了安全软件的电脑上可能要几秒，要在后台线程调用。取消后马上返回，这时结果没有意义。
JoinResult Join(int own_port, const Cancellation& cancellation);

// 等一个进程退出，然后向窗口投递一条消息。由系统通知，不轮询。
class ExitWatch {
public:
    ExitWatch() = default;
    ~ExitWatch() { Cancel(); }
    ExitWatch(const ExitWatch&) = delete;
    ExitWatch& operator=(const ExitWatch&) = delete;

    // 取代上一次。返回有没有在等：进程打不开、已经退出，或者取消了，就没有。
    // 和 Join 一样可能要几秒，要在后台线程调用，取消后马上返回。
    bool Start(DWORD process_id, HWND window, UINT message, const Cancellation& cancellation);
    // 返回后不会再投递。
    void Cancel();

private:
    static void CALLBACK OnExit(void* self, BOOLEAN);

    HANDLE process_ = nullptr;
    HANDLE wait_ = nullptr;
    HWND window_ = nullptr;
    UINT message_ = 0;
};

}  // namespace shared_port
