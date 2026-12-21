// easytun - multi-stream TCP forwarder over a PL27A1 host-to-host USB cable.
// One binary, several roles:
//   easytun client -L <lport>:<rhost>:<rport> [-L ...]       (workstation)
//   easytun server [--allow <host>:<port>]... [--allow-any]  (target side)
//   easytun service install|uninstall|start|stop [server opts]  (run server in session 0)
// Example (RDP to the Windows VM, cable passed through to the guest):
//   VM:          easytun server --allow 127.0.0.1:3389
//   workstation: easytun client --bind 127.0.0.2 -L 3389:127.0.0.1:3389
//   then:        mstsc /v:127.0.0.2:3389
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include "device.h"
#include "mux.h"
#include "driver.h"
#include "wintun.h"
#include <string>
#include <vector>
#include <map>
#include <deque>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <memory>
#include <chrono>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cstdlib>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "advapi32.lib")

using mux::Type;

static const size_t kDownCap  = 4u * 1024 * 1024; // per-stream cable->socket backlog
static const int    kChunk    = 16384;            // socket read size

// ---- globals ---------------------------------------------------------------
static std::atomic<bool>  g_run{true};
static MuxChannel*        g_ch = nullptr;
static std::atomic<uint32_t> g_nextId{1};

struct Stream {
    uint32_t id = 0;
    SOCKET   sock = INVALID_SOCKET;
    std::atomic<bool> dead{false};
    // cable -> socket queue
    std::mutex m;
    std::condition_variable cv;
    std::deque<std::vector<uint8_t>> q;
    size_t qbytes = 0;
    bool   eof = false;
    // open handshake (client side)
    std::mutex am;
    std::condition_variable acv;
    int ack = 0; // 0 pending, 1 ok, 2 fail
    ~Stream() { if (sock != INVALID_SOCKET) closesocket(sock); }
};
using StreamPtr = std::shared_ptr<Stream>;

static std::mutex g_sm;
static std::map<uint32_t, StreamPtr> g_streams;

static StreamPtr findStream(uint32_t id) {
    std::lock_guard<std::mutex> lk(g_sm);
    auto it = g_streams.find(id);
    return it == g_streams.end() ? nullptr : it->second;
}
static void insertStream(const StreamPtr& s) {
    std::lock_guard<std::mutex> lk(g_sm);
    g_streams[s->id] = s;
}

static void logf(const wchar_t* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vfwprintf(stderr, fmt, ap); va_end(ap);
    fputwc(L'\n', stderr);
}

// Remove from table, tell peer, let downstream flush then half-close.
static void teardown(uint32_t id, bool sendClose) {
    StreamPtr s;
    {
        std::lock_guard<std::mutex> lk(g_sm);
        auto it = g_streams.find(id);
        if (it == g_streams.end()) return;
        s = it->second;
        g_streams.erase(it);
    }
    if (sendClose) { std::wstring e; g_ch->send(Type::Close, id, nullptr, 0, &e); }
    { std::lock_guard<std::mutex> lk(s->m); s->eof = true; }
    shutdown(s->sock, SD_RECEIVE);
    s->cv.notify_all();
}

static void globalStop() {
    g_run = false;
    std::lock_guard<std::mutex> lk(g_sm);
    for (auto& kv : g_streams) {
        auto& s = kv.second;
        { std::lock_guard<std::mutex> l2(s->m); s->dead = true; }
        shutdown(s->sock, SD_BOTH);
        s->cv.notify_all();
    }
    g_streams.clear();
}

static void pushDown(const StreamPtr& s, std::vector<uint8_t>&& pl) {
    std::unique_lock<std::mutex> lk(s->m);
    s->cv.wait(lk, [&] { return s->dead || s->qbytes <= kDownCap; });
    if (s->dead) return;
    s->qbytes += pl.size();
    s->q.push_back(std::move(pl));
    lk.unlock();
    s->cv.notify_all();
}

// socket -> cable
static void pumpUp(StreamPtr s) {
    std::vector<uint8_t> buf(kChunk);
    std::wstring e;
    for (;;) {
        int n = ::recv(s->sock, (char*)buf.data(), (int)buf.size(), 0);
        if (n <= 0) { teardown(s->id, true); return; }
        if (!g_ch->send(Type::Data, s->id, buf.data(), (uint32_t)n, &e)) {
            logf(L"[cable tx] %s", e.c_str());
            globalStop();
            return;
        }
    }
}

