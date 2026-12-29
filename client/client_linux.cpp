// EasyClient for Linux - terminal end. Puts the local terminal into raw mode and
// passes bytes both ways; the terminal emulator renders the remote VT stream.
// Local escape: Ctrl-] quits.
#include "device.h"
#include "frame.h"
#include "version.h"
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <poll.h>
#include <string>
#include <sys/ioctl.h>
#include <termios.h>
#include <thread>
#include <unistd.h>
#include <vector>

static std::atomic<bool> g_run{true};
static std::atomic<bool> g_exited{false}; // the server ended the session
static termios           g_saved{};
static bool              g_raw = false;

// The terminal does no output processing in raw mode, hence the explicit \r.
__attribute__((format(printf, 1, 2))) static void logMsg(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputs(g_raw ? "\r\n" : "\n", stderr);
}

static bool writeAll(int fd, const void *data, size_t n)
{
    auto *p = (const uint8_t *)data;
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        p += w;
        n -= (size_t)w;
    }
    return true;
}

static void enterRaw()
{
    if (tcgetattr(STDIN_FILENO, &g_saved) != 0) {
        return; // not a terminal
    }
    termios t = g_saved;
    cfmakeraw(&t);
    g_raw = tcsetattr(STDIN_FILENO, TCSANOW, &t) == 0;
}

static void restoreTerminal()
{
    if (!g_raw) {
        return;
    }
    // Modes a remote program or ConPTY may have left on: win32 input, focus and
    // mouse reporting, bracketed paste, hidden cursor, colours.
    static const char reset[] = "\x1b[?9001l\x1b[?1004l\x1b[?1000l\x1b[?1002l\x1b[?1003l\x1b[?1006l"
                                "\x1b[?2004l\x1b[?25h\x1b[0m";
    if (isatty(STDOUT_FILENO)) {
        writeAll(STDOUT_FILENO, reset, sizeof(reset) - 1);
    }
    tcsetattr(STDIN_FILENO, TCSANOW, &g_saved);
    g_raw = false;
}

static void onSignal(int s)
{
    if (s != SIGWINCH) { // SIGWINCH only interrupts poll() so the size is re-read at once
        g_run = false;
    }
}

static void usage()
{
    printf("EasyClient - terminal end of the EasyConnect shell, over the USB cable.\n\n"
           "Usage:\n"
           "  easyclient [--vid HHHH] [--pid HHHH] [--path <bus-port>]\n"
           "  easyclient --list\n"
           "  easyclient --version\n\n"
           "Options:\n"
           "  --vid/--pid/--path   select the device (default VID 067B, PID 27A7/27A1;\n"
           "                       path as shown by --list, e.g. 3-1.2)\n"
           "  --list               list cables\n\n"
           "Keys: everything including Ctrl-C goes to the remote shell; Ctrl-] quits.\n");
}

