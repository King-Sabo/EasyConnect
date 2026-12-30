// EasyClient - terminal end. Enables the console VT engine so remote colours,
// cursor control and OSC window-title ("caption") sequences render; forwards raw
// keystrokes. Local escape: Ctrl-] or Ctrl+F12 quits.
#include "device.h"
#include "driver.h"
#include "link.h"
#include "quitkey.h"
#include "trace.h"
#include "version.h"
#include <string>
#include <vector>
#include <thread>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstdarg>

static ClientLink *g_link = nullptr;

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
        g_link->stop();
        restoreConsole();
        ExitProcess(0); // the main thread is still waiting for a key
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
        } else if (a == L"--verbose" || a == L"-v") {
            trace::on = true;
        } else if (a == L"--help" || a == L"-h") {
            wprintf(L"EasyClient - terminal end of the EasyConnect shell, over the USB cable.\n\n"
                    L"Usage:\n"
                    L"  EasyClient [--vid HHHH] [--pid HHHH] [--path <devpath>] [--verbose]\n"
                    L"  EasyClient --list\n"
                    L"  EasyClient install [--mi N] | uninstall\n"
                    L"  EasyClient --version\n\n"
                    L"Options:\n"
                    L"  --vid/--pid/--path   select the device (default VID 067B, PID 27A7/27A1)\n"
                    L"  --list               list WinUSB-bound cable interfaces\n"
                    L"  --verbose            log the USB transfers to stderr (try: 2>log.txt)\n"
                    L"  install / uninstall  bind / unbind the WinUSB driver (self-signed, needs admin)\n\n"
                    L"Keys: arrow/function keys and Ctrl-C go to the remote shell; Ctrl-] or\n"
                    L"Ctrl+F12 quits.\n");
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
    logf(L"[client] device open (%ls), waiting for the server. Ctrl-] or Ctrl+F12 to quit.",
         path.empty() ? chosen.c_str() : path.c_str());

    ClientConfig cfg;
    cfg.platform = proto::PLATFORM_WINDOWS;
    cfg.log      = [](const std::wstring &line) {
        logf(L"%ls", line.c_str());
    };
    cfg.output = [](const uint8_t *p, size_t n) { // VT stream, rendered by the console
        DWORD w = 0;
        WriteFile(g_out, p, (DWORD)n, &w, nullptr);
        return true;
    };
    ClientLink link(dev, std::move(cfg));
    g_link = &link;
    SetConsoleCtrlHandler(ctrlHandler, TRUE);
    link.start();

    // poll the console size; report it at the start and on each change
    std::atomic<bool> polling{true};
    std::thread       rz([&] {
        SHORT lc = -1, lr = -1;
        while (polling) {
            CONSOLE_SCREEN_BUFFER_INFO csbi;
            if (GetConsoleScreenBufferInfo(g_out, &csbi)) {
                SHORT c = csbi.srWindow.Right - csbi.srWindow.Left + 1;
                SHORT r = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
                if (c > 0 && r > 0 && (c != lc || r != lr)) {
                    lc = c;
                    lr = r;
                    link.resize((uint16_t)c, (uint16_t)r);
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
    });

    // local stdin -> cable, until a quit key
    std::vector<uint8_t> buf(16384);
    QuitKey              quit;
    while (link.running() && !quit.hit()) {
        DWORD n = 0;
        if (!ReadFile(g_in, buf.data(), (DWORD)buf.size(), &n, nullptr) || n == 0) {
            break;
        }
        size_t send = quit.scan(buf.data(), n);
        if (send > 0) {
            link.keys(buf.data(), send);
        }
    }
    link.stop(!quit.hit());
    polling = false;
    rz.join();
    restoreConsole();
    return 0;
}
