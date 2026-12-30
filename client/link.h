#pragma once
#include "device.h"
#include "frame.h"
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct ClientConfig {
    uint8_t                                      platform = 0;
    std::function<void(const std::wstring &)>    log;
    std::function<bool(const uint8_t *, size_t)> output; // shell output -> terminal
};

// The cable side of EasyClient, shared by the Windows and the Linux client. All
// writes to the cable happen on a thread of its own, because they block while
// nobody reads at the other end, and the keyboard must keep working then.
class ClientLink
{
  public:
    ClientLink(UsbDevice &dev, ClientConfig cfg);
    ~ClientLink();

    // Announces the client, repeatedly until a server answers.
    void start();
    // Keys and window size are sent as soon as the server has answered.
    void keys(const uint8_t *p, size_t n);
    void resize(uint16_t cols, uint16_t rows);
    // False once the shell has exited or the cable has failed.
    bool running() const
    {
        return run_;
    }
    // Says goodbye to the server. Does not hang, whatever the cable does.
    // sendRest: transmit keys that are still waiting.
    void stop(bool sendRest = false);

  private:
    void receiver();
    void sender();
    void fail(const wchar_t *what, const std::wstring &e);

    UsbDevice              &dev_;
    const ClientConfig      cfg_;
    FrameChannel            ch_;
    const uint32_t          session_;
    std::atomic<bool>       run_{true};
    std::atomic<bool>       connected_{false};
    std::atomic<bool>       exited_{false}; // the server ended the session
    std::mutex              stopMtx_;
    std::mutex              mtx_; // for everything below
    std::condition_variable cv_;
    std::vector<uint8_t>    keys_;
    uint16_t                cols_ = 0, rows_ = 0;
    bool                    resized_ = false, stop_ = false, sendRest_ = false, senderDone_ = false;
    std::thread             rx_, tx_;
};
