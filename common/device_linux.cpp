// UsbDevice backend for Linux, on libusb-1.0.
//
// No driver has to be installed: libusb talks to the cable through usbfs. The
// kernel does have a driver for this chip, though: plusb binds 067B:27A1 and
// turns the cable into a network interface (usb0). It is detached while a tool
// holds the interface and re-attached on close.
#include "device.h"
#include "trace.h"
#include <libusb.h>
#include <algorithm>
#include <chrono>
#include <memory>

namespace
{
constexpr uint16_t kVid        = 0x067B;
constexpr size_t   kWriteChunk = 1024 * 1024; // must be a multiple of the packet size

struct CtxDel {
    void operator()(libusb_context *c) const
    {
        libusb_exit(c);
    }
};
using Ctx = std::unique_ptr<libusb_context, CtxDel>;

struct Pipes {
    int     iface  = -1;
    uint8_t in     = 0;
    uint8_t out    = 0;
    int     outMax = 512;
};

std::wstring usbErr(int rc)
{
    return utf8tow(libusb_strerror((libusb_error)rc)) + L" (" + utf8tow(libusb_error_name(rc)) + L")";
}

// Name as in /sys/bus/usb/devices: <bus>-<port>[.<port>...]
std::wstring sysfsName(libusb_device *d)
{
    uint8_t      ports[8];
    int          n = libusb_get_port_numbers(d, ports, sizeof(ports));
    std::wstring s = std::to_wstring(libusb_get_bus_number(d));
    for (int i = 0; i < n; ++i) {
        s += (i ? L"." : L"-") + std::to_wstring(ports[i]);
    }
    return s;
}

// The data link is the interface with a bulk IN/OUT pair that is not the
// cable's virtual CD (mass storage).
bool findPipes(libusb_device *d, Pipes &p)
{
    libusb_config_descriptor *cfg = nullptr;
    if (libusb_get_active_config_descriptor(d, &cfg) != 0) {
        return false;
    }
    bool found = false;
    for (int i = 0; i < cfg->bNumInterfaces && !found; ++i) {
        if (cfg->interface[i].num_altsetting < 1) {
            continue;
        }
        const libusb_interface_descriptor &id = cfg->interface[i].altsetting[0];
        if (id.bInterfaceClass == LIBUSB_CLASS_MASS_STORAGE) {
            continue;
        }
        Pipes q;
        q.iface = id.bInterfaceNumber;
        for (int e = 0; e < id.bNumEndpoints; ++e) {
            const libusb_endpoint_descriptor &ep = id.endpoint[e];
            if ((ep.bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) != LIBUSB_TRANSFER_TYPE_BULK) {
                continue;
            }
            if (ep.bEndpointAddress & LIBUSB_ENDPOINT_IN) {
                if (!q.in) {
                    q.in = ep.bEndpointAddress;
                }
            } else if (!q.out) {
                q.out    = ep.bEndpointAddress;
                q.outMax = ep.wMaxPacketSize & 0x7FF;
            }
        }
        if (q.in && q.out && q.outMax > 0) {
            p     = q;
            found = true;
        }
    }
    libusb_free_config_descriptor(cfg);
    return found;
}

// Calls fn(device, descriptor) for each device; stops when it returns true.
template <typename Fn> void forEach(libusb_context *ctx, Fn fn)
{
    libusb_device **devs = nullptr;
    ssize_t         n    = libusb_get_device_list(ctx, &devs);
    for (ssize_t i = 0; i < n; ++i) {
        libusb_device_descriptor dd{};
        if (libusb_get_device_descriptor(devs[i], &dd) == 0 && fn(devs[i], dd)) {
            break;
        }
    }
    if (n >= 0) {
        libusb_free_device_list(devs, 1);
    }
}

std::wstring describe(libusb_device *d, const libusb_device_descriptor &dd, const Pipes &p)
{
    libusb_device_handle *h  = nullptr;
    int                   rc = libusb_open(d, &h);
    if (rc != 0) {
        return rc == LIBUSB_ERROR_ACCESS ? L"(no permission - see the udev rule in the README)" : usbErr(rc);
    }
    std::wstring s;
    char         buf[256];
    if (dd.iProduct && libusb_get_string_descriptor_ascii(h, dd.iProduct, (unsigned char *)buf, (int)sizeof(buf)) > 0) {
        s = utf8tow(buf);
    }
    if (libusb_kernel_driver_active(h, p.iface) == 1) {
        s += L" [kernel driver attached, will be detached while in use]";
    }
    libusb_close(h);
    return s;
}
} // namespace