// cable -> socket
static void pumpDown(StreamPtr s) {
    for (;;) {
        std::vector<uint8_t> d;
        {
            std::unique_lock<std::mutex> lk(s->m);
            s->cv.wait(lk, [&] { return s->dead || !s->q.empty() || s->eof; });
            if (s->dead) return;
            if (s->q.empty()) {
                if (s->eof) { shutdown(s->sock, SD_SEND); return; }
                continue;
            }
            d = std::move(s->q.front());
            s->q.pop_front();
            s->qbytes -= d.size();
        }
        s->cv.notify_all();
        size_t off = 0;
        while (off < d.size()) {
            int w = ::send(s->sock, (char*)d.data() + off, (int)(d.size() - off), 0);
            if (w <= 0) { teardown(s->id, true); return; }
            off += (size_t)w;
        }
    }
}

static void startPumps(StreamPtr s) {
    std::thread(pumpUp, s).detach();
    std::thread(pumpDown, s).detach();
}

// ---- open payload ----------------------------------------------------------
static std::vector<uint8_t> encodeOpen(const std::string& host, uint16_t port) {
    std::vector<uint8_t> v;
    v.push_back((uint8_t)(port & 0xFF));
    v.push_back((uint8_t)(port >> 8));
    v.insert(v.end(), host.begin(), host.end());
    return v;
}
static bool decodeOpen(const std::vector<uint8_t>& pl, std::string& host, uint16_t& port) {
    if (pl.size() < 2) return false;
    port = (uint16_t)(pl[0] | (pl[1] << 8));
    host.assign(pl.begin() + 2, pl.end());
    return !host.empty();
}

// ---- TCP helper ------------------------------------------------------------
static SOCKET tcpConnect(const std::string& host, uint16_t port) {
    addrinfo hints{}; hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_STREAM;
    char portstr[16]; sprintf_s(portstr, "%u", port);
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), portstr, &hints, &res) != 0) return INVALID_SOCKET;
    SOCKET s = INVALID_SOCKET;
    for (addrinfo* ai = res; ai; ai = ai->ai_next) {
        s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == INVALID_SOCKET) continue;
        if (connect(s, ai->ai_addr, (int)ai->ai_addrlen) == 0) break;
        closesocket(s); s = INVALID_SOCKET;
    }
    freeaddrinfo(res);
    return s;
}

// ============================================================================
// Reader thread (shared); role controls Open/OpenAck handling.
// ============================================================================
enum class Role { Client, Server };

struct Allow { std::string host; uint16_t port; };
static std::vector<Allow> g_allow;
static bool g_allowAny = false;

static bool allowed(const std::string& host, uint16_t port) {
    if (g_allowAny) return true;
    for (auto& a : g_allow)
        if (a.port == port && _stricmp(a.host.c_str(), host.c_str()) == 0) return true;
    return false;
}

static void onOpen(uint32_t id, const std::vector<uint8_t>& pl) {
    std::string host; uint16_t port;
    std::wstring e;
    if (!decodeOpen(pl, host, port) || !allowed(host, port)) {
        uint8_t st = 0; g_ch->send(Type::OpenAck, id, &st, 1, &e);
        logf(L"[server] reject stream %u (%S:%u)", id, host.c_str(), port);
        return;
    }
    SOCKET c = tcpConnect(host, port);
    if (c == INVALID_SOCKET) {
        uint8_t st = 0; g_ch->send(Type::OpenAck, id, &st, 1, &e);
        logf(L"[server] connect failed %S:%u (stream %u)", host.c_str(), port, id);
        return;
    }
    auto s = std::make_shared<Stream>();
    s->id = id; s->sock = c;
    insertStream(s);
    uint8_t st = 1; g_ch->send(Type::OpenAck, id, &st, 1, &e);
    logf(L"[server] open stream %u -> %S:%u", id, host.c_str(), port);
    startPumps(s);
}

