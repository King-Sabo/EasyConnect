// Framing tests over the fake cable: wire constants, round trips, resync after
// garbage, corruption, split delivery and concurrent senders.
#include "crc32.h"
#include "device.h"
#include "frame.h"
#include "mux.h"
#include "quitkey.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <unistd.h>

#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c);                                      \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

using Bytes = std::vector<uint8_t>;

struct Cable {
    UsbDevice a, b;
    Cable()
    {
        char dir[] = "/tmp/ecfakeXXXXXX";
        CHECK(mkdtemp(dir));
        std::wstring path = utf8tow(std::string(dir) + "/pair");
        std::thread  t([&] {
            CHECK(a.open(path, nullptr));
        });
        while (access(wtoutf8(path).c_str(), F_OK) != 0) {
            usleep(1000);
        }
        usleep(50000); // bind() to listen()
        CHECK(b.open(path, nullptr));
        t.join();
        rmdir(dir);
    }
};

static Bytes rawMux(uint32_t stream, uint32_t seq, const Bytes &pl)
{
    mux::Header h{mux::kMagic,
                  (uint8_t)mux::Type::Data,
                  0,
                  mux::kVersion,
                  stream,
                  seq,
                  (uint32_t)pl.size(),
                  crc32(pl.data(), pl.size())};
    Bytes       f(sizeof(h));
    memcpy(f.data(), &h, sizeof(h));
    f.insert(f.end(), pl.begin(), pl.end());
    return f;
}

static void testConstants()
{
    CHECK(crc32((const uint8_t *)"123456789", 9) == 0xCBF43926u); // standard CRC-32
    mux::Header h{};
    h.magic   = mux::kMagic;
    h.type    = 4;
    h.version = mux::kVersion;
    h.stream  = 0x01020304;
    uint8_t w[24];
    memcpy(w, &h, 24);
    const uint8_t want[12] = {'C', 'T', 'U', 'N', 4, 0, 3, 0, 4, 3, 2, 1};
    CHECK(memcmp(w, want, sizeof(want)) == 0);
    uint32_t shell = proto::kMagic;
    CHECK(memcmp(&shell, "CLBU", 4) == 0);
    CHECK(utf8tow(wtoutf8(L"a\u00e4\u20ac\U0001F600")) == L"a\u00e4\u20ac\U0001F600");
}

static void testResync()
{
    Cable        c;
    MuxChannel   rx(c.b);
    std::wstring e;
    Bytes        good1  = rawMux(1, 0, Bytes(5000, 0x11));
    Bytes        bad    = rawMux(2, 1, Bytes(3000, 0x22));
    Bytes        good2  = rawMux(3, 2, Bytes(100, 0x33));
    bad[24 + 1234]     ^= 0x40;
    Bytes wire(777, 'C'); // garbage before the first frame, as after a reconnect
    for (const Bytes *p : {&good1, &bad, &good2}) {
        wire.insert(wire.end(), p->begin(), p->end());
    }
    std::thread tx([&] {
        for (size_t i = 0; i < wire.size(); i += 97) { // arbitrary split points
            CHECK(c.a.write(wire.data() + i, std::min<size_t>(97, wire.size() - i), &e));
        }
    });
    mux::Type   t;
    uint32_t    id;
    Bytes       pl;
    int         r;
    while ((r = rx.recv(&t, &id, &pl, 2000, nullptr)) == 0) {
    }
    CHECK(r == 1 && id == 1 && pl == Bytes(5000, 0x11));
    CHECK(rx.recv(&t, &id, &pl, 2000, nullptr) == 1);
    CHECK(id == 3 && pl == Bytes(100, 0x33)); // the damaged frame is dropped, the next one survives
    tx.join();
    CHECK(rx.recv(&t, &id, &pl, 50, nullptr) == 0);
}

// A client that was killed while writing leaves half a frame; the next client's
// first frame must get through although it is shorter than the missing half.
static void testTruncated()
{
    Cable      c;
    MuxChannel rx(c.b);
    Bytes      half = rawMux(1, 0, Bytes(16384, 0x44));
    half.resize(1000);
    Bytes good = rawMux(2, 0, Bytes(10, 0x55));
    CHECK(c.a.write(half.data(), half.size(), nullptr));
    CHECK(c.a.write(good.data(), good.size(), nullptr));
    mux::Type t;
    uint32_t  id;
    Bytes     pl;
    CHECK(rx.recv(&t, &id, &pl, 200, nullptr) == 1);
    CHECK(id == 2 && pl == Bytes(10, 0x55));

    // A sender that is merely slow must not lose its frame.
    Bytes slow = rawMux(3, 0, Bytes(5000, 0x66));
    CHECK(c.a.write(slow.data(), 1000, nullptr));
    CHECK(rx.recv(&t, &id, &pl, 100, nullptr) == 0);
    CHECK(c.a.write(slow.data() + 1000, slow.size() - 1000, nullptr));
    CHECK(rx.recv(&t, &id, &pl, 1000, nullptr) == 1);
    CHECK(id == 3 && pl == Bytes(5000, 0x66));
}

