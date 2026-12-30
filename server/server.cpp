// EasyServer - gives each client a shell under a pseudoconsole (ConPTY). The
// session logic is in session.cpp. ConPTY gives the shell a real console, so cmd/PowerShell emit VT colours,
// cursor control and OSC window-title sequences, which the client renders.
// Requires Windows 10 1809+. Wire-compatible with EasyClient / Linux easyclient.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include "device.h"
#include "frame.h"
#include "driver.h"
#include "session.h"
#include "trace.h"
#include "version.h"
#include <string>
#include <vector>
#include <thread>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstdarg>

static std::atomic<bool> g_run{true};

static void logf(const wchar_t *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfwprintf(stderr, fmt, ap);
    va_end(ap);
    fputwc(L'\n', stderr);
}

struct Pty {
    HPCON  hpc   = nullptr;
    HANDLE inWr  = nullptr; // parent writes -> child console input
    HANDLE outRd = nullptr; // parent reads  <- child console output (VT)
};

static bool createPty(Pty &p, SHORT cols, SHORT rows)
{
    HANDLE inRd = nullptr, outWr = nullptr;
    if (!CreatePipe(&inRd, &p.inWr, nullptr, 0)) {
        return false;
    }
    if (!CreatePipe(&p.outRd, &outWr, nullptr, 0)) {
        CloseHandle(inRd);
        CloseHandle(p.inWr);
        return false;
    }
    COORD   size{cols, rows};
    HRESULT hr = CreatePseudoConsole(size, inRd, outWr, 0, &p.hpc);
    CloseHandle(inRd); // ConPTY dups the child sides
    CloseHandle(outWr);
    if (FAILED(hr)) {
        CloseHandle(p.inWr);
        CloseHandle(p.outRd);
        return false;
    }
    return true;
}

static bool spawn(const Pty &p, const std::wstring &cmd, PROCESS_INFORMATION &pi)
{
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    // If our own input or output is redirected (log file, service), the shell would
    // inherit that instead of using the pseudoconsole. Empty handles prevent it.
    for (DWORD id : {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE}) {
        DWORD mode;
        if (!GetConsoleMode(GetStdHandle(id), &mode)) {
            si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        }
    }
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)HeapAlloc(GetProcessHeap(), 0, bytes);
    if (!si.lpAttributeList) {
        return false;
    }
    if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &bytes) ||
        !UpdateProcThreadAttribute(
                si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, p.hpc, sizeof(p.hpc), nullptr, nullptr)) {
        HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
        return false;
    }
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    BOOL ok = CreateProcessW(nullptr,
                             buf.data(),
                             nullptr,
                             nullptr,
                             FALSE,
                             EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT,
                             nullptr,
                             nullptr,
                             &si.StartupInfo,
                             &pi);
    DeleteProcThreadAttributeList(si.lpAttributeList);
    HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
    return ok;
}

class ConPtyShell: public Shell
{
  public:
    explicit ConPtyShell(const std::wstring &cmd)
            : cmd_(cmd)
    {
    }
    ~ConPtyShell() override
    {
        closePty();
        for (HANDLE h : {pty_.outRd, pi_.hThread, pi_.hProcess}) {
            if (h) {
                CloseHandle(h);
            }
        }
    }

    bool start(uint16_t cols, uint16_t rows, std::wstring *err) override
    {
        if (!createPty(pty_, (SHORT)cols, (SHORT)rows)) {
            *err = L"CreatePseudoConsole: " + lastErr();
            pty_ = Pty{};
            return false;
        }
        if (!spawn(pty_, cmd_, pi_)) {
            *err = L"CreateProcess: " + lastErr();
            // Nobody reads the output yet, and older Windows versions wait for
            // that in ClosePseudoConsole().
            CloseHandle(pty_.outRd);
            pty_.outRd = nullptr;
            return false;
        }
        return true;
    }

    void write(const uint8_t *data, size_t len) override
    {
        DWORD w = 0;
        WriteFile(pty_.inWr, data, (DWORD)len, &w, nullptr);
    }

    void resize(uint16_t cols, uint16_t rows) override
    {
        ResizePseudoConsole(pty_.hpc, COORD{(SHORT)cols, (SHORT)rows});
    }

    bool exited() override
    {
        return WaitForSingleObject(pi_.hProcess, 0) == WAIT_OBJECT_0;
    }

    int read(uint8_t *buf, size_t cap) override
    {
        DWORD n = 0;
        return ReadFile(pty_.outRd, buf, (DWORD)cap, &n, nullptr) ? (int)n : 0;
    }

    uint32_t stop() override
    {
        closePty(); // ends the shell; its output pipe then reports the end
        if (WaitForSingleObject(pi_.hProcess, 3000) != WAIT_OBJECT_0) {
            TerminateProcess(pi_.hProcess, 0);
            WaitForSingleObject(pi_.hProcess, 1000);
        }
        DWORD code = 0;
        GetExitCodeProcess(pi_.hProcess, &code);
        return code;
    }