int main(int argc, char **argv)
{
    std::string           path;
    uint16_t              vid      = 0x067B;
    std::vector<uint16_t> pids     = {0x27A7, 0x27A1};
    bool                  listOnly = false;

    for (int i = 1; i < argc; ++i) {
        std::string a    = argv[i];
        bool        more = i + 1 < argc;
        if (a == "--version" || a == "-V") {
            printf("EasyClient %s\n", EC_VER_STRING);
            return 0;
        } else if (a == "--help" || a == "-h") {
            usage();
            return 0;
        } else if (a == "--list") {
            listOnly = true;
        } else if (a == "--path" && more) {
            path = argv[++i];
        } else if (a == "--vid" && more) {
            vid = (uint16_t)strtoul(argv[++i], nullptr, 16);
        } else if (a == "--pid" && more) {
            pids = {(uint16_t)strtoul(argv[++i], nullptr, 16)};
        } else {
            fprintf(stderr, "unknown or incomplete option '%s' (see --help)\n", a.c_str());
            return 1;
        }
    }

    if (listOnly) {
        for (auto &d : UsbDevice::list(0)) {
            printf("VID_%04X PID_%04X  %s\n    %s\n", d.vid, d.pid, wtoutf8(d.desc).c_str(), wtoutf8(d.path).c_str());
        }
        return 0;
    }

    UsbDevice    dev;
    std::wstring err, chosen = utf8tow(path);
    bool         ok = path.empty() ? dev.openByVidPid(vid, pids, &chosen, &err) : dev.open(chosen, &err);
    if (!ok) {
        logMsg("open failed: %s", wtoutf8(err).c_str());
        return 1;
    }
    logMsg("[client] device open (%s), waiting for the server. Ctrl-] to quit.", wtoutf8(chosen).c_str());

    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa{};
    sa.sa_handler = onSignal;
    for (int s : {SIGINT, SIGTERM, SIGHUP, SIGWINCH}) {
        sigaction(s, &sa, nullptr);
    }
    enterRaw();

    FrameChannel   ch(dev);
    const uint32_t session = proto::newSessionId();
    auto           hello   = proto::makeHello(proto::PLATFORM_LINUX, proto::ROLE_CLIENT, session);
    ch.send(proto::Type::Hello, hello.data(), (uint32_t)hello.size(), &err);

    // cable -> local terminal
    std::thread rx([&] {
        bool connected = false;
        while (g_run) {
            proto::Type          t;
            std::vector<uint8_t> pl;
            std::wstring         e;
            int                  r = ch.recv(&t, &pl, 500, &e);
            if (r < 0) {
                logMsg("[client] rx: %s", wtoutf8(e).c_str());
                break;
            }
            if (r == 0) {
                continue;
            }
            if (t == proto::Type::Hello) {
                proto::HelloInfo hi{};
                uint32_t         id = 0;
                if (!connected && proto::parseHello(pl, &hi, &id) && (id == session || id == 0)) {
                    connected = true;
                    logMsg("[client] connected, server platform=%u", hi.platform);
                }
                continue;
            }
            if (!connected) {
                continue; // left over from an earlier session
            }
            if (t == proto::Type::Data) {
                if (!writeAll(STDOUT_FILENO, pl.data(), pl.size())) {
                    break;
                }
            } else if (t == proto::Type::Ping) {
                ch.sendEmpty(proto::Type::Pong, &e);
            } else if (t == proto::Type::Exit) {
                g_exited      = true;
                uint32_t code = 0;
                for (size_t i = 0; i < 4 && i < pl.size(); ++i) {
                    code |= (uint32_t)pl[i] << (8 * i);
                }
                logMsg("\r\n[client] remote shell exited (%u)", code);
                break;
            }
        }
        g_run = false;
    });

    // local keys -> cable; window size changes -> Resize; Ctrl-] (0x1D) quits.
    std::vector<uint8_t> buf(16384);
    unsigned short       lastCol = 0, lastRow = 0;
    while (g_run) {
        std::wstring e;
        winsize      ws{};
        if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col && ws.ws_row &&
            (ws.ws_col != lastCol || ws.ws_row != lastRow)) {
            lastCol      = ws.ws_col;
            lastRow      = ws.ws_row;
            uint8_t p[4] = {(uint8_t)(lastCol & 0xFF),
                            (uint8_t)(lastCol >> 8),
                            (uint8_t)(lastRow & 0xFF),
                            (uint8_t)(lastRow >> 8)};
            ch.send(proto::Type::Resize, p, sizeof(p), &e);
        }
        pollfd p{STDIN_FILENO, POLLIN, 0};
        if (poll(&p, 1, 250) <= 0) {
            continue;
        }
        ssize_t n = read(STDIN_FILENO, buf.data(), buf.size());
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        auto *esc  = (uint8_t *)memchr(buf.data(), 0x1D, (size_t)n);
        auto  send = esc ? (uint32_t)(esc - buf.data()) : (uint32_t)n;
        if (send && !ch.send(proto::Type::Data, buf.data(), send, &e)) {
            logMsg("[client] tx: %s", wtoutf8(e).c_str());
            break;
        }
        if (esc) {
            break;
        }
    }

    g_run = false;
    if (!g_exited) { // nobody reads it any more: it would end the next session instead
        ch.sendEmpty(proto::Type::Bye, &err);
    }
    rx.join();
    restoreTerminal();
    return 0;
}
