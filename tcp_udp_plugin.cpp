// tcp_udp_plugin.cpp: CE 插件，提供 TCP/UDP 收发包的 Lua API
#include "pch.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <string>
#include <mutex>
#include "cepluginsdk.h"
#include <thread>
#include <atomic>
#include <deque>

#pragma comment(lib, "Ws2_32.lib")

static ExportedFunctions Exported; // 从 CE 传入的导出函数表
static bool g_wsa_inited = false;
static std::mutex g_net_mtx;
static SOCKET g_tcp = INVALID_SOCKET;
static SOCKET g_udp = INVALID_SOCKET;
static int g_plugin_id = -1;
static int g_udp_family = AF_UNSPEC;

// 异步接收状态
static std::thread g_tcp_rx_thread;
static std::atomic<bool> g_tcp_rx_running(false);
static std::mutex g_tcp_rx_q_mtx;
static std::deque<std::string> g_tcp_rx_q;

static std::thread g_udp_rx_thread;
static std::atomic<bool> g_udp_rx_running(false);
static std::mutex g_udp_rx_q_mtx;
struct UdpPacket { std::string data; std::string ip; int port; };
static std::deque<UdpPacket> g_udp_rx_q;

static bool net_init()
{
    if (!g_wsa_inited)
    {
        WSADATA wsaData;
        int r = WSAStartup(MAKEWORD(2, 2), &wsaData);
        g_wsa_inited = (r == 0);
    }
    return g_wsa_inited;
}

static void net_close_socket(SOCKET &s)
{
    if (s != INVALID_SOCKET)
    {
        shutdown(s, SD_BOTH);
        closesocket(s);
        s = INVALID_SOCKET;
    }
}

// TCP
static bool tcp_connect(const char* host, int port)
{
    if (!net_init()) return false;
    std::lock_guard<std::mutex> lock(g_net_mtx);
    net_close_socket(g_tcp);

    addrinfo hints{}; hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_STREAM; hints.ai_protocol = IPPROTO_TCP;
    addrinfo* result = nullptr;
    char portstr[32]; sprintf_s(portstr, "%d", port);
    if (getaddrinfo(host, portstr, &hints, &result) != 0) return false;

    SOCKET s = INVALID_SOCKET;
    for (addrinfo* p = result; p; p = p->ai_next)
    {
        s = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (s == INVALID_SOCKET) continue;
        if (connect(s, p->ai_addr, (int)p->ai_addrlen) == 0)
        {
            g_tcp = s;
            // 低延迟：禁用 Nagle 算法，减少小包延迟
            int flag = 1; setsockopt(g_tcp, IPPROTO_TCP, TCP_NODELAY, (const char*)&flag, sizeof(flag));
            freeaddrinfo(result);
            return true;
        }
        closesocket(s);
        s = INVALID_SOCKET;
    }
    freeaddrinfo(result);
    return false;
}

static int tcp_send(const char* data, int len)
{
    std::lock_guard<std::mutex> lock(g_net_mtx);
    if (g_tcp == INVALID_SOCKET) return -1;
    int sent = send(g_tcp, data, len, 0);
    return sent;
}

static std::string tcp_recv(int maxlen, int timeout_ms)
{
    std::lock_guard<std::mutex> lock(g_net_mtx);
    std::string out;
    if (g_tcp == INVALID_SOCKET) return out;

    fd_set rfds; FD_ZERO(&rfds); FD_SET(g_tcp, &rfds);
    timeval tv{}; tv.tv_sec = timeout_ms / 1000; tv.tv_usec = (timeout_ms % 1000) * 1000;
    int rv = select(0, &rfds, nullptr, nullptr, &tv);
    if (rv <= 0) return out;

    out.resize((size_t)maxlen);
    int r = recv(g_tcp, &out[0], maxlen, 0);
    if (r <= 0) { out.clear(); return out; }
    out.resize((size_t)r);
    return out;
}

static void tcp_close()
{
    std::lock_guard<std::mutex> lock(g_net_mtx);
    net_close_socket(g_tcp);
}