std::vector<DeviceInfo> UsbDevice::list(uint16_t vid)
{
    std::vector<DeviceInfo> out;
    libusb_context         *raw = nullptr;
    if (libusb_init(&raw) != 0) {
        return out;
    }
    Ctx ctx(raw);
    forEach(raw, [&](libusb_device *d, const libusb_device_descriptor &dd) {
        Pipes p;
        if (dd.idVendor == (vid ? vid : kVid) && findPipes(d, p)) {
            DeviceInfo info;
            info.path = sysfsName(d);
            info.vid  = dd.idVendor;
            info.pid  = dd.idProduct;
            info.desc = describe(d, dd, p);
            out.push_back(std::move(info));
        }
        return false;
    });
    return out;
}

UsbDevice::~UsbDevice()
{
    close();
}

bool UsbDevice::valid() const
{
    return dev_ != nullptr;
}

void UsbDevice::close()
{
    if (dev_) {
        if (iface_ >= 0) {
            libusb_release_interface(dev_, iface_); // re-attaches the kernel driver
        }
        libusb_close(dev_);
        dev_ = nullptr;
    }
    if (ctx_) {
        libusb_exit(ctx_);
        ctx_ = nullptr;
    }
    iface_ = -1;
    epIn_ = epOut_ = 0;
}

bool UsbDevice::open(const std::wstring &path, std::wstring *err)
{
    close();
    noWrites_ = false;
    auto fail = [&](const std::wstring &what) {
        if (err) {
            *err = what;
        }
        close();
        return false;
    };
    int rc = libusb_init(&ctx_);
    if (rc != 0) {
        ctx_ = nullptr;
        return fail(L"libusb_init: " + usbErr(rc));
    }
    Pipes p;
    bool  seen = false;
    rc         = LIBUSB_ERROR_NOT_FOUND;
    forEach(ctx_, [&](libusb_device *d, const libusb_device_descriptor &) {
        if (sysfsName(d) != path) {
            return false;
        }
        seen = true;
        if (findPipes(d, p)) {
            rc = libusb_open(d, &dev_);
            if (trace::on && rc == 0) {
                static const char *const speeds[] = {"unknown", "1.5M", "12M", "480M", "5G", "10G", "20G"};
                const int                s        = libusb_get_device_speed(d);
                trace::log("device %s: speed %s, interface %d, in 0x%02x, out 0x%02x (packet %d), kernel driver %s",
                           wtoutf8(path).c_str(),
                           speeds[s >= 0 && s < 7 ? s : 0],
                           p.iface,
                           p.in,
                           p.out,
                           p.outMax,
                           libusb_kernel_driver_active(dev_, p.iface) == 1 ? "attached, will be detached" : "none");
            }
        }
        return true;
    });
    if (!seen) {
        return fail(L"no USB device at " + path);
    }
    if (p.iface < 0) {
        return fail(L"device has no bulk IN/OUT pipe pair");
    }
    if (rc != 0) {
        dev_ = nullptr;
        return fail(L"libusb_open: " + usbErr(rc) +
                    (rc == LIBUSB_ERROR_ACCESS ? L" - run as root or install the udev rule" : L""));
    }
    libusb_set_auto_detach_kernel_driver(dev_, 1);
    rc = libusb_claim_interface(dev_, p.iface);
    if (rc != 0) {
        return fail(rc == LIBUSB_ERROR_BUSY ? L"cable is in use by another program"
                                            : L"libusb_claim_interface: " + usbErr(rc));
    }
    iface_  = p.iface;
    epIn_   = p.in;
    epOut_  = p.out;
    outMax_ = p.outMax;
    return true;
}

bool UsbDevice::openByVidPid(uint16_t                     vid,
                             const std::vector<uint16_t> &pids,
                             std::wstring                *chosenPath,
                             std::wstring                *err)
{
    std::wstring last = L"cable not found (no matching VID/PID). Plugged in?";
    for (auto &d : list(vid)) {
        if (!pids.empty() && std::find(pids.begin(), pids.end(), d.pid) == pids.end()) {
            continue;
        }
        std::wstring e;
        if (open(d.path, &e)) {
            if (chosenPath) {
                *chosenPath = d.path;
            }
            return true;
        }
        last = e;
    }
    if (err) {
        *err = last;
    }
    return false;
}

