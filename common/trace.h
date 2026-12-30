#pragma once
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>

#ifdef __GNUC__
#define TRACE_PRINTF __attribute__((format(printf, 1, 2)))
#else
#define TRACE_PRINTF
#endif

// --verbose: what goes over the USB cable, on stderr.
namespace trace
{
inline std::atomic<bool> on{false};

TRACE_PRINTF inline void log(const char *fmt, ...)
{
    if (!on) {
        return;
    }
    static const auto start = std::chrono::steady_clock::now();
    char              line[512];
    double            t = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    int               n = snprintf(line, sizeof(line), "[usb] %8.3f ", t);
    va_list           ap;
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
    va_end(ap);
#ifdef _WIN32
    fprintf(stderr, "%s\n", line);
#else
    // Not through stdio: EasyTun uses stderr for wide output. The terminal may be
    // in raw mode, hence the \r.
    dprintf(2, "%s\r\n", line);
#endif
}

// Shows only the frame header up to its checksum: typed text must not end up in a
// log, and the checksum of a single key gives the key away.
inline void bytes(const char *what, const uint8_t *p, size_t n)
{
    if (!on) {
        return;
    }
    char   hex[3 * 16 + 1] = "";
    size_t pos             = 0;
    for (size_t i = 0; i < n && i < 16; ++i) {
        pos += (size_t)snprintf(hex + pos, sizeof(hex) - pos, " %02x", p[i]);
    }
    log("%s %u bytes:%s%s", what, (unsigned)n, hex, n > 16 ? " ..." : "");
}
} // namespace trace