static void testHello()
{
    proto::HelloInfo hi{};
    uint32_t         id = 1;
    auto             p  = proto::makeHello(proto::PLATFORM_LINUX, proto::ROLE_CLIENT, 0x01020304);
    CHECK(p == (Bytes{1, 2, 2, 3, 4, 3, 2, 1}));
    CHECK(proto::parseHello(p, &hi, &id) && hi.platform == 2 && hi.role == 2 && id == 0x01020304);
    p.resize(4); // builds without session ids
    CHECK(proto::parseHello(p, &hi, &id) && id == 0);
    CHECK(!proto::parseHello({}, &hi, &id));
}

// EasyClient sends keys, resizes and Bye from different threads.
static void testConcurrentSend()
{
    Cable                    c;
    FrameChannel             tx(c.a), rx(c.b);
    constexpr int            kThreads = 4, kEach = 2000;
    std::vector<std::thread> th;
    for (int i = 0; i < kThreads; ++i) {
        th.emplace_back([&, i] {
            Bytes pl((size_t)(i * 700 + 1), (uint8_t)i);
            for (int n = 0; n < kEach; ++n) {
                CHECK(tx.send(proto::Type::Data, pl.data(), (uint32_t)pl.size(), nullptr));
            }
        });
    }
    int count[kThreads] = {};
    for (int n = 0; n < kThreads * kEach; ++n) {
        proto::Type t;
        Bytes       pl;
        CHECK(rx.recv(&t, &pl, 5000, nullptr) == 1);
        int i = pl.at(0);
        CHECK(i < kThreads && pl == Bytes((size_t)(i * 700 + 1), (uint8_t)i));
        ++count[i];
    }
    for (int n : count) {
        CHECK(n == kEach);
    }
    for (auto &t : th) {
        t.join();
    }
}

static size_t quitAt(std::initializer_list<const char *> reads, bool hit)
{
    QuitKey q;
    size_t  at = 0;
    for (const char *r : reads) {
        at = q.scan((const uint8_t *)r, strlen(r));
    }
    CHECK(q.hit() == hit);
    return at; // in the last read
}

static void testQuitKey()
{
    CHECK(quitAt({"abc\x1d"
                  "def"},
                 true) == 3);
    CHECK(quitAt({"ab\x1b[24;5~x"}, true) == 2);
    CHECK(quitAt({"ab\x1b", "[24;", "5~"}, true) == 0);
    CHECK(quitAt({"\x1b[A\x1b[24~\x1b[24;2~\x1b[4;5~ 24;5~"}, false) > 0);
    // win32-input-mode: Vk;Sc;Uc;Kd;Cs;Rc
    CHECK(quitAt({"x\x1b[221;27;29;1;8;1_"}, true) == 1); // Ctrl-]
    CHECK(quitAt({"\x1b[123;88;0;1;8;1_"}, true) == 0);   // left Ctrl+F12
    CHECK(quitAt({"\x1b[123;88;0;1;292;1_"}, true) == 0); // right Ctrl, NumLock, enhanced
    CHECK(quitAt({"\x1b[123;88;0;0;8;1_"}, false) > 0);   // key up
    CHECK(quitAt({"\x1b[123;88;0;1;0;1_"}, false) > 0);   // F12 alone
    CHECK(quitAt({"\x1b[123;88;0;1;9;1_"}, false) > 0);   // AltGr+F12
    CHECK(quitAt({"\x1b[57;10;93;1;9;1_"}, false) > 0);   // ']' on a German keyboard
}

static void testStranger()
{
    Cable        c;
    FrameChannel shell(c.a);
    MuxChannel   tun(c.b);
    std::wstring e;
    CHECK(shell.sendEmpty(proto::Type::Bye, nullptr));
    CHECK(shell.sendEmpty(proto::Type::Bye, nullptr));
    CHECK(!tun.newStranger(&e));
    mux::Type t;
    uint32_t  id;
    Bytes     pl;
    CHECK(tun.recv(&t, &id, &pl, 100, nullptr) == 0);
    CHECK(tun.newStranger(&e) && e.find(L"runs EasyShell") != std::wstring::npos);
    CHECK(!tun.newStranger(&e));
}

int main()
{
    testQuitKey();
    testStranger();
    testConstants();
    testResync();
    testTruncated();
    testHello();
    testConcurrentSend();
    puts("framing: ok");
    return 0;
}