static void readerLoop(Role role) {
    for (;;) {
        Type t; uint32_t id; std::vector<uint8_t> pl; std::wstring e;
        int r = g_ch->recv(&t, &id, &pl, 500, &e);
        if (r < 0) { logf(L"[cable rx] %s", e.c_str()); globalStop(); return; }
        if (r == 0) { if (!g_run) return; continue; }
        switch (t) {
            case Type::Open:
                if (role == Role::Server) onOpen(id, pl);
                break;
            case Type::OpenAck: {
                if (role != Role::Client) break;
                StreamPtr s = findStream(id);
                if (s) {
                    std::lock_guard<std::mutex> lk(s->am);
                    s->ack = (!pl.empty() && pl[0]) ? 1 : 2;
                    s->acv.notify_all();
                }
                break;
            }
            case Type::Data: {
                StreamPtr s = findStream(id);
                if (s) pushDown(s, std::move(pl));
                break;
            }
            case Type::Close: {
                StreamPtr s = findStream(id);
                if (s) {
                    { std::lock_guard<std::mutex> lk(s->m); s->eof = true; }
                    shutdown(s->sock, SD_RECEIVE);
                    s->cv.notify_all();
                    std::lock_guard<std::mutex> lk(g_sm);
                    g_streams.erase(id);
                }
                break;
            }
            case Type::Ping: g_ch->sendEmpty(Type::Pong, 0, &e); break;
            default: break;
        }
    }
}

// ---- device open -----------------------------------------------------------
struct DevOpts { uint16_t vid = 0x067B; std::vector<uint16_t> pids = {0x27A7, 0x27A1}; std::wstring path; };

static bool openDevice(UsbDevice& dev, const DevOpts& o) {
    std::wstring err, chosen;
    bool ok = o.path.empty() ? dev.openByVidPid(o.vid, o.pids, &chosen, &err)
                             : dev.open(o.path, &err);
    if (!ok) { logf(L"open failed: %s", err.c_str()); return false; }
    logf(L"[easytun] device open (%s)", o.path.empty() ? chosen.c_str() : o.path.c_str());
    return true;
}

// ---- server body (shared by console `server` and the Windows service) ------
static int runServer(const DevOpts& dev) {
    UsbDevice udev;
    if (!openDevice(udev, dev)) return 1;
    MuxChannel ch(udev);
    g_ch = &ch;
    std::wstring e;
    ch.sendEmpty(Type::Hello, 0, &e);
    if (g_allow.empty() && !g_allowAny) g_allow.push_back({ "127.0.0.1", 3389 });
    logf(L"[server] ready. %s", g_allowAny ? L"allow: ANY" : L"allow-list active");
    readerLoop(Role::Server); // blocks until g_run is cleared or the link dies
    g_ch = nullptr;
    return 0;
}

// ============================================================================
// l3 mode: a point-to-point layer-3 tunnel over the cable. A Wintun adapter on
// each host; every IP packet the OS routes into it is framed (Type::IpPacket)
// and sent over the cable, and packets from the cable are injected back into
// the stack. Unlike the TCP forwarder this carries *all* protocols/ports for a
// routed destination. The mux's drop-on-CRC is correct here: a damaged IP
// packet is simply dropped and TCP above it retransmits.
// ============================================================================
struct L3Opts {
    std::string              tunIp;   // this host's tunnel address
    std::string              peerIp;  // the other host's tunnel address
    int                      prefix = 24;
    int                      mtu    = 1400;
    std::vector<std::string> routes; // extra destinations to pull into the tunnel
};

// Fill role-dependent defaults for the point-to-point /24.
static void l3Defaults(bool server, L3Opts& o) {
    if (o.tunIp.empty())  o.tunIp  = server ? "10.77.0.2" : "10.77.0.1";
    if (o.peerIp.empty()) o.peerIp = server ? "10.77.0.1" : "10.77.0.2";
}

