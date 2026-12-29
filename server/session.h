#pragma once
// The part of EasyServer that is the same on every system: wait for a client,
// give it a fresh shell, clean up, wait for the next one.
#include "device.h"
#include <atomic>
#include <functional>
#include <memory>
#include <string>

// A command running on its own terminal (ConPTY on Windows, a pty on Linux).
class Shell
{
  public:
    virtual ~Shell()                                                    = default;
    virtual bool start(uint16_t cols, uint16_t rows, std::wstring *err) = 0;
    virtual void write(const uint8_t *data, size_t len)                 = 0;
    virtual void resize(uint16_t cols, uint16_t rows)                   = 0;
    virtual bool exited()                                               = 0;
    // Called from a second thread: >0 = bytes of output, 0 = no more output.
    virtual int read(uint8_t *buf, size_t cap)                          = 0;
    // Ends the command if it still runs and returns its exit code. read() keeps
    // being called meanwhile, and returns 0 once the last output is delivered.
    virtual uint32_t stop()                                             = 0;
};

struct ServerConfig {
    uint8_t                                          platform = 0; // proto::PLATFORM_*
    uint16_t                                         cols     = 120;
    uint16_t                                         rows     = 30;
    std::function<bool(UsbDevice &, std::wstring *)> openDevice;
    std::function<std::unique_ptr<Shell>()>          newShell;
    std::function<void(const std::wstring &)>        log;
};

// Serves one client after the other until run is cleared. dev is open already;
// if the cable goes away, waits for it to come back.
void serveClients(UsbDevice &dev, const ServerConfig &cfg, const std::atomic<bool> &run);
