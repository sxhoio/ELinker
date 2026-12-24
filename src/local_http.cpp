#include "local_http.h"

#include <winsock2.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>

namespace local_http {
namespace {

// 等到可以读或者可以写。不等了或者出错时返回 false。
bool WaitFor(SOCKET socket, bool write, FunctionRef<bool()> keep_waiting) {
    while (keep_waiting()) {
        fd_set set, failed;
        FD_ZERO(&set);
        FD_SET(socket, &set);
        failed = set;  // 连不上时只在这里报告，之后发送会失败
        const timeval slice{0, 50'000};
        if (const int ready = select(0, write ? nullptr : &set, write ? &set : nullptr, &failed, &slice); ready != 0) {
            return ready > 0;
        }
    }
    return false;
}

bool Send(SOCKET socket, std::string_view data, FunctionRef<bool()> keep_waiting) {
    while (!data.empty()) {
        if (!WaitFor(socket, true, keep_waiting)) {
            return false;
        }
        const int size = send(socket, data.data(), static_cast<int>(std::min<std::size_t>(data.size(), 1 << 20)), 0);
        if (size > 0) {
            data.remove_prefix(static_cast<std::size_t>(size));
        } else if (WSAGetLastError() != WSAEWOULDBLOCK) {
            return false;
        }
    }
    return true;
}

// 响应收完了就填好 reply。我们的服务总是给出 Content-Length，对不上说明对方中途断开了。
bool Parse(std::string& text, Reply& reply) {
    constexpr std::string_view kLength = "\r\nContent-Length: ";
    const std::size_t end = text.find("\r\n\r\n");
    const std::size_t length = text.find(kLength);
    if (end == std::string::npos || length >= end ||
        std::strtoul(text.c_str() + length + kLength.size(), nullptr, 10) != text.size() - (end + 4)) {
        return false;
    }
    reply.status = std::atoi(text.c_str() + text.find(' '));
    text.erase(0, end + 4);
    reply.body = std::move(text);
    return true;
}

Reply Exchange(SOCKET socket, std::string_view request, FunctionRef<bool()> keep_waiting) {
    using Outcome = Reply::Outcome;
    // 本机的端口只要有人监听，马上就能连上，对方卡住也一样。
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    const auto connecting = [&] { return std::chrono::steady_clock::now() < deadline && keep_waiting(); };
    if (!WaitFor(socket, true, connecting) || !Send(socket, request, keep_waiting)) {
        return {Outcome::kNotSent};
    }
    std::string text;
    char buffer[16 * 1024];
    while (WaitFor(socket, false, keep_waiting)) {
        const int size = recv(socket, buffer, sizeof(buffer), 0);
        if (size > 0) {
            text.append(buffer, static_cast<std::size_t>(size));
            continue;
        }
        if (size < 0 && WSAGetLastError() == WSAEWOULDBLOCK) {
            continue;
        }
        Reply reply{Outcome::kLost};
        if (size == 0 && Parse(text, reply)) {
            reply.outcome = Outcome::kReplied;
        }
        return reply;
    }
    return {Outcome::kGaveUp};
}

}  // namespace

Reply Post(int port, std::string_view path, std::string_view headers, std::string_view body,
           FunctionRef<bool()> keep_waiting) {
    const SOCKET socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket == INVALID_SOCKET) {
        return {Reply::Outcome::kNotSent};
    }
    SetHandleInformation(reinterpret_cast<HANDLE>(socket), HANDLE_FLAG_INHERIT, 0);
    u_long non_blocking = 1;
    ioctlsocket(socket, FIONBIO, &non_blocking);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<u_short>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    connect(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address));

    std::string request = "POST ";
    request.append(path).append(" HTTP/1.1\r\nHost: 127.0.0.1:").append(std::to_string(port));
    request.append("\r\nContent-Type: application/json\r\nContent-Length: ").append(std::to_string(body.size()));
    request.append("\r\n").append(headers).append("\r\n").append(body);
    Reply reply = Exchange(socket, request, keep_waiting);
    closesocket(socket);
    return reply;
}

}  // namespace local_http