static void parseL3(int argc, wchar_t** argv, int start, L3Opts& o, DevOpts& dev) {
    for (int i = start; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--tun-ip" && i + 1 < argc)       o.tunIp  = wtoutf8(argv[++i]);
        else if (a == L"--peer-ip" && i + 1 < argc) o.peerIp = wtoutf8(argv[++i]);
        else if (a == L"--prefix" && i + 1 < argc)  o.prefix = (int)wcstoul(argv[++i], nullptr, 10);
        else if (a == L"--mtu" && i + 1 < argc)      o.mtu    = (int)wcstoul(argv[++i], nullptr, 10);
        else if (a == L"--route" && i + 1 < argc)    o.routes.push_back(wtoutf8(argv[++i]));
        else if (a == L"--vid" && i + 1 < argc)      dev.vid  = (uint16_t)wcstoul(argv[++i], nullptr, 16);
        else if (a == L"--pid" && i + 1 < argc)      dev.pids = { (uint16_t)wcstoul(argv[++i], nullptr, 16) };
        else if (a == L"--path" && i + 1 < argc)     dev.path = argv[++i];
    }
}

static int runL3(bool server, L3Opts o, const DevOpts& dev) {
    l3Defaults(server, o);

    Wintun wt;
    std::wstring e;
    if (!wt.load(&e))                               { logf(L"[l3] %s", e.c_str()); return 1; }
    if (!wt.create(L"EasyTun", &e))                 { logf(L"[l3] %s", e.c_str()); return 1; }
    if (!wt.setIp(o.tunIp, o.prefix, &e))           { logf(L"[l3] %s", e.c_str()); return 1; }
    wt.setMtu(o.mtu);
    for (auto& r : o.routes)
        if (!wt.addRoute(r, &e)) logf(L"[l3] route %S: %s", r.c_str(), e.c_str());
    if (!wt.start(&e))                              { logf(L"[l3] %s", e.c_str()); return 1; }

    UsbDevice udev;
    if (!openDevice(udev, dev)) return 1;
    MuxChannel ch(udev);
    g_ch = &ch;
    ch.sendEmpty(Type::Hello, 0, &e);
    logf(L"[l3] %s up: this=%S/%d peer=%S mtu=%d%s", server ? L"server" : L"client",
         o.tunIp.c_str(), o.prefix, o.peerIp.c_str(), o.mtu,
         o.routes.empty() ? L"" : L" (+routes)");

    // OS -> cable: drain the Wintun ring on each wake, frame each packet.
    std::thread up([&] {
        std::wstring eu;
        HANDLE ev = wt.readEvent();
        while (g_run) {
            DWORD sz = 0;
            BYTE* p = wt.receive(&sz);
            if (p) {
                bool ok = g_ch->send(Type::IpPacket, 0, p, sz, &eu);
                wt.release(p);
                if (!ok) { logf(L"[cable tx] %s", eu.c_str()); globalStop(); return; }
            } else if (GetLastError() == ERROR_NO_MORE_ITEMS) {
                WaitForSingleObject(ev, 200); // ring empty; wait (bounded, so g_run is seen)
            } else {
                globalStop(); return;
            }
        }
    });

    // cable -> OS: inject each IP packet into the stack.
    for (;;) {
        Type t; uint32_t id; std::vector<uint8_t> pl; std::wstring er;
        int r = g_ch->recv(&t, &id, &pl, 500, &er);
        if (r < 0) { logf(L"[cable rx] %s", er.c_str()); globalStop(); break; }
        if (r == 0) { if (!g_run) break; continue; }
        if (t == Type::IpPacket && !pl.empty()) {
            if (BYTE* out = wt.allocate((DWORD)pl.size())) {
                memcpy(out, pl.data(), pl.size());
                wt.sendPkt(out);
            }
        } else if (t == Type::Ping) {
            g_ch->sendEmpty(Type::Pong, 0, &er);
        }
    }

    g_run = false;
    if (up.joinable()) up.join();
    g_ch = nullptr;
    return 0;
}

// ---- client: local listeners ----------------------------------------------
struct Fwd { uint16_t lport; std::string rhost; uint16_t rport; };
static std::vector<SOCKET> g_listeners;
static std::string g_bindAddr = "127.0.0.1"; // mstsc refuses /v:127.0.0.1 (own console); use 127.0.0.2 for RDP