// UDP
static bool udp_bind(const char* host, int port)
{
    if (!net_init()) return false;
    std::lock_guard<std::mutex> lock(g_net_mtx);
    net_close_socket(g_udp);

    // 依据 host 判定族：默认优先 IPv4，host 含 ':' 时认为是 IPv6
    int family = AF_INET;
    if (host && host[0])
    {
        if (strchr(host, ':')) family = AF_INET6;
    }

    addrinfo hints{}; hints.ai_family = family; hints.ai_socktype = SOCK_DGRAM; hints.ai_protocol = IPPROTO_UDP; hints.ai_flags = AI_PASSIVE;
    addrinfo* result = nullptr;
    char portstr[32]; sprintf_s(portstr, "%d", port);
    const char* query_host = (host && host[0]) ? host : nullptr; // 为空时由 AI_PASSIVE+family 选择 0.0.0.0 或 ::
    if (getaddrinfo(query_host, portstr, &hints, &result) != 0) return false;

    SOCKET s = INVALID_SOCKET;
    for (addrinfo* p = result; p; p = p->ai_next)
    {
        s = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (s == INVALID_SOCKET) continue;
        if (bind(s, p->ai_addr, (int)p->ai_addrlen) == 0)
        {
            g_udp = s;
            g_udp_family = p->ai_family;
            freeaddrinfo(result);
            return true;
        }
        closesocket(s);
        s = INVALID_SOCKET;
    }
    freeaddrinfo(result);
    return false;
}

static int udp_sendto(const char* host, int port, const char* data, int len)
{
    if (!net_init()) return -1;
    // 优先匹配绑定的套接字族，避免 IPv4 地址用 IPv6 套接字或反之导致 sendto 失败
    int family = (g_udp != INVALID_SOCKET) ? g_udp_family : AF_UNSPEC;

    addrinfo hints{}; hints.ai_family = family; hints.ai_socktype = SOCK_DGRAM; hints.ai_protocol = IPPROTO_UDP;
    addrinfo* result = nullptr;
    char portstr[32]; sprintf_s(portstr, "%d", port);
    if (getaddrinfo(host, portstr, &hints, &result) != 0) return -1;

    int sent = -1;
    {
        std::lock_guard<std::mutex> lock(g_net_mtx);
        SOCKET s = g_udp;
        bool useBound = (s != INVALID_SOCKET);
        if (!useBound)
        {
            s = socket(result->ai_family, result->ai_socktype, result->ai_protocol);
            if (s == INVALID_SOCKET) { freeaddrinfo(result); return -1; }
        }
        sent = sendto(s, data, len, 0, result->ai_addr, (int)result->ai_addrlen);
        if (!useBound)
        {
            closesocket(s);
        }
    }
    freeaddrinfo(result);
    return sent;
}

static std::string udp_recv(int maxlen, int timeout_ms, std::string* out_ip, int* out_port)
{
    std::lock_guard<std::mutex> lock(g_net_mtx);
    std::string out;
    if (g_udp == INVALID_SOCKET) return out;

    fd_set rfds; FD_ZERO(&rfds); FD_SET(g_udp, &rfds);
    timeval tv{}; tv.tv_sec = timeout_ms / 1000; tv.tv_usec = (timeout_ms % 1000) * 1000;
    int rv = select(0, &rfds, nullptr, nullptr, &tv);
    if (rv <= 0) return out;

    out.resize((size_t)maxlen);
    sockaddr_storage from{}; int fromlen = sizeof(from);
    int r = recvfrom(g_udp, &out[0], maxlen, 0, (sockaddr*)&from, &fromlen);
    if (r <= 0) { out.clear(); return out; }
    out.resize((size_t)r);

    char ipstr[64] = {0};
    if (from.ss_family == AF_INET)
    {
        sockaddr_in* sin = (sockaddr_in*)&from;
        inet_ntop(AF_INET, &sin->sin_addr, ipstr, sizeof(ipstr));
        if (out_port) *out_port = ntohs(sin->sin_port);
    }
    else if (from.ss_family == AF_INET6)
    {
        sockaddr_in6* sin6 = (sockaddr_in6*)&from;
        inet_ntop(AF_INET6, &sin6->sin6_addr, ipstr, sizeof(ipstr));
        if (out_port) *out_port = ntohs(sin6->sin6_port);
    }
    if (out_ip) *out_ip = ipstr;
    return out;
}

