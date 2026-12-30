#include "session.h"
#include "frame.h"
#include <chrono>
#include <thread>
#include <vector>

namespace
{
using proto::Type;

struct Client {
    proto::HelloInfo info{};
    uint32_t         session = 0;
};

class Server
{
  public:
    Server(UsbDevice &dev, const ServerConfig &cfg, const std::atomic<bool> &run)
            : cfg_(cfg),
              run_(run),
              ch_(dev)
    {
    }

    // Returns when run is cleared or the cable fails.
    void serve()
    {
        cfg_.log(L"[server] waiting for a client. Ctrl-C to stop.");
        while (run_ && cableOk_) {
            Client c;
            if (next_) { // announced itself during the previous session
                c     = nextClient_;
                next_ = false;
            } else if (!receiveHello(&c)) {
                continue;
            }
            session(c);
            if (run_ && cableOk_ && !next_) {
                cfg_.log(L"[server] waiting for the next client");
            }
        }
    }

  private:
    // Input while no session is open is a leftover, except for a Hello.
    bool receiveHello(Client *c)
    {
        Type                 t;
        std::vector<uint8_t> pl;
        std::wstring         why;
        bool                 got = receive(&t, &pl);
        if (ch_.newStranger(&why)) {
            cfg_.log(L"[server] " + why);
        }
        // A client repeats its Hello until it is answered. The copies must not
        // start another shell when the session is already over.
        return got && t == Type::Hello && parse(pl, c) && (c->session == 0 || c->session != served_);
    }

    static bool parse(const std::vector<uint8_t> &pl, Client *c)
    {
        return proto::parseHello(pl, &c->info, &c->session) && c->info.role != proto::ROLE_SERVER;
    }

    bool receive(Type *t, std::vector<uint8_t> *pl)
    {
        std::wstring e;
        int          r = ch_.recv(t, pl, 500, &e);
        if (r < 0) {
            cfg_.log(L"[server] rx: " + e);
            cableOk_ = false;
        }
        if (r > 0 && *t == Type::Ping) {
            ch_.sendEmpty(Type::Pong, &e);
        }
        return r > 0;
    }

    void session(const Client &c)
    {
        std::wstring e;
        cfg_.log(L"[server] client connected, platform=" + std::to_wstring(c.info.platform));
        auto hello = proto::makeHello(cfg_.platform, proto::ROLE_SERVER, c.session);
        if (!ch_.send(Type::Hello, hello.data(), (uint32_t)hello.size(), &e)) {
            cfg_.log(L"[server] tx: " + e);
            return;
        }
        served_ = c.session;
        auto sh = cfg_.newShell();
        if (!sh->start(cfg_.cols, cfg_.rows, &e)) {
            cfg_.log(L"[server] cannot start the shell: " + e);
            sendExit(1);
            return;
        }

        // Once the client is gone nothing more may be sent: it would stay in the
        // cable. The output is still read, or the shell could not finish.
        std::atomic<bool> clientHere{true}, outputDone{false};
        std::thread       pump([&] {
            std::vector<uint8_t> buf(65536);
            std::wstring         pe;
            int                  n;
            while ((n = sh->read(buf.data(), buf.size())) > 0) {
                if (clientHere && !ch_.send(Type::Data, buf.data(), (uint32_t)n, &pe)) {
                    cfg_.log(L"[server] tx: " + pe);
                    clientHere = false;
                }
            }
            outputDone = true;
        });

        while (run_ && cableOk_ && clientHere && !outputDone && !sh->exited()) {
            Type                 t;
            std::vector<uint8_t> pl;
            if (!receive(&t, &pl)) {
                continue;
            }
            if (t == Type::Data) {
                sh->write(pl.data(), pl.size());
            } else if (t == Type::Resize && pl.size() >= 4) {
                uint16_t cols = (uint16_t)(pl[0] | (pl[1] << 8));
                uint16_t rows = (uint16_t)(pl[2] | (pl[3] << 8));
                if (cols && rows) {
                    sh->resize(cols, rows);
                }
            } else if (t == Type::Bye) {
                clientHere = false;
            } else if (t == Type::Hello && parse(pl, &nextClient_)) {
                if (c.session != 0 && nextClient_.session == c.session) {
                    continue; // sent before our answer arrived
                }
                cfg_.log(L"[server] a new client has taken over");
                next_      = true; // the old one vanished without a Bye
                clientHere = false;
            }
        }
        if (!cableOk_) {
            clientHere = false;
        }
        uint32_t code = sh->stop();
        pump.join();
        cfg_.log(L"[server] shell ended (" + std::to_wstring(code) + L")");
        if (clientHere) {
            sendExit(code);
        }
    }

    void sendExit(uint32_t code)
    {
        std::wstring e;
        uint8_t      le[4] = {(uint8_t)code, (uint8_t)(code >> 8), (uint8_t)(code >> 16), (uint8_t)(code >> 24)};
        ch_.send(Type::Exit, le, sizeof(le), &e);
    }

    const ServerConfig      &cfg_;
    const std::atomic<bool> &run_;
    FrameChannel             ch_;
    bool                     cableOk_ = true;
    bool                     next_    = false;
    uint32_t                 served_  = 0; // session id of the latest client
    Client                   nextClient_;
};
} // namespace

void serveClients(UsbDevice &dev, const ServerConfig &cfg, const std::atomic<bool> &run)
{
    while (run) {
        Server(dev, cfg, run).serve();
        if (!run) {
            break;
        }
        cfg.log(L"[server] cable lost, waiting for it to come back");
        dev.close();
        std::wstring e;
        for (int ticks = 1; run; ++ticks) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (ticks % 10 == 0 && cfg.openDevice(dev, &e)) {
                cfg.log(L"[server] cable is back");
                break;
            }
        }
    }
}