static void listenLoop(Fwd f) {
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) { logf(L"socket() failed"); return; }
    BOOL yes = TRUE; setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (char*)&yes, sizeof(yes));
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(f.lport);
    if (InetPtonA(AF_INET, g_bindAddr.c_str(), &a.sin_addr) != 1) {
        logf(L"bad --bind address '%S'", g_bindAddr.c_str()); closesocket(ls); return;
    }
    if (bind(ls, (sockaddr*)&a, sizeof(a)) != 0 || listen(ls, SOMAXCONN) != 0) {
        logf(L"bind/listen on %S:%u failed (%d)", g_bindAddr.c_str(), f.lport, WSAGetLastError());
        closesocket(ls); return;
    }
    { std::lock_guard<std::mutex> lk(g_sm); g_listeners.push_back(ls); }
    logf(L"[client] listening %S:%u -> %S:%u", g_bindAddr.c_str(), f.lport, f.rhost.c_str(), f.rport);

    for (;;) {
        SOCKET c = accept(ls, nullptr, nullptr);
        if (c == INVALID_SOCKET) { if (!g_run) return; continue; }

        auto s = std::make_shared<Stream>();
        s->id = g_nextId.fetch_add(1);
        s->sock = c;
        insertStream(s);

        std::wstring e;
        auto op = encodeOpen(f.rhost, f.rport);
        if (!g_ch->send(Type::Open, s->id, op.data(), (uint32_t)op.size(), &e)) {
            logf(L"[cable tx] %s", e.c_str()); globalStop(); return;
        }
        // Wait for the far side to connect before pumping (RDP client speaks first).
        {
            std::unique_lock<std::mutex> lk(s->am);
            if (!s->acv.wait_for(lk, std::chrono::seconds(10), [&] { return s->ack != 0; })) {
                lk.unlock(); logf(L"[client] stream %u open timeout", s->id); teardown(s->id, true); continue;
            }
        }
        if (s->ack != 1) { logf(L"[client] stream %u refused by server", s->id); teardown(s->id, false); continue; }
        logf(L"[client] stream %u up", s->id);
        startPumps(s);
    }
}

// ---- CLI -------------------------------------------------------------------
static bool parseFwd(const std::wstring& w, Fwd& f) {
    std::string s = wtoutf8(w);
    size_t c1 = s.find(':'), c2 = s.rfind(':');
    if (c1 == std::string::npos || c1 == c2) return false;
    f.lport = (uint16_t)strtoul(s.substr(0, c1).c_str(), nullptr, 10);
    f.rhost = s.substr(c1 + 1, c2 - c1 - 1);
    f.rport = (uint16_t)strtoul(s.substr(c2 + 1).c_str(), nullptr, 10);
    return f.lport && f.rport && !f.rhost.empty();
}

// Parse server-side options (device + allow-list) starting at argv[start].
static void parseServerOpts(int argc, wchar_t** argv, int start, DevOpts& dev) {
    for (int i = start; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--vid" && i + 1 < argc)       dev.vid = (uint16_t)wcstoul(argv[++i], nullptr, 16);
        else if (a == L"--pid" && i + 1 < argc)  dev.pids = { (uint16_t)wcstoul(argv[++i], nullptr, 16) };
        else if (a == L"--path" && i + 1 < argc) dev.path = argv[++i];
        else if (a == L"--allow-any")            g_allowAny = true;
        else if (a == L"--allow" && i + 1 < argc) {
            std::string s = wtoutf8(argv[++i]); size_t c = s.rfind(':');
            if (c != std::string::npos) g_allow.push_back({ s.substr(0, c), (uint16_t)strtoul(s.substr(c + 1).c_str(), nullptr, 10) });
        }
    }
}

// ============================================================================
// Windows service: runs `server` in session 0 so it survives sign-out.
//   EasyTun service install [server opts]   (LocalSystem, demand-start)
//   EasyTun service start | stop | uninstall
//   EasyTun service run [server opts]        (SCM entry point; not run by hand)
// ============================================================================
static const wchar_t* kSvcName = L"EasyTunServer";
static const wchar_t* kSvcDisp = L"EasyTun USB RDP Bridge";

static SERVICE_STATUS_HANDLE g_ssh = nullptr;
static SERVICE_STATUS        g_ss{};
static DevOpts               g_svcDev;
static bool                  g_svcL3 = false; // service hosts the l3 tunnel, not the TCP forwarder
static L3Opts                g_svcL3Opts;

