#pragma once
// Socket and process glue so main.cpp can share one body between Windows and
// Linux. The Winsock names are the common vocabulary.
#include "device.h"
#include <string>
#include <atomic>

#ifdef _WIN32

#include <winsock2.h>
#include <ws2tcpip.h>

inline bool netStartup()
{
    WSADATA wsa;
    return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
}
inline void netCleanup()
{
    WSACleanup();
}
inline std::wstring netErr()
{
    return std::to_wstring(WSAGetLastError());
}
// Wakes a thread blocked in accept().
inline void closeListener(SOCKET s)
{
    closesocket(s);
}
inline void installStopSignals(std::atomic<bool> *)
{
}

#else

#include <arpa/inet.h>
#include <csignal>
#include <cerrno>
#include <netdb.h>
#include <netinet/in.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

using SOCKET                    = int;
constexpr SOCKET INVALID_SOCKET = -1;
constexpr int    SD_RECEIVE     = SHUT_RD;
constexpr int    SD_SEND        = SHUT_WR;
constexpr int    SD_BOTH        = SHUT_RDWR;

inline int closesocket(SOCKET s)
{
    return ::close(s);
}
inline int _stricmp(const char *a, const char *b)
{
    return strcasecmp(a, b);
}
inline bool netStartup()
{
    signal(SIGPIPE, SIG_IGN); // a closed socket is reported by send(), not by a signal
    return true;
}
inline void netCleanup()
{
}
inline std::wstring netErr()
{
    return lastErr();
}
// Wakes a thread blocked in accept(); close() alone would not.
inline void closeListener(SOCKET s)
{
    ::shutdown(s, SHUT_RDWR);
    ::close(s);
}

inline std::atomic<bool> *g_stopFlag = nullptr;
// Ctrl-C, systemctl stop: clear the run flag, the reader loop does the rest.
inline void installStopSignals(std::atomic<bool> *run)
{
    g_stopFlag = run;
    struct sigaction sa{};
    sa.sa_handler = [](int) {
        *g_stopFlag = false;
    };
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    for (int s : {SIGINT, SIGTERM, SIGHUP}) {
        struct sigaction old{};
        sigaction(s, nullptr, &old);
        if (old.sa_handler != SIG_IGN) { // keep nohup working
            sigaction(s, &sa, nullptr);
        }
    }
}

#endif