static void udp_close()
{
    std::lock_guard<std::mutex> lock(g_net_mtx);
    net_close_socket(g_udp);
}

// ===================== 异步接收线程 =====================
static void tcp_rx_loop()
{
    while (g_tcp_rx_running)
    {
        SOCKET s;
        {
            std::lock_guard<std::mutex> lock(g_net_mtx);
            s = g_tcp;
        }
        if (s == INVALID_SOCKET) { Sleep(10); continue; }
        fd_set rfds; FD_ZERO(&rfds); FD_SET(s, &rfds);
        timeval tv{}; tv.tv_sec = 0; tv.tv_usec = 10000; // 10ms 轮询
        int r = select(0, &rfds, nullptr, nullptr, &tv);
        if (r > 0 && FD_ISSET(s, &rfds))
        {
            char buf[8192];
            int b = recv(s, buf, (int)sizeof(buf), 0);
            if (b > 0)
            {
                std::lock_guard<std::mutex> qlk(g_tcp_rx_q_mtx);
                g_tcp_rx_q.emplace_back(buf, buf + b);
                if (g_tcp_rx_q.size() > 1024) g_tcp_rx_q.pop_front();
            }
            else if (b == 0)
            {
                Sleep(1);
            }
            else
            {
                int err = WSAGetLastError();
                if (err != WSAEWOULDBLOCK) Sleep(1);
            }
        }
        else
        {
            Sleep(1);
        }
    }
}

static void udp_rx_loop()
{
    while (g_udp_rx_running)
    {
        SOCKET s; int family;
        {
            std::lock_guard<std::mutex> lock(g_net_mtx);
            s = g_udp; family = g_udp_family;
        }
        if (s == INVALID_SOCKET) { Sleep(10); continue; }
        fd_set rfds; FD_ZERO(&rfds); FD_SET(s, &rfds);
        timeval tv{}; tv.tv_sec = 0; tv.tv_usec = 10000;
        int r = select(0, &rfds, nullptr, nullptr, &tv);
        if (r > 0 && FD_ISSET(s, &rfds))
        {
            char buf[8192];
            sockaddr_storage src{}; int srclen = sizeof(src);
            int b = recvfrom(s, buf, (int)sizeof(buf), 0, (sockaddr*)&src, &srclen);
            if (b > 0)
            {
                char ipstr[INET6_ADDRSTRLEN] = {0};
                int port = 0;
                if (src.ss_family == AF_INET)
                {
                    auto* si = (sockaddr_in*)&src;
                    inet_ntop(AF_INET, &si->sin_addr, ipstr, sizeof(ipstr));
                    port = ntohs(si->sin_port);
                }
                else if (src.ss_family == AF_INET6)
                {
                    auto* si6 = (sockaddr_in6*)&src;
                    inet_ntop(AF_INET6, &si6->sin6_addr, ipstr, sizeof(ipstr));
                    port = ntohs(si6->sin6_port);
                }
                UdpPacket pkt{ std::string(buf, buf + b), std::string(ipstr), port };
                std::lock_guard<std::mutex> qlk(g_udp_rx_q_mtx);
                g_udp_rx_q.emplace_back(std::move(pkt));
                if (g_udp_rx_q.size() > 1024) g_udp_rx_q.pop_front();
            }
        }
        else
        {
            Sleep(1);
        }
    }
}