static void svcReport(DWORD state, DWORD waitHint = 0) {
    static DWORD cp = 1;
    g_ss.dwServiceType  = SERVICE_WIN32_OWN_PROCESS;
    g_ss.dwCurrentState = state;
    g_ss.dwControlsAccepted =
        (state == SERVICE_START_PENDING) ? 0 : (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN);
    g_ss.dwWin32ExitCode = 0;
    g_ss.dwWaitHint      = waitHint;
    g_ss.dwCheckPoint    = (state == SERVICE_RUNNING || state == SERVICE_STOPPED) ? 0 : cp++;
    if (g_ssh) SetServiceStatus(g_ssh, &g_ss);
}

static DWORD WINAPI svcHandler(DWORD ctrl, DWORD, LPVOID, LPVOID) {
    switch (ctrl) {
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
            svcReport(SERVICE_STOP_PENDING, 3000);
            globalStop();           // clears g_run; readerLoop exits within one recv timeout
            return NO_ERROR;
        case SERVICE_CONTROL_INTERROGATE:
            return NO_ERROR;
        default:
            return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

static VOID WINAPI svcMain(DWORD, LPWSTR*) {
    g_ssh = RegisterServiceCtrlHandlerExW(kSvcName, svcHandler, nullptr);
    if (!g_ssh) return;
    svcReport(SERVICE_START_PENDING, 3000);

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { svcReport(SERVICE_STOPPED); return; }

    if (g_svcL3) {                  // layer-3 tunnel in session 0
        svcReport(SERVICE_RUNNING);
        runL3(true, g_svcL3Opts, g_svcDev); // blocks until stop; opens its own device
        WSACleanup();
        svcReport(SERVICE_STOPPED);
        return;
    }

    UsbDevice udev;
    if (!openDevice(udev, g_svcDev)) { WSACleanup(); svcReport(SERVICE_STOPPED); return; }
    MuxChannel ch(udev);
    g_ch = &ch;
    std::wstring e;
    ch.sendEmpty(Type::Hello, 0, &e);
    if (g_allow.empty() && !g_allowAny) g_allow.push_back({ "127.0.0.1", 3389 });

    svcReport(SERVICE_RUNNING);
    readerLoop(Role::Server);       // blocks until stop
    g_ch = nullptr;
    WSACleanup();
    svcReport(SERVICE_STOPPED);
}

// Quote an argument for a service command line if it contains spaces.
static std::wstring quoteArg(const std::wstring& a) {
    if (a.find(L' ') == std::wstring::npos) return a;
    return L"\"" + a + L"\"";
}

static int svcInstall(int argc, wchar_t** argv) {
    wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring bin = L"\"" + std::wstring(exe) + L"\" service run";
    for (int i = 3; i < argc; ++i) bin += L" " + quoteArg(argv[i]); // forward server opts

    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE);
    if (!scm) { logf(L"OpenSCManager failed (%lu) - run elevated", GetLastError()); return 1; }
    SC_HANDLE svc = CreateServiceW(scm, kSvcName, kSvcDisp, SERVICE_ALL_ACCESS,
        SERVICE_WIN32_OWN_PROCESS, SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL,
        bin.c_str(), nullptr, nullptr, nullptr, nullptr /*LocalSystem*/, nullptr);
    if (!svc) {
        DWORD e = GetLastError();
        if (e == ERROR_SERVICE_EXISTS) logf(L"service '%s' already exists; uninstall first", kSvcName);
        else logf(L"CreateService failed (%lu)", e);
        CloseServiceHandle(scm); return 1;
    }
    logf(L"installed '%s' (LocalSystem, demand-start):\n  %s", kSvcName, bin.c_str());
    logf(L"start it with: EasyTun service start");
    CloseServiceHandle(svc); CloseServiceHandle(scm);
    return 0;
}

static int svcUninstall() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) { logf(L"OpenSCManager failed (%lu) - run elevated", GetLastError()); return 1; }
    SC_HANDLE svc = OpenServiceW(scm, kSvcName, SERVICE_STOP | DELETE | SERVICE_QUERY_STATUS);
    if (!svc) { logf(L"service '%s' not installed", kSvcName); CloseServiceHandle(scm); return 0; }
    SERVICE_STATUS st{};
    ControlService(svc, SERVICE_CONTROL_STOP, &st);   // best-effort stop first
    if (!DeleteService(svc)) logf(L"DeleteService failed (%lu)", GetLastError());
    else                     logf(L"removed '%s'", kSvcName);
    CloseServiceHandle(svc); CloseServiceHandle(scm);
    return 0;
}

