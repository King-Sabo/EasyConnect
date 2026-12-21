// EasyServer - runs a shell under a pseudoconsole (ConPTY) and bridges it to the
// cable. ConPTY gives the shell a real console, so cmd/PowerShell emit VT colours,
// cursor control and OSC window-title sequences, which the client renders.
// Requires Windows 10 1809+. Wire-compatible with EasyClient / Linux easyclient.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include "device.h"
#include "frame.h"
#include "driver.h"
#include <string>
#include <vector>
#include <thread>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstdarg>

static std::atomic<bool> g_run{true};

static void logf(const wchar_t* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vfwprintf(stderr, fmt, ap); va_end(ap);
    fputwc(L'\n', stderr);
}

struct Pty {
    HPCON  hpc    = nullptr;
    HANDLE inWr   = nullptr; // parent writes -> child console input
    HANDLE outRd  = nullptr; // parent reads  <- child console output (VT)
};

static bool createPty(Pty& p, SHORT cols, SHORT rows) {
    HANDLE inRd = nullptr, outWr = nullptr;
    if (!CreatePipe(&inRd, &p.inWr, nullptr, 0)) return false;
    if (!CreatePipe(&p.outRd, &outWr, nullptr, 0)) { CloseHandle(inRd); CloseHandle(p.inWr); return false; }
    COORD size{ cols, rows };
    HRESULT hr = CreatePseudoConsole(size, inRd, outWr, 0, &p.hpc);
    CloseHandle(inRd);   // ConPTY dups the child sides
    CloseHandle(outWr);
    if (FAILED(hr)) { CloseHandle(p.inWr); CloseHandle(p.outRd); return false; }
    return true;
}

static bool spawn(const Pty& p, const std::wstring& cmd, PROCESS_INFORMATION& pi) {
    STARTUPINFOEXW si{}; si.StartupInfo.cb = sizeof(si);
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)HeapAlloc(GetProcessHeap(), 0, bytes);
    if (!si.lpAttributeList) return false;
    if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &bytes) ||
        !UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE,
                                   p.hpc, sizeof(p.hpc), nullptr, nullptr)) {
        HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
        return false;
    }
    std::vector<wchar_t> buf(cmd.begin(), cmd.end()); buf.push_back(0);
    BOOL ok = CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE,
                             EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT,
                             nullptr, nullptr, &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(si.lpAttributeList);
    HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
    return ok;
}