// ----------------------- Lua 绑定 -----------------------
extern "C" {

static int lua_TCPConnect(lua_State* L)
{
    const char* host = luaL_checkstring(L, 1);
    int port = (int)luaL_checkinteger(L, 2);
    bool ok = tcp_connect(host, port);
    lua_pushboolean(L, ok);
    return 1;
}

static int lua_TCPSend(lua_State* L)
{
    size_t len = 0; const char* data = luaL_checklstring(L, 1, &len);
    int sent = tcp_send(data, (int)len);
    lua_pushinteger(L, sent);
    return 1;
}

static int lua_TCPRecv(lua_State* L)
{
    int maxlen = (int)luaL_optinteger(L, 1, 4096);
    int timeout_ms = (int)luaL_optinteger(L, 2, 1000);
    std::string r = tcp_recv(maxlen, timeout_ms);
    lua_pushlstring(L, r.data(), (size_t)r.size());
    return 1;
}

static int lua_TCPClose(lua_State* L)
{
    tcp_close();
    return 0;
}

// 异步/非阻塞 TCP Lua API
static int lua_TCPStartRecv(lua_State* L)
{
    if (g_tcp_rx_running) { lua_pushboolean(L, TRUE); return 1; }
    g_tcp_rx_running = true;
    try { g_tcp_rx_thread = std::thread(tcp_rx_loop); }
    catch (...) { g_tcp_rx_running = false; lua_pushboolean(L, FALSE); return 1; }
    lua_pushboolean(L, TRUE); return 1;
}

static int lua_TCPStopRecv(lua_State* L)
{
    if (g_tcp_rx_running) { g_tcp_rx_running = false; if (g_tcp_rx_thread.joinable()) g_tcp_rx_thread.join(); }
    lua_pushboolean(L, TRUE); return 1;
}

static int lua_TCPRecvNonblocking(lua_State* L)
{
    int maxlen = (int)luaL_optinteger(L, 1, 4096);
    std::string out;
    {
        std::lock_guard<std::mutex> qlk(g_tcp_rx_q_mtx);
        if (!g_tcp_rx_q.empty()) { out = std::move(g_tcp_rx_q.front()); g_tcp_rx_q.pop_front(); }
    }
    if ((int)out.size() > maxlen) out.resize(maxlen);
    lua_pushlstring(L, out.data(), (size_t)out.size());
    return 1;
}

static int lua_TCPSetNoDelay(lua_State* L)
{
    int enable = lua_toboolean(L, 1);
    std::lock_guard<std::mutex> lock(g_net_mtx);
    if (g_tcp == INVALID_SOCKET) { lua_pushboolean(L, FALSE); return 1; }
    int flag = enable ? 1 : 0;
    setsockopt(g_tcp, IPPROTO_TCP, TCP_NODELAY, (const char*)&flag, sizeof(flag));
    lua_pushboolean(L, TRUE); return 1;
}

static int lua_UDPSend(lua_State* L)
{
    const char* host = luaL_checkstring(L, 1);
    int port = (int)luaL_checkinteger(L, 2);
    size_t len = 0; const char* data = luaL_checklstring(L, 3, &len);
    int sent = udp_sendto(host, port, data, (int)len);
    lua_pushinteger(L, sent);
    return 1;
}

static int lua_UDPBind(lua_State* L)
{
    const char* host = luaL_optstring(L, 1, "");
    int port = (int)luaL_checkinteger(L, 2);
    bool ok = udp_bind(host, port);
    lua_pushboolean(L, ok);
    return 1;
}

static int lua_UDPRecv(lua_State* L)
{
    int maxlen = (int)luaL_optinteger(L, 1, 4096);
    int timeout_ms = (int)luaL_optinteger(L, 2, 1000);
    std::string ip; int port = 0;
    std::string r = udp_recv(maxlen, timeout_ms, &ip, &port);
    lua_pushlstring(L, r.data(), (size_t)r.size()); // 返回数据
    lua_pushstring(L, ip.c_str());                 // 远端IP
    lua_pushinteger(L, port);                      // 远端端口
    return 3;
}

static int lua_UDPClose(lua_State* L)
{
    udp_close();
    return 0;
}

// 异步/非阻塞 UDP Lua API
static int lua_UDPStartRecv(lua_State* L)
{
    if (g_udp_rx_running) { lua_pushboolean(L, TRUE); return 1; }
    g_udp_rx_running = true;
    try { g_udp_rx_thread = std::thread(udp_rx_loop); }
    catch (...) { g_udp_rx_running = false; lua_pushboolean(L, FALSE); return 1; }
    lua_pushboolean(L, TRUE); return 1;
}

static int lua_UDPStopRecv(lua_State* L)
{
    if (g_udp_rx_running) { g_udp_rx_running = false; if (g_udp_rx_thread.joinable()) g_udp_rx_thread.join(); }
    lua_pushboolean(L, TRUE); return 1;
}

static int lua_UDPRecvNonblocking(lua_State* L)
{
    int maxlen = (int)luaL_optinteger(L, 1, 4096);
    std::string out; std::string ip; int port = 0;
    {
        std::lock_guard<std::mutex> qlk(g_udp_rx_q_mtx);
        if (!g_udp_rx_q.empty())
        {
            const UdpPacket& pkt = g_udp_rx_q.front();
            out = pkt.data; ip = pkt.ip; port = pkt.port;
            g_udp_rx_q.pop_front();
        }
    }
    if ((int)out.size() > maxlen) out.resize(maxlen);
    lua_pushlstring(L, out.data(), (size_t)out.size());
    if (!ip.empty()) lua_pushstring(L, ip.c_str()); else lua_pushnil(L);
    lua_pushinteger(L, port);
    return 3;
}

}

