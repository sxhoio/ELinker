// HTTP 层：安全检查、大小上限、独占端口和停止。
#include "http_client.h"
#include "http_server.h"

#include <detours.h>

#include <atomic>
#include <chrono>

#include "check.h"
#include "main_thread.h"
#include "mcp_service.h"

namespace {

constexpr size_t kMaxBody = 16 * 1024 * 1024;

int ListenAnywhere(HttpServer& server) {
    for (int port = McpService::kFirstPort; port <= McpService::kLastPort; ++port) {
        if (server.Listen(port)) return port;
    }
    return 0;
}

std::string Request(const std::string& first_line, const std::string& headers) {
    return first_line + " HTTP/1.1\r\n" + headers + "Content-Type: application/json\r\nContent-Length: 2\r\n\r\n{}";
}

void TestSecurity(int port, const int& handled) {
    const std::string number = std::to_string(port);
    const std::string host = "Host: 127.0.0.1:" + number + "\r\n";
    const auto status = [&](const std::string& headers) { return SendRaw(port, Request("POST /mcp", headers)).status; };

    CHECK(status(host) == 200);
    CHECK(status("Host: localhost:" + number + "\r\n") == 200);
    CHECK(status("host: LOCALHOST:" + number + "\r\n") == 200);
    CHECK(handled == 3);

    CHECK(status("Host: evil.example:" + number + "\r\n") == 403);
    CHECK(status("Host: 127.0.0.1\r\n") == 403);
    CHECK(status("Host: 127.0.0.1:1\r\n") == 403);
    CHECK(status("Host: 127.0.0.1.evil.example:" + number + "\r\n") == 403);
    CHECK(status("") == 403);
    CHECK(status(host + "Host: evil.example\r\n") == 403);

    CHECK(status(host + "Origin: http://evil.example\r\n") == 403);
    CHECK(status(host + "Origin: http://127.0.0.1:" + number + "\r\n") == 403);
    CHECK(status(host + "Origin: null\r\n") == 403);
    CHECK(status(host + "Origin: \r\n") == 403);

    const Reply preflight = SendRaw(port, Request("OPTIONS /mcp", host + "Origin: http://evil.example\r\n"
                                                                         "Access-Control-Request-Method: POST\r\n"));
    CHECK(preflight.status == 403 && preflight.headers.find("Access-Control") == std::string::npos);
    const Reply malformed = SendRaw(port, "POST /mcp HTTP/9.9\r\nHost: x\r\nOrigin: http://evil.example\r\n\r\n");
    CHECK(malformed.status >= 400 && malformed.headers.find("Access-Control") == std::string::npos);

    CHECK(SendRaw(port, Request("GET /mcp", host)).status == 405);
    CHECK(SendRaw(port, Request("GET /mcp", host)).headers.find("Allow: POST") != std::string::npos);
    CHECK(SendRaw(port, Request("DELETE /mcp", host)).status == 405);
    CHECK(SendRaw(port, Request("POST /", host)).status == 404);
    CHECK(SendRaw(port, Request("POST /mcp/../etc", host)).status == 404);
    CHECK(SendRaw(port, "POST /mcp HTTP/1.1\r\n" + host + "Content-Type: text/plain\r\nContent-Length: 2\r\n\r\n{}").status == 415);
    CHECK(SendRaw(port, "POST /mcp HTTP/1.1\r\n" + host + "Content-Type: application/json; charset=utf-8\r\n"
                                                          "Content-Length: 2\r\n\r\n{}").status == 200);
    CHECK(handled == 4);
}

void TestSize(int port, const int& handled, const std::string& last_body) {
    const int before = handled;
    CHECK(Post(port, std::string(kMaxBody, 'x'), "").status == 200 && last_body.size() == kMaxBody);
    CHECK(Post(port, std::string(kMaxBody + 1, 'x'), "").status == 413);
    CHECK(Post(port, "", "").status == 200 && last_body.empty());

    const std::string start = "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) +
                              "\r\nContent-Type: application/json\r\n";
    CHECK(SendRaw(port, start + "Transfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n2\r\nde\r\n0\r\n\r\n").status == 200);
    CHECK(last_body == "abcde");
    std::string chunks;
    for (int i = 0; i < 17; ++i) {
        chunks += "100000\r\n" + std::string(0x100000, 'x') + "\r\n";
    }
    CHECK(SendRaw(port, start + "Transfer-Encoding: chunked\r\n\r\n" + chunks + "0\r\n\r\n").status == 413);
    CHECK(handled == before + 3);

    const Reply expect = SendRaw(port, start + "Expect: 100-continue\r\nContent-Length: 2\r\n\r\n{}");
    CHECK(expect.status == 100 && expect.body.starts_with("HTTP/1.1 200"));
}

// 连接后只发一部分就不动了。返回套接字，调用方负责关闭。
SOCKET Stall(int port, const std::string& data) {
    const SOCKET socket = Connect(port);
    send(socket, data.data(), static_cast<int>(data.size()), 0);
    return socket;
}

// 两个工作线程都被卡住的连接占着时，别的请求最多等多久。
double SecondsBlockedBy(int port, const std::string& data) {
    const SOCKET stalled[] = {Stall(port, data), Stall(port, data)};
    Sleep(200);
    const auto start = std::chrono::steady_clock::now();
    CHECK(Post(port, "{}", "").status == 200);
    const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
    for (const SOCKET socket : stalled) closesocket(socket);
    return elapsed.count();
}

void TestStalled(int port) {
    const std::string start = "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) +
                              "\r\nContent-Type: application/json\r\n";
    const double header = SecondsBlockedBy(port, start);
    const double body = SecondsBlockedBy(port, start + "Content-Length: 5000\r\n\r\n{");
    const double rejected = SecondsBlockedBy(port, start + "Origin: http://evil.example\r\nContent-Length: 5000\r\n\r\n{");
    const double chunked = SecondsBlockedBy(port, start + "Transfer-Encoding: chunked\r\n\r\n5000\r\n{");
    std::printf("     stalled: header %.1f s, body %.1f s, rejected %.1f s, chunked %.1f s\n", header, body, rejected, chunked);
    CHECK(header < 7 && body < 7 && rejected < 7 && chunked < 12);
}

std::atomic<bool> g_frozen = false;
FILETIME g_file_time;
LARGE_INTEGER g_ticks;
decltype(&GetSystemTimeAsFileTime) g_read_file_time = GetSystemTimeAsFileTime;
decltype(&QueryPerformanceCounter) g_read_ticks = QueryPerformanceCounter;

void WINAPI FrozenFileTime(LPFILETIME time) {
    if (g_frozen) *time = g_file_time;
    else g_read_file_time(time);
}

BOOL WINAPI FrozenTicks(LARGE_INTEGER* ticks) {
    if (!g_frozen) return g_read_ticks(ticks);
    *ticks = g_ticks;
    return TRUE;
}

// 发一部分就不动了，看服务端会不会在 limit_ms 毫秒内放弃这个连接。
bool GivesUp(int port, const std::string& data, DWORD limit_ms) {
    const SOCKET socket = Stall(port, data);
    setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&limit_ms), sizeof(limit_ms));
    char buffer[1024];
    int size;
    while ((size = recv(socket, buffer, sizeof(buffer), 0)) > 0) {
    }
    const bool gave_up = size == 0 || WSAGetLastError() != WSAETIMEDOUT;
    closesocket(socket);
    return gave_up;
}