  private:
    void closePty()
    {
        if (pty_.inWr) {
            CloseHandle(pty_.inWr); // EOF to the shell's input
            pty_.inWr = nullptr;
        }
        if (pty_.hpc) {
            ClosePseudoConsole(pty_.hpc);
            pty_.hpc = nullptr;
        }
    }

    std::wstring        cmd_;
    Pty                 pty_;
    PROCESS_INFORMATION pi_{};
};

// First Ctrl-C: end the session and tell the client. Second one: exit at once.
static BOOL WINAPI ctrlHandler(DWORD type)
{
    if (type != CTRL_C_EVENT && type != CTRL_BREAK_EVENT) {
        return FALSE;
    }
    return g_run.exchange(false) ? TRUE : FALSE;
}

int wmain(int argc, wchar_t **argv)
{
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--version" || a == L"-V") {
            wprintf(L"EasyServer %ls\n", EC_VER_STRINGW);
            return 0;
        }
    }
    {
        int rc = drv::handleCli(argc, argv);
        if (rc != -2) {
            return rc;
        }
    }

    std::wstring          shell = L"powershell.exe -NoLogo"; // or: cmd.exe
    std::wstring          path;
    uint16_t              vid      = 0x067B;
    std::vector<uint16_t> pids     = {0x27A7, 0x27A1};
    bool                  listOnly = false;
    SHORT                 cols = 120, rows = 30;

    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--shell" && i + 1 < argc) {
            std::wstring s = argv[++i];
            shell = (s == L"cmd") ? L"cmd.exe" : (s == L"powershell" || s == L"ps") ? L"powershell.exe -NoLogo" : s;
        } else if (a == L"--path" && i + 1 < argc) {
            path = argv[++i];
        } else if (a == L"--vid" && i + 1 < argc) {
            vid = (uint16_t)wcstoul(argv[++i], nullptr, 16);
        } else if (a == L"--pid" && i + 1 < argc) {
            pids = {(uint16_t)wcstoul(argv[++i], nullptr, 16)};
        } else if (a == L"--cols" && i + 1 < argc) {
            cols = (SHORT)wcstoul(argv[++i], nullptr, 10);
        } else if (a == L"--rows" && i + 1 < argc) {
            rows = (SHORT)wcstoul(argv[++i], nullptr, 10);
        } else if (a == L"--list") {
            listOnly = true;
        } else if (a == L"--verbose" || a == L"-v") {
            trace::on = true;
        } else if (a == L"--help" || a == L"-h") {
            wprintf(L"EasyServer - gives each client on the USB cable a shell. Runs until stopped.\n\n"
                    L"Usage:\n"
                    L"  EasyServer [--shell cmd|powershell|<exe>] [--cols N] [--rows N]\n"
                    L"             [--vid HHHH] [--pid HHHH] [--path <devpath>] [--verbose]\n"
                    L"  EasyServer --list\n"
                    L"  EasyServer install [--mi N] | uninstall\n"
                    L"  EasyServer --version\n\n"
                    L"Options:\n"
                    L"  --shell              shell to run (default: powershell)\n"
                    L"  --cols/--rows        initial console size (default 120x30)\n"
                    L"  --vid/--pid/--path   select the device (default VID 067B, PID 27A7/27A1)\n"
                    L"  --list               list WinUSB-bound cable interfaces\n"
                    L"  --verbose            log the USB transfers to stderr (try: 2>log.txt)\n"
                    L"  install / uninstall  bind / unbind the WinUSB driver (self-signed, needs admin)\n");
            return 0;
        }
    }

    if (listOnly) {
        for (auto &d : UsbDevice::list(0)) {
            wprintf(L"VID_%04X PID_%04X  %ls\n    %ls\n", d.vid, d.pid, d.desc.c_str(), d.path.c_str());
        }
        return 0;
    }

    std::wstring err, chosen;
    auto         openCable = [&](UsbDevice &d, std::wstring *e) {
        chosen = path;
        return path.empty() ? d.openByVidPid(vid, pids, &chosen, e) : d.open(path, e);
    };
    UsbDevice dev;
    if (!openCable(dev, &err)) {
        logf(L"open failed: %ls", err.c_str());
        return 1;
    }
    logf(L"[server] device open (%ls), shell: %ls", chosen.c_str(), shell.c_str());
    SetConsoleCtrlHandler(ctrlHandler, TRUE);

    ServerConfig cfg;
    cfg.platform   = proto::PLATFORM_WINDOWS;
    cfg.cols       = (uint16_t)cols;
    cfg.rows       = (uint16_t)rows;
    cfg.openDevice = openCable;
    cfg.newShell   = [&] {
        return std::make_unique<ConPtyShell>(shell);
    };
    cfg.log = [](const std::wstring &line) {
        logf(L"%ls", line.c_str());
    };
    serveClients(dev, cfg, g_run);
    logf(L"[server] stopped");
    return 0;
}
