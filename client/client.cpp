// EasyClient - terminal end. Enables the console VT engine so remote colours,
// cursor control and OSC window-title ("caption") sequences render; forwards raw
// keystrokes. Local escape: Ctrl-] quits.
#include "device.h"
#include "frame.h"
#include "driver.h"
#include "version.h"
#include <string>
#include <vector>
#include <thread>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstdarg>

static std::atomic<bool> g_run{true};
static std::atomic<bool> g_exited{false}; // the server ended the session
static FrameChannel     *g_ch = nullptr;

static HANDLE g_in = nullptr, g_out = nullptr;
static DWORD  g_inMode = 0, g_outMode = 0;
static bool   g_modeSaved = false;

static void logf(const wchar_t *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfwprintf(stderr, fmt, ap);
    va_end(ap);
    fputwc(L'\n', stderr);
}

static void restoreConsole()
{
    if (g_modeSaved) {
        SetConsoleMode(g_in, g_inMode);
        SetConsoleMode(g_out, g_outMode);
        g_modeSaved = false;
    }
}

static BOOL WINAPI ctrlHandler(DWORD type)
{
    if (type == CTRL_CLOSE_EVENT || type == CTRL_BREAK_EVENT) {
        g_run = false;
        std::wstring e;
        if (g_ch) {
            g_ch->sendEmpty(proto::Type::Bye, &e);
        }
        restoreConsole();
        return TRUE;
    }
    return FALSE; // Ctrl-C passes through as a raw 0x03 byte to the remote
}

