// EasyServer for Linux - gives each client a shell on a pseudo terminal. The
// session logic is in session.cpp.
#include "device.h"
#include "frame.h"
#include "session.h"
#include "trace.h"
#include "version.h"
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <poll.h>
#include <pty.h>
#include <pwd.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <thread>
#include <unistd.h>
#include <vector>

using Clock = std::chrono::steady_clock;

static std::atomic<bool> g_run{true};

__attribute__((format(printf, 1, 2))) static void logMsg(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static void onSignal(int)
{
    g_run = false;
}

// Child side of forkpty(); does not return. An empty command means the user's
// login shell, anything else is a command line for /bin/sh.
[[noreturn]] static void execShell(const std::string &cmd)
{
    for (int s : {SIGINT, SIGTERM, SIGHUP, SIGPIPE, SIGQUIT}) {
        signal(s, SIG_DFL);
    }
    const passwd *pw = getpwuid(getuid());
    if (pw) {
        setenv("HOME", pw->pw_dir, 0);
        setenv("USER", pw->pw_name, 0);
        setenv("LOGNAME", pw->pw_name, 0);
        setenv("SHELL", pw->pw_shell, 0);
    }
    setenv("TERM", "xterm-256color", 1); // what every EasyClient terminal understands
    const char *home = getenv("HOME");
    if (!home || chdir(home) != 0) {
        (void)!chdir("/");
    }
    if (cmd.empty()) {
        const char *sh = getenv("SHELL");
        if (!sh || !*sh) {
            sh = "/bin/sh";
        }
        const char *base  = strrchr(sh, '/');
        std::string argv0 = std::string("-") + (base ? base + 1 : sh); // leading '-' = login shell
        execl(sh, argv0.c_str(), (char *)nullptr);
        execl("/bin/sh", "-sh", (char *)nullptr);
    } else {
        std::string line = "exec " + cmd;
        execl("/bin/sh", "sh", "-c", line.c_str(), (char *)nullptr);
    }
    _exit(127);
}

static bool writeAll(int fd, const uint8_t *p, size_t n)
{
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR && g_run) {
                continue;
            }
            return false;
        }
        p += w;
        n -= (size_t)w;
    }
    return true;
}

class PtyShell: public Shell
{
  public:
    explicit PtyShell(const std::string &cmd)
            : cmd_(cmd)
    {
    }
    ~PtyShell() override
    {
        if (master_ >= 0) {
            close(master_);
        }
    }

    bool start(uint16_t cols, uint16_t rows, std::wstring *err) override
    {
        winsize ws{};
        ws.ws_col = cols;
        ws.ws_row = rows;
        child_    = forkpty(&master_, nullptr, nullptr, &ws);
        if (child_ < 0) {
            *err = L"forkpty: " + lastErr();
            return false;
        }
        if (child_ == 0) {
            execShell(cmd_);
        }
        termios tio{};
        if (tcgetattr(master_, &tio) == 0) {
            tio.c_iflag |= IUTF8; // backspace erases whole characters in cooked mode
            tcsetattr(master_, TCSANOW, &tio);
        }
        return true;
    }

    void write(const uint8_t *data, size_t len) override
    {
        writeAll(master_, data, len);
    }

    void resize(uint16_t cols, uint16_t rows) override
    {
        winsize ws{};
        ws.ws_col = cols;
        ws.ws_row = rows;
        ioctl(master_, TIOCSWINSZ, &ws);
    }

    bool exited() override
    {
        if (!reaped_) {
            reaped_ = waitpid(child_, &status_, WNOHANG) == child_;
        }
        return reaped_;
    }

    int read(uint8_t *buf, size_t cap) override
    {
        for (;;) {
            bool   last = stopped_; // read before poll(): nothing may be missed
            pollfd p{master_, POLLIN, 0};
            int    r = poll(&p, 1, 200);
            // A background job can keep the terminal open for ever.
            if (last && (r == 0 || Clock::now() > stoppedAt_ + std::chrono::seconds(2))) {
                return 0;
            }
            if (r <= 0) {
                continue;
            }
            ssize_t n = ::read(master_, buf, cap);
            if (n > 0) {
                return (int)n;
            }
            if (n == 0 || errno != EINTR) {
                return 0; // EIO: the shell and everything on its terminal is gone
            }
        }
    }

