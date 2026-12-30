#include "link.h"
#include <chrono>

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using proto::Type;

ClientLink::ClientLink(UsbDevice &dev, ClientConfig cfg)
        : dev_(dev),
          cfg_(std::move(cfg)),
          ch_(dev),
          session_(proto::newSessionId())
{
}

ClientLink::~ClientLink()
{
    stop();
}

void ClientLink::start()
{
    rx_ = std::thread([this] {
        receiver();
    });
    tx_ = std::thread([this] {
        sender();
    });
}

void ClientLink::keys(const uint8_t *p, size_t n)
{
    std::unique_lock<std::mutex> lk(mtx_);
    // Input from a pipe can be faster than the cable.
    cv_.wait(lk, [&] {
        return keys_.size() < 1024 * 1024 || !run_ || senderDone_;
    });
    keys_.insert(keys_.end(), p, p + n);
    cv_.notify_all();
}

void ClientLink::resize(uint16_t cols, uint16_t rows)
{
    std::lock_guard<std::mutex> lk(mtx_);
    cols_    = cols;
    rows_    = rows;
    resized_ = true;
    cv_.notify_all();
}

void ClientLink::stop(bool sendRest)
{
    std::lock_guard<std::mutex> once(stopMtx_);
    if (!tx_.joinable()) {
        return;
    }
    {
        std::unique_lock<std::mutex> lk(mtx_);
        stop_     = true;
        sendRest_ = sendRest && connected_;
        cv_.notify_all();
        auto done = [&] {
            return senderDone_;
        };
        if (sendRest_) {
            cv_.wait(lk, done);
        } else {
            cv_.wait_for(lk, 1s, done);
        }
    }
    dev_.cancelWrites();
    tx_.join();
    run_ = false;
    rx_.join();
}

void ClientLink::fail(const wchar_t *what, const std::wstring &e)
{
    cfg_.log(std::wstring(L"[client] ") + what + L": " + e);
    std::lock_guard<std::mutex> lk(mtx_);
    run_ = false;
    cv_.notify_all();
}

void ClientLink::sender()
{
    const auto hello = proto::makeHello(cfg_.platform, proto::ROLE_CLIENT, session_);
    const auto start = Clock::now();
    auto       next  = start; // time of the next Hello
    bool       said  = false;

    std::unique_lock<std::mutex> lk(mtx_);
    while (run_ && (!stop_ || (sendRest_ && !keys_.empty()))) {
        std::wstring e;
        if (!connected_) {
            // A Hello can get lost: nobody has the other end open yet, or the
            // cable still holds data from before.
            if (Clock::now() >= next) {
                lk.unlock();
                bool ok = ch_.send(Type::Hello, hello.data(), (uint32_t)hello.size(), &e, 5000);
                lk.lock();
                next = Clock::now() + 1s;
                if (!connected_ && !stop_ && run_ && !said && (!ok || Clock::now() - start > 5s)) {
                    said = true;
                    cfg_.log(ok ? L"[client] no answer yet, still trying. Is EasyServer running on the other machine?"
                                : L"[client] still trying, " + e +
                                             L". Is the cable plugged in at both ends and EasyServer running?");
                }
            }
            cv_.wait_until(lk, next);
        } else if (resized_) {
            resized_     = false;
            uint8_t p[4] = {
                    (uint8_t)(cols_ & 0xFF), (uint8_t)(cols_ >> 8), (uint8_t)(rows_ & 0xFF), (uint8_t)(rows_ >> 8)};
            lk.unlock();
            bool ok = ch_.send(Type::Resize, p, sizeof(p), &e);
            if (!ok) {
                fail(L"tx", e);
            }
            lk.lock();
        } else if (!keys_.empty()) {
            std::vector<uint8_t> k;
            if (keys_.size() <= 16384) {
                k.swap(keys_);
            } else {
                k.assign(keys_.begin(), keys_.begin() + 16384);
                keys_.erase(keys_.begin(), keys_.begin() + 16384);
            }
            cv_.notify_all();
            lk.unlock();
            bool ok = ch_.send(Type::Data, k.data(), (uint32_t)k.size(), &e);
            if (!ok && !stop_) {
                fail(L"tx", e);
            }
            lk.lock();
        } else {
            cv_.wait(lk);
        }
    }
    lk.unlock();
    if (!exited_) { // nobody reads it any more: it would end the next session instead
        std::wstring e;
        ch_.send(Type::Bye, nullptr, 0, &e, 500);
    }
    lk.lock();
    senderDone_ = true;
    cv_.notify_all();
}

void ClientLink::receiver()
{
    bool twoClients = false;
    while (run_) {
        Type                 t;
        std::vector<uint8_t> pl;
        std::wstring         e;
        int                  r = ch_.recv(&t, &pl, 500, &e);
        if (r < 0) {
            fail(L"rx", e);
            break;
        }
        if (!connected_ && ch_.newStranger(&e)) {
            cfg_.log(L"[client] " + e);
        }
        if (r == 0) {
            continue;
        }
        if (t == Type::Hello) {
            proto::HelloInfo hi{};
            uint32_t         id = 0;
            if (!connected_ && proto::parseHello(pl, &hi, &id) && hi.role != proto::ROLE_CLIENT &&
                (id == session_ || id == 0)) {
                cfg_.log(L"[client] connected, server platform=" + std::to_wstring(hi.platform));
                std::lock_guard<std::mutex> lk(mtx_);
                connected_ = true;
                cv_.notify_all();
            } else if (!connected_ && hi.role == proto::ROLE_CLIENT && !twoClients) {
                twoClients = true;
                cfg_.log(L"[client] the other end runs EasyClient, too; one of them must be EasyServer");
            }
            continue;
        }
        if (!connected_) {
            continue; // left over from an earlier session
        }
        if (t == Type::Data) {
            if (!pl.empty() && !cfg_.output(pl.data(), pl.size())) {
                break;
            }
        } else if (t == Type::Ping) {
            ch_.send(Type::Pong, nullptr, 0, &e);
        } else if (t == Type::Exit) {
            exited_       = true;
            uint32_t code = 0;
            for (size_t i = 0; i < 4 && i < pl.size(); ++i) {
                code |= (uint32_t)pl[i] << (8 * i);
            }
            cfg_.log(L"\r\n[client] remote shell exited (" + std::to_wstring(code) + L")");
            break;
        }
    }
    std::lock_guard<std::mutex> lk(mtx_);
    run_ = false;
    cv_.notify_all();
}