int wmain(int argc, wchar_t **argv)
{
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--version" || a == L"-V") {
            wprintf(L"EasyClient %ls\n", EC_VER_STRINGW);
            return 0;
        }
    }
    {
        int rc = drv::handleCli(argc, argv);
        if (rc != -2) {
            return rc;
        }
    }

    std::wstring          path;
    uint16_t              vid      = 0x067B;
    std::vector<uint16_t> pids     = {0x27A7, 0x27A1};
    bool                  listOnly = false;

    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--path" && i + 1 < argc) {
            path = argv[++i];
        } else if (a == L"--vid" && i + 1 < argc) {
            vid = (uint16_t)wcstoul(argv[++i], nullptr, 16);
        } else if (a == L"--pid" && i + 1 < argc) {
            pids = {(uint16_t)wcstoul(argv[++i], nullptr, 16)};
        } else if (a == L"--list") {
            listOnly = true;
        } else if (a == L"--help" || a == L"-h") {
            wprintf(L"EasyClient - terminal end of the EasyConnect shell, over the USB cable.\n\n"
                    L"Usage:\n"
                    L"  EasyClient [--vid HHHH] [--pid HHHH] [--path <devpath>]\n"
                    L"  EasyClient --list\n"
                    L"  EasyClient install [--mi N] | uninstall\n"
                    L"  EasyClient --version\n\n"
                    L"Options:\n"
                    L"  --vid/--pid/--path   select the device (default VID 067B, PID 27A7/27A1)\n"
                    L"  --list               list WinUSB-bound cable interfaces\n"
                    L"  install / uninstall  bind / unbind the WinUSB driver (self-signed, needs admin)\n\n"
                    L"Keys: arrow/function keys and Ctrl-C go to the remote shell; Ctrl-] quits.\n");
            return 0;
        }
    }

    if (listOnly) {
        for (auto &d : UsbDevice::list(0)) {
            wprintf(L"VID_%04X PID_%04X  %ls\n    %ls\n", d.vid, d.pid, d.desc.c_str(), d.path.c_str());
        }
        return 0;
    }

    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    SetConsoleCtrlHandler(ctrlHandler, TRUE);

    // Turn the console into a VT terminal: VT output (colours, cursor, OSC title)
    // and raw VT input (arrows/function keys as escape sequences, Ctrl-C as 0x03).
    g_in  = GetStdHandle(STD_INPUT_HANDLE);
    g_out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (GetConsoleMode(g_out, &g_outMode) && GetConsoleMode(g_in, &g_inMode)) {
        g_modeSaved = true;
        SetConsoleMode(g_out, g_outMode | ENABLE_VIRTUAL_TERMINAL_PROCESSING | ENABLE_PROCESSED_OUTPUT);
        SetConsoleMode(g_in,
                       (g_inMode & ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT)) |
                               ENABLE_VIRTUAL_TERMINAL_INPUT);
    }
    atexit(restoreConsole);

    UsbDevice    dev;
    std::wstring err, chosen;
    bool         ok = path.empty() ? dev.openByVidPid(vid, pids, &chosen, &err) : dev.open(path, &err);
    if (!ok) {
        logf(L"open failed: %ls", err.c_str());
        restoreConsole();
        return 1;
    }
    logf(L"[client] device open (%ls), waiting for the server. Ctrl-] to quit.",
         path.empty() ? chosen.c_str() : path.c_str());

    FrameChannel ch(dev);
    g_ch                   = &ch;
    const uint32_t session = proto::newSessionId();
    auto           hello   = proto::makeHello(proto::PLATFORM_WINDOWS, proto::ROLE_CLIENT, session);
    ch.send(proto::Type::Hello, hello.data(), (uint32_t)hello.size(), &err);

    // cable -> local stdout (VT stream rendered by the console)
    std::thread rx([&] {
        bool connected = false;
        while (g_run) {
            proto::Type          t;
            std::vector<uint8_t> pl;
            std::wstring         e;
            int                  r = ch.recv(&t, &pl, 500, &e);
            if (r < 0) {
                logf(L"[client] rx: %ls", e.c_str());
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
                    logf(L"[client] connected, server platform=%u", hi.platform);
                }
                continue;
            }
            if (!connected) {
                continue; // left over from an earlier session
            }
            if (t == proto::Type::Data && !pl.empty()) {
                DWORD w = 0;
                WriteFile(g_out, pl.data(), (DWORD)pl.size(), &w, nullptr);
            } else if (t == proto::Type::Exit) {
                g_exited      = true;
                uint32_t code = pl.size() >= 4 ? *(uint32_t *)pl.data() : 0;
                logf(L"\n[client] remote shell exited (%lu)", code);
                break;
            }
        }
        g_run = false;
    });

    // poll console size; send Resize on change (and once at start).
    std::thread rz([&] {
        SHORT lc = -1, lr = -1;
        while (g_run) {
            CONSOLE_SCREEN_BUFFER_INFO csbi;
            if (GetConsoleScreenBufferInfo(g_out, &csbi)) {
                SHORT c = csbi.srWindow.Right - csbi.srWindow.Left + 1;
                SHORT r = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
                if (c > 0 && r > 0 && (c != lc || r != lr)) {
                    lc           = c;
                    lr           = r;
                    uint8_t p[4] = {(uint8_t)(c & 0xFF), (uint8_t)(c >> 8), (uint8_t)(r & 0xFF), (uint8_t)(r >> 8)};
                    std::wstring e;
                    ch.send(proto::Type::Resize, p, 4, &e);
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
    });

    // local stdin -> cable; Ctrl-] (0x1D) quits locally.
    std::vector<uint8_t> buf(16384);
    while (g_run) {
        DWORD n = 0;
        if (!ReadFile(g_in, buf.data(), (DWORD)buf.size(), &n, nullptr) || n == 0) {
            break;
        }
        bool quit = false;
        for (DWORD i = 0; i < n; ++i) {
            if (buf[i] == 0x1D) {
                quit = true;
                n    = i;
                break;
            }
        }
        if (n > 0) {
            std::wstring e;
            if (!ch.send(proto::Type::Data, buf.data(), n, &e)) {
                logf(L"[client] tx: %ls", e.c_str());
                break;
            }
        }
        if (quit) {
            break;
        }
    }

    g_run = false;
    std::wstring e;
    if (!g_exited) { // nobody reads it any more: it would end the next session instead
        ch.sendEmpty(proto::Type::Bye, &e);
    }
    if (rz.joinable()) {
        rz.join();
    }
    if (rx.joinable()) {
        rx.join();
    }
    restoreConsole();
    return 0;
}