static int svcControl(bool start) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) { logf(L"OpenSCManager failed (%lu) - run elevated", GetLastError()); return 1; }
    SC_HANDLE svc = OpenServiceW(scm, kSvcName, SERVICE_START | SERVICE_STOP | SERVICE_QUERY_STATUS);
    if (!svc) { logf(L"service '%s' not installed", kSvcName); CloseServiceHandle(scm); return 1; }
    int rc = 0;
    if (start) {
        if (!StartServiceW(svc, 0, nullptr)) {
            DWORD e = GetLastError();
            if (e == ERROR_SERVICE_ALREADY_RUNNING) logf(L"'%s' already running", kSvcName);
            else { logf(L"StartService failed (%lu)", e); rc = 1; }
        } else logf(L"'%s' started", kSvcName);
    } else {
        SERVICE_STATUS st{};
        if (!ControlService(svc, SERVICE_CONTROL_STOP, &st)) { logf(L"stop failed (%lu)", GetLastError()); rc = 1; }
        else logf(L"'%s' stopping", kSvcName);
    }
    CloseServiceHandle(svc); CloseServiceHandle(scm);
    return rc;
}

static int serviceCli(int argc, wchar_t** argv) {
    std::wstring sub = argc >= 3 ? argv[2] : L"";

    if (sub == L"run") { // SCM entry point
        for (int i = 3; i < argc; ++i) if (std::wstring(argv[i]) == L"--l3") g_svcL3 = true;
        if (g_svcL3) parseL3(argc, argv, 3, g_svcL3Opts, g_svcDev);
        else         parseServerOpts(argc, argv, 3, g_svcDev);
        SERVICE_TABLE_ENTRYW ste[] = {
            { (LPWSTR)kSvcName, (LPSERVICE_MAIN_FUNCTIONW)svcMain },
            { nullptr, nullptr }
        };
        if (!StartServiceCtrlDispatcherW(ste)) {
            logf(L"not started by the SCM (%lu) - use 'service start', not 'service run'", GetLastError());
            return 1;
        }
        return 0;
    }

    // install/uninstall/start/stop need admin; self-elevate, preserving args.
    if (sub == L"install" || sub == L"uninstall" || sub == L"start" || sub == L"stop") {
        if (!drv::isElevated()) {
            std::wstring args;
            for (int i = 1; i < argc; ++i) { if (i > 1) args += L" "; args += quoteArg(argv[i]); }
            return drv::relaunchElevated(args.c_str());
        }
        if (sub == L"install")   return svcInstall(argc, argv);
        if (sub == L"uninstall") return svcUninstall();
        return svcControl(sub == L"start");
    }

    logf(L"usage: EasyTun service install [server opts] | uninstall | start | stop");
    return 1;
}