// ----------------------- CE 插件入口 -----------------------
BOOL __stdcall CEPlugin_GetVersion(PPluginVersion pv , int sizeofpluginversion)
{
    pv->version = CESDK_VERSION;
    pv->pluginname = (char*)"TCP/UDP Network Plugin (Lua API)";
    return TRUE;
}

BOOL __stdcall CEPlugin_InitializePlugin(PExportedFunctions ef , int pluginid)
{
    g_plugin_id = pluginid;
    Exported = *ef;
    if (Exported.sizeofExportedFunctions != sizeof(Exported))
        return FALSE;

    net_init();

    lua_State* L = ef->GetLuaState();
    lua_register(L, "pluginTCPConnect", lua_TCPConnect);
    lua_register(L, "pluginTCPSend", lua_TCPSend);
    lua_register(L, "pluginTCPRecv", lua_TCPRecv);
    lua_register(L, "pluginTCPClose", lua_TCPClose);

    // 新增异步/非阻塞 TCP API
    lua_register(L, "pluginTCPStartRecv", lua_TCPStartRecv);
    lua_register(L, "pluginTCPStopRecv", lua_TCPStopRecv);
    lua_register(L, "pluginTCPRecvNonblocking", lua_TCPRecvNonblocking);
    lua_register(L, "pluginTCPSetNoDelay", lua_TCPSetNoDelay);

    lua_register(L, "pluginUDPSend", lua_UDPSend);
    lua_register(L, "pluginUDPBind", lua_UDPBind);
    lua_register(L, "pluginUDPRecv", lua_UDPRecv);
    lua_register(L, "pluginUDPClose", lua_UDPClose);

    // 新增异步/非阻塞 UDP API
    lua_register(L, "pluginUDPStartRecv", lua_UDPStartRecv);
    lua_register(L, "pluginUDPStopRecv", lua_UDPStopRecv);
    lua_register(L, "pluginUDPRecvNonblocking", lua_UDPRecvNonblocking);

    Exported.ShowMessage((char*)"TCP/UDP 网络插件已启用 (Lua: pluginTCP*, pluginUDP*)");
    return TRUE;
}

BOOL __stdcall CEPlugin_DisablePlugin(void)
{
    // 停止异步线程
    if (g_tcp_rx_running) { g_tcp_rx_running = false; if (g_tcp_rx_thread.joinable()) g_tcp_rx_thread.join(); }
    if (g_udp_rx_running) { g_udp_rx_running = false; if (g_udp_rx_thread.joinable()) g_udp_rx_thread.join(); }

    tcp_close();
    udp_close();
    if (g_wsa_inited)
    {
        WSACleanup();
        g_wsa_inited = false;
    }
    return TRUE;
}