int UsbDevice::read(uint8_t *buf, size_t cap, uint32_t timeoutMs, std::wstring *err)
{
    if (!dev_) {
        if (err) {
            *err = L"not open";
        }
        return -1;
    }
    int got = 0;
    int rc  = libusb_bulk_transfer(dev_, epIn_, buf, (int)cap, &got, timeoutMs);
    if (got > 0) {
        trace::bytes("in", buf, (size_t)got);
        return got; // a timeout can still have delivered data; it must not be dropped
    }
    if (rc == 0 || rc == LIBUSB_ERROR_TIMEOUT || rc == LIBUSB_ERROR_INTERRUPTED) {
        return 0;
    }
    if (rc == LIBUSB_ERROR_PIPE && libusb_clear_halt(dev_, epIn_) == 0) {
        return 0;
    }
    if (err) {
        *err = L"bulk read: " + usbErr(rc);
    }
    return -1;
}

// Like libusb_bulk_transfer(), but cancel makes it return early.
static int bulkOut(libusb_context          *ctx,
                   libusb_device_handle    *dev,
                   uint8_t                  ep,
                   uint8_t                 *data,
                   int                      len,
                   int                     *sent,
                   uint32_t                 timeoutMs,
                   const std::atomic<bool> &cancel)
{
    *sent              = 0;
    libusb_transfer *t = libusb_alloc_transfer(0);
    if (!t) {
        return LIBUSB_ERROR_NO_MEM;
    }
    int done = 0;
    libusb_fill_bulk_transfer(
            t,
            dev,
            ep,
            data,
            len,
            [](libusb_transfer *x) {
                *(int *)x->user_data = 1;
            },
            &done,
            0);
    int rc = libusb_submit_transfer(t);
    if (rc != 0) {
        libusb_free_transfer(t);
        return rc;
    }
    const auto end      = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    bool       given_up = false;
    while (!done) {
        timeval tv{0, 50000};
        libusb_handle_events_timeout_completed(ctx, &tv, &done);
        if (!done && !given_up && (cancel || std::chrono::steady_clock::now() >= end)) {
            given_up = true;
            libusb_cancel_transfer(t);
        }
    }
    *sent = t->actual_length;
    switch (t->status) {
    case LIBUSB_TRANSFER_COMPLETED:
        rc = 0;
        break;
    case LIBUSB_TRANSFER_CANCELLED:
        rc = LIBUSB_ERROR_TIMEOUT;
        break;
    case LIBUSB_TRANSFER_STALL:
        rc = LIBUSB_ERROR_PIPE;
        break;
    case LIBUSB_TRANSFER_NO_DEVICE:
        rc = LIBUSB_ERROR_NO_DEVICE;
        break;
    default:
        rc = LIBUSB_ERROR_IO;
        break;
    }
    libusb_free_transfer(t);
    return rc;
}

bool UsbDevice::write(const uint8_t *data, size_t len, std::wstring *err, uint32_t timeoutMs)
{
    trace::bytes("out", data, len);
    if (!dev_) {
        if (err) {
            *err = L"not open";
        }
        return false;
    }
    const size_t total = len;
    // A transfer that is an exact multiple of the packet size is followed by a
    // zero-length packet, so the peer's pending read completes right away.
    bool zlp           = total > 0 && total % (size_t)outMax_ == 0;
    while (len > 0 || zlp) {
        int chunk = (int)std::min(len, kWriteChunk);
        int sent  = 0;
        if (chunk == 0) {
            zlp = false;
        }
        int rc  = noWrites_
                          ? LIBUSB_ERROR_TIMEOUT
                          : bulkOut(ctx_, dev_, epOut_, const_cast<uint8_t *>(data), chunk, &sent, timeoutMs, noWrites_);
        data   += sent;
        len    -= (size_t)sent;
        if (rc == LIBUSB_ERROR_PIPE) {
            libusb_clear_halt(dev_, epOut_); // so that the next write can work
        }
        if (rc != 0) {
            trace::log("out: %s",
                       rc == LIBUSB_ERROR_TIMEOUT ? "given up, the cable takes no data" : libusb_error_name(rc));
            if (err) {
                *err = noWrites_                    ? L"bulk write: cancelled"
                       : rc == LIBUSB_ERROR_TIMEOUT ? L"bulk write: timeout (peer not reading)"
                                                    : L"bulk write: " + usbErr(rc);
            }
            return false;
        }
    }
    return true;
}