    // Hang up like a closed terminal would; insist after 3 s.
    uint32_t stop() override
    {
        if (!exited()) {
            kill(-child_, SIGHUP);
            kill(-child_, SIGCONT);
            for (int i = 0; i < 300 && !exited(); ++i) {
                usleep(10000);
            }
        }
        if (!exited()) {
            kill(-child_, SIGKILL);
            waitpid(child_, &status_, 0);
            reaped_ = true;
        }
        stoppedAt_ = Clock::now();
        stopped_   = true;
        return WIFEXITED(status_) ? (uint32_t)WEXITSTATUS(status_) : 128u + (uint32_t)WTERMSIG(status_);
    }

  private:
    std::string       cmd_;
    int               master_ = -1;
    pid_t             child_  = -1;
    int               status_ = 0;
    bool              reaped_ = false;
    Clock::time_point stoppedAt_{};
    std::atomic<bool> stopped_{false};
};

static void usage()
{
    printf("EasyServer - gives each client on the USB cable a shell. Runs until stopped.\n\n"
           "Usage:\n"
           "  easyserver [--shell <command>] [--cols N] [--rows N]\n"
           "             [--vid HHHH] [--pid HHHH] [--path <bus-port>] [--verbose]\n"
           "  easyserver --list\n"
           "  easyserver --version\n\n"
           "Options:\n"
           "  --shell              command to run (default: your login shell)\n"
           "                       e.g. --shell /bin/login (as root) to ask for a password\n"
           "  --cols/--rows        initial terminal size (default 120x30)\n"
           "  --vid/--pid/--path   select the device (default VID 067B, PID 27A7/27A1;\n"
           "                       path as shown by --list, e.g. 3-1.2)\n"
           "  --list               list cables\n"
           "  --verbose            log the USB transfers to stderr (try: 2>log.txt)\n");
}

int main(int argc, char **argv)
{
    std::string           shell, path;
    uint16_t              vid      = 0x067B;
    std::vector<uint16_t> pids     = {0x27A7, 0x27A1};
    bool                  listOnly = false;
    winsize               ws{};
    ws.ws_col = 120;
    ws.ws_row = 30;

    for (int i = 1; i < argc; ++i) {
        std::string a    = argv[i];
        bool        more = i + 1 < argc;
        if (a == "--version" || a == "-V") {
            printf("EasyServer %s\n", EC_VER_STRING);
            return 0;
        } else if (a == "--help" || a == "-h") {
            usage();
            return 0;
        } else if (a == "--list") {
            listOnly = true;
        } else if (a == "--verbose" || a == "-v") {
            trace::on = true;
        } else if (a == "--shell" && more) {
            shell = argv[++i];
        } else if (a == "--path" && more) {
            path = argv[++i];
        } else if (a == "--vid" && more) {
            vid = (uint16_t)strtoul(argv[++i], nullptr, 16);
        } else if (a == "--pid" && more) {
            pids = {(uint16_t)strtoul(argv[++i], nullptr, 16)};
        } else if (a == "--cols" && more) {
            ws.ws_col = (unsigned short)strtoul(argv[++i], nullptr, 10);
        } else if (a == "--rows" && more) {
            ws.ws_row = (unsigned short)strtoul(argv[++i], nullptr, 10);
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

    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa{};
    sa.sa_handler = onSignal;
    for (int s : {SIGINT, SIGTERM, SIGHUP}) {
        sigaction(s, &sa, nullptr);
    }

    std::wstring err, chosen;
    auto         openCable = [&](UsbDevice &d, std::wstring *e) {
        chosen = utf8tow(path);
        return path.empty() ? d.openByVidPid(vid, pids, &chosen, e) : d.open(chosen, e);
    };
    UsbDevice dev;
    if (!openCable(dev, &err)) {
        logMsg("open failed: %s", wtoutf8(err).c_str());
        return 1;
    }
    logMsg("[server] device open (%s), shell: %s",
           wtoutf8(chosen).c_str(),
           shell.empty() ? "login shell" : shell.c_str());

    ServerConfig cfg;
    cfg.platform   = proto::PLATFORM_LINUX;
    cfg.cols       = ws.ws_col;
    cfg.rows       = ws.ws_row;
    cfg.openDevice = openCable;
    cfg.newShell   = [&] {
        return std::make_unique<PtyShell>(shell);
    };
    cfg.log = [](const std::wstring &line) {
        logMsg("%s", wtoutf8(line).c_str());
    };
    serveClients(dev, cfg, g_run);
    logMsg("[server] stopped");
    return 0;
}