static void usage() {
    wprintf(L"EasyTun - multi-stream TCP forwarder over the PL27A1 USB cable.\n\n"
            L"Usage:\n"
            L"  EasyTun list\n"
            L"  EasyTun server [--allow host:port]... [--allow-any] [devopts]\n"
            L"  EasyTun client [--bind ADDR] -L lport:rhost:rport [-L ...] [devopts]\n"
            L"  EasyTun l3 client|server [--route CIDR]... [--tun-ip A] [--peer-ip B] [--mtu M] [devopts]\n"
            L"  EasyTun service install [--allow host:port]... [devopts] | start | stop | uninstall\n"
            L"  EasyTun service install --l3 [--route CIDR]... [l3 opts]  (l3 server in session 0)\n"
            L"  EasyTun install [--mi N] | uninstall\n\n"
            L"  --bind ADDR   client listen address (default 127.0.0.1; use 127.0.0.2\n"
            L"                for RDP, since mstsc refuses /v:127.0.0.1)\n"
            L"  devopts:  --vid HHHH  --pid HHHH  --path <devicepath>\n"
            L"            (default VID 067B, PID 27A7/27A1)\n"
            L"  l3            layer-3 tunnel: carries ALL protocols/ports for a routed\n"
            L"                destination over the cable (needs wintun.dll beside the exe,\n"
            L"                and admin). Default link 10.77.0.1 (client) <-> 10.77.0.2\n"
            L"                (server); reach the target directly at its tunnel IP, or pull\n"
            L"                other destinations in with --route <CIDR>.\n"
            L"  service       run the server as a LocalSystem service (session 0), so it\n"
            L"                keeps bridging after you sign out. Needs admin (self-elevates).\n"
            L"  install / uninstall   bind / unbind the WinUSB driver (self-signed, needs admin)\n\n"
            L"Example (RDP to the Windows VM, survives sign-out):\n"
            L"  (VM)          EasyTun service install --allow 127.0.0.1:3389\n"
            L"                EasyTun service start   (then sign out)\n"
            L"  (workstation) EasyTun client --bind 127.0.0.2 -L 3389:127.0.0.1:3389\n"
            L"  then:         mstsc /v:127.0.0.2:3389\n");
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) { usage(); return 1; }
    std::wstring mode = argv[1];

    // 'service' sub-commands must be checked before drv::handleCli, which scans
    // argv for "install"/"uninstall" tokens and would otherwise hijack
    // `service install` into the WinUSB driver self-install.
    if (mode == L"service") return serviceCli(argc, argv);

    if (mode == L"l3") {
        std::wstring role = argc >= 3 ? argv[2] : L"";
        if (role != L"client" && role != L"server") {
            logf(L"usage: EasyTun l3 client|server [--route CIDR]... [--tun-ip A] "
                 L"[--peer-ip B] [--prefix N] [--mtu M] [devopts]");
            return 1;
        }
        L3Opts o; DevOpts d;
        parseL3(argc, argv, 3, o, d);
        return runL3(role == L"server", o, d);
    }

    { int rc = drv::handleCli(argc, argv); if (rc != -2) return rc; }

    DevOpts dev;
    std::vector<Fwd> fwds;
    for (int i = 2; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--vid" && i + 1 < argc)       dev.vid = (uint16_t)wcstoul(argv[++i], nullptr, 16);
        else if (a == L"--pid" && i + 1 < argc)  dev.pids = { (uint16_t)wcstoul(argv[++i], nullptr, 16) };
        else if (a == L"--path" && i + 1 < argc) dev.path = argv[++i];
        else if (a == L"--allow-any")            g_allowAny = true;
        else if (a == L"--allow" && i + 1 < argc) {
            std::string s = wtoutf8(argv[++i]); size_t c = s.rfind(':');
            if (c != std::string::npos) g_allow.push_back({ s.substr(0, c), (uint16_t)strtoul(s.substr(c + 1).c_str(), nullptr, 10) });
        } else if ((a == L"-L" || a == L"--local") && i + 1 < argc) {
            Fwd f; if (parseFwd(argv[++i], f)) fwds.push_back(f); else { logf(L"bad -L spec"); return 1; }
        } else if (a == L"--bind" && i + 1 < argc) {
            g_bindAddr = wtoutf8(argv[++i]);
        } else if (a == L"-h" || a == L"--help") { usage(); return 0; }
    }

    if (mode == L"list") {
        for (auto& d : UsbDevice::list(0))
            wprintf(L"VID_%04X PID_%04X  %s\n    %s\n", d.vid, d.pid, d.desc.c_str(), d.path.c_str());
        return 0;
    }

    WSADATA wsa; if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { logf(L"WSAStartup failed"); return 1; }

    int rc = 0;
    if (mode == L"server") {
        rc = runServer(dev);
    } else if (mode == L"client") {
        UsbDevice udev;
        if (!openDevice(udev, dev)) { WSACleanup(); return 1; }
        MuxChannel ch(udev);
        g_ch = &ch;
        std::wstring e;
        ch.sendEmpty(Type::Hello, 0, &e);
        if (fwds.empty()) { logf(L"client needs at least one -L spec"); WSACleanup(); return 1; }
        std::thread rd(readerLoop, Role::Client);
        std::vector<std::thread> ls;
        for (auto& f : fwds) ls.emplace_back(listenLoop, f);
        rd.join();
        globalStop();
        for (auto& s : g_listeners) closesocket(s);
        for (auto& t : ls) if (t.joinable()) t.join();
    } else {
        usage(); rc = 1;
    }

    WSACleanup();
    return rc;
}