// Windows 的计时有十几毫秒的误差，超时到点时时钟读数可能还没走满。这时不能再等一整个超时。
// 让 CivetWeb 读到的两个时钟停住，把这种偶发情况变成必然。
void TestEarlyTimeout(int port) {
    DetourTransactionBegin();
    DetourAttach(&g_read_file_time, FrozenFileTime);
    DetourAttach(&g_read_ticks, FrozenTicks);
    CHECK(DetourTransactionCommit() == NO_ERROR);
    g_read_file_time(&g_file_time);
    g_read_ticks(&g_ticks);
    g_frozen = true;

    const std::string start = "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) +
                              "\r\nContent-Type: application/json\r\n";
    const bool header = GivesUp(port, start, 8000);
    const bool body = GivesUp(port, start + "Content-Length: 5000\r\n\r\n{", 8000);
    // 分块请求要超时两次：读这一块一次，再读一次发现确实没有了。
    const bool chunked = GivesUp(port, start + "Transfer-Encoding: chunked\r\n\r\n5000\r\n{", 13000);

    g_frozen = false;
    DetourTransactionBegin();
    DetourDetach(&g_read_file_time, FrozenFileTime);
    DetourDetach(&g_read_ticks, FrozenTicks);
    DetourTransactionCommit();
    CHECK(header);
    CHECK(body);
    CHECK(chunked);
}

// 客户端发完请求就断开时，处理到一半的请求要能发现，不能再写入。
void TestDisconnect() {
    using namespace std::chrono_literals;
    MainThread main_thread(GetDesktopWindow(), 5s);  // 只要求窗口没有被禁用
    std::atomic<int> entered = 0, wrote = 0, refused = 0;
    std::atomic<bool> go = false;
    HttpServer server([&](const HttpRequest&) {
        ++entered;
        while (!go) Sleep(5);
        try {
            RequestScope::ConfirmNextCall();
            main_thread.Call([&] { return ++wrote; });
        } catch (const MainThreadBusy&) {
            ++refused;
        }
        return HttpResponse{200, "{}"};
    });
    const int port = ListenAnywhere(server);
    const std::string request = Request("POST /mcp", "Host: 127.0.0.1:" + std::to_string(port) + "\r\n");
    const auto pump = [&](int count) {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (wrote + refused < count && std::chrono::steady_clock::now() < deadline) {
            MSG message;
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&message);
            Sleep(1);
        }
    };
    const auto send_one = [&](bool reset) {
        go = false;
        const int before = entered;
        const SOCKET socket = Stall(port, request);
        while (entered == before) Sleep(1);
        if (reset) {  // 进程被结束时，连接是直接重置的
            const linger hard{1, 0};
            setsockopt(socket, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&hard), sizeof(hard));
        }
        return socket;
    };

    const SOCKET waiting = send_one(false);
    go = true;
    pump(1);
    CHECK(wrote == 1 && refused == 0);
    closesocket(waiting);
    for (const bool reset : {false, true}) {
        const int before = refused;
        closesocket(send_one(reset));
        Sleep(50);
        go = true;
        pump(wrote + refused + 1);
        CHECK(wrote == 1 && refused == before + 1);
    }
}

}  // namespace

void TestHttp() {
    int handled = 0;  // 请求是一个一个发的，不需要加锁
    std::string last_body;
    HttpServer server([&](const HttpRequest& request) {
        ++handled;
        last_body = request.body;
        return HttpResponse{200, "{}"};
    });
    const int port = ListenAnywhere(server);
    CHECK(port != 0);
    TestSecurity(port, handled);
    TestSize(port, handled, last_body);
    TestStalled(port);
    TestEarlyTimeout(port);
    TestDisconnect();

    HttpServer second([](const HttpRequest&) { return HttpResponse{}; });
    CHECK(!second.Listen(port));  // 独占
}