int wmain(int argc, wchar_t** argv) {
    { int rc = drv::handleCli(argc, argv); if (rc != -2) return rc; }

    std::wstring shell = L"powershell.exe -NoLogo"; // or: cmd.exe
    std::wstring path;
    uint16_t vid = 0x067B;
    std::vector<uint16_t> pids = { 0x27A7, 0x27A1 };
    bool listOnly = false;
    SHORT cols = 120, rows = 30;

    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--shell" && i + 1 < argc) {
            std::wstring s = argv[++i];
            shell = (s == L"cmd") ? L"cmd.exe" :
                    (s == L"powershell" || s == L"ps") ? L"powershell.exe -NoLogo" : s;
        } else if (a == L"--path" && i + 1 < argc) path = argv[++i];
        else if (a == L"--vid" && i + 1 < argc)    vid = (uint16_t)wcstoul(argv[++i], nullptr, 16);
        else if (a == L"--pid" && i + 1 < argc)    pids = { (uint16_t)wcstoul(argv[++i], nullptr, 16) };
        else if (a == L"--cols" && i + 1 < argc)   cols = (SHORT)wcstoul(argv[++i], nullptr, 10);
        else if (a == L"--rows" && i + 1 < argc)   rows = (SHORT)wcstoul(argv[++i], nullptr, 10);
        else if (a == L"--list")                   listOnly = true;
        else if (a == L"--help" || a == L"-h") {
            wprintf(L"EasyServer - runs a shell under ConPTY and bridges it over the USB cable.\n\n"
                    L"Usage:\n"
                    L"  EasyServer [--shell cmd|powershell|<exe>] [--cols N] [--rows N]\n"
                    L"             [--vid HHHH] [--pid HHHH] [--path <devpath>]\n"
                    L"  EasyServer --list\n"
                    L"  EasyServer install [--mi N] | uninstall\n\n"
                    L"Options:\n"
                    L"  --shell              shell to run (default: powershell)\n"
                    L"  --cols/--rows        initial console size (default 120x30)\n"
                    L"  --vid/--pid/--path   select the device (default VID 067B, PID 27A7/27A1)\n"
                    L"  --list               list WinUSB-bound cable interfaces\n"
                    L"  install / uninstall  bind / unbind the WinUSB driver (self-signed, needs admin)\n");
            return 0;
        }
    }

    if (listOnly) {
        for (auto& d : UsbDevice::list(0))
            wprintf(L"VID_%04X PID_%04X  %s\n    %s\n", d.vid, d.pid, d.desc.c_str(), d.path.c_str());
        return 0;
    }

    UsbDevice dev;
    std::wstring err, chosen;
    bool ok = path.empty() ? dev.openByVidPid(vid, pids, &chosen, &err) : dev.open(path, &err);
    if (!ok) { logf(L"open failed: %s", err.c_str()); return 1; }
    logf(L"[server] device open (%s), shell: %s (%dx%d)",
         path.empty() ? chosen.c_str() : path.c_str(), shell.c_str(), cols, rows);

    FrameChannel ch(dev);
    proto::HelloInfo me{ proto::kHelloAbi, proto::PLATFORM_WINDOWS, proto::ROLE_SERVER,
                         proto::HELLO_VT | proto::HELLO_UTF8 };
    ch.send(proto::Type::Hello, (uint8_t*)&me, sizeof(me), &err);

    Pty pty;
    if (!createPty(pty, cols, rows)) { logf(L"CreatePseudoConsole failed: %s", lastErr().c_str()); return 1; }
    PROCESS_INFORMATION pi{};
    if (!spawn(pty, shell, pi)) { logf(L"spawn failed: %s", lastErr().c_str()); return 1; }
    logf(L"[server] shell started under ConPTY; bridging. Ctrl-C to stop.");

    // child console output (VT) -> cable
    std::thread pump([&] {
        std::vector<uint8_t> buf(65536);
        for (;;) {
            DWORD n = 0;
            if (!ReadFile(pty.outRd, buf.data(), (DWORD)buf.size(), &n, nullptr) || n == 0) break;
            std::wstring e;
            if (!ch.send(proto::Type::Data, buf.data(), n, &e)) { logf(L"[server] tx: %s", e.c_str()); break; }
        }
        g_run = false;
    });

    // cable -> child console input
    while (g_run) {
        proto::Type t; std::vector<uint8_t> pl; std::wstring e;
        int r = ch.recv(&t, &pl, 500, &e);
        if (r < 0) { logf(L"[server] rx: %s", e.c_str()); break; }
        if (r == 0) {
            if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) break;
            continue;
        }
        if (t == proto::Type::Data && !pl.empty()) {
            DWORD w = 0; WriteFile(pty.inWr, pl.data(), (DWORD)pl.size(), &w, nullptr);
        } else if (t == proto::Type::Hello) {
            proto::HelloInfo hi{};
            if (proto::parseHello(pl.data(), pl.size(), &hi))
                logf(L"[server] peer platform=%u role=%u", hi.platform, hi.role);
        } else if (t == proto::Type::Resize) {
            if (pl.size() >= 4) {
                SHORT c = (SHORT)(pl[0] | (pl[1] << 8));
                SHORT r = (SHORT)(pl[2] | (pl[3] << 8));
                if (c > 0 && r > 0) ResizePseudoConsole(pty.hpc, COORD{ c, r });
            }
        } else if (t == proto::Type::Ping) {
            ch.sendEmpty(proto::Type::Pong, &e);
        } else if (t == proto::Type::Bye) {
            break;
        }
    }

    g_run = false;
    CloseHandle(pty.inWr);            // EOF to shell input
    ClosePseudoConsole(pty.hpc);      // closes child output -> unblocks pump
    WaitForSingleObject(pi.hProcess, 3000);
    TerminateProcess(pi.hProcess, 0);
    if (pump.joinable()) pump.join();

    DWORD code = 0; GetExitCodeProcess(pi.hProcess, &code);
    std::wstring e;
    ch.send(proto::Type::Exit, (uint8_t*)&code, sizeof(code), &e);
    CloseHandle(pty.outRd);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    logf(L"[server] shell exited (%lu)", code);
    return 0;
}
