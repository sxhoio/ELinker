// 测试用的最小 HTTP 客户端：原样发送字节，收到连接关闭为止。这样才能发送不合规的请求。
#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>

#include <cstdlib>
#include <nlohmann/json.hpp>
#include <string>

struct WinsockScope {
    WinsockScope() {
        WSADATA data;
        WSAStartup(MAKEWORD(2, 2), &data);
    }
    ~WinsockScope() { WSACleanup(); }
};

inline sockaddr_in Loopback(int port) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<u_short>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return address;
}

// 连不上时返回 INVALID_SOCKET。本机连接要么立刻成功，要么没人监听；
// 不自己限时的话，Windows 会重试约 2 秒才报告失败。
inline SOCKET Connect(int port) {
    const SOCKET socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    const sockaddr_in address = Loopback(port);
    u_long non_blocking = 1;
    ioctlsocket(socket, FIONBIO, &non_blocking);
    connect(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    fd_set writable;
    FD_ZERO(&writable);
    FD_SET(socket, &writable);
    const timeval timeout{0, 200 * 1000};
    if (select(0, nullptr, &writable, nullptr, &timeout) != 1) {
        closesocket(socket);
        return INVALID_SOCKET;
    }
    non_blocking = 0;
    ioctlsocket(socket, FIONBIO, &non_blocking);
    return socket;
}

inline bool CanConnect(int port) {
    const SOCKET socket = Connect(port);
    closesocket(socket);
    return socket != INVALID_SOCKET;
}

struct Reply {
    int status = 0;  // 0 表示没有收到响应
    std::string headers;
    std::string body;

    nlohmann::json Json() const { return nlohmann::json::parse(body, nullptr, false); }
};

inline Reply SendRaw(int port, const std::string& request) {
    const SOCKET socket = Connect(port);
    Reply reply;
    if (socket == INVALID_SOCKET) {
        return reply;
    }
    // 服务端可能没收完就拒绝，所以发送失败也继续读响应。
    for (size_t sent = 0; sent < request.size();) {
        const int size = send(socket, request.data() + sent, static_cast<int>(request.size() - sent), 0);
        if (size <= 0) break;
        sent += static_cast<size_t>(size);
    }
    std::string text;
    char buffer[4096];
    for (int size; (size = recv(socket, buffer, sizeof(buffer), 0)) > 0;) {
        text.append(buffer, static_cast<size_t>(size));
    }
    closesocket(socket);
    const size_t end = text.find("\r\n\r\n");
    if (end != std::string::npos) {
        reply.status = std::atoi(text.c_str() + text.find(' '));
        reply.headers = text.substr(0, end);
        reply.body = text.substr(end + 4);
    }
    return reply;
}

// extra_headers 每行以 \r\n 结尾。
inline Reply Post(int port, const std::string& body, const std::string& extra_headers) {
    return SendRaw(port, "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) +
                             "\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) +
                             "\r\n" + extra_headers + "\r\n" + body);
}

// 按 2026-07-28 版调用一个工具。
inline Reply CallTool(int port, const std::string& name) {
    const nlohmann::json body = {
        {"jsonrpc", "2.0"},
        {"id", 1},
        {"method", "tools/call"},
        {"params",
         {{"name", name},
          {"arguments", nlohmann::json::object()},
          {"_meta",
           {{"io.modelcontextprotocol/protocolVersion", "2026-07-28"},
            {"io.modelcontextprotocol/clientInfo", {{"name", "elinker-test"}, {"version", "1"}}},
            {"io.modelcontextprotocol/clientCapabilities", nlohmann::json::object()}}}}}};
    return Post(port, body.dump(),
                "MCP-Protocol-Version: 2026-07-28\r\nMcp-Method: tools/call\r\nMcp-Name: " + name + "\r\n");
}
