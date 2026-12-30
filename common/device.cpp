#include "device.h"
#include "trace.h"
#include "crc32.h"
#include <setupapi.h>
#include <cfgmgr32.h>
#include <objbase.h>
#include <initguid.h>
#include <usbiodef.h>
#include <algorithm>
#include <set>
#include <cstdio>

#pragma comment(lib, "winusb.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "ole32.lib")

std::string wtoutf8(const std::wstring &w)
{
    if (w.empty()) {
        return {};
    }
    int         n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring utf8tow(const std::string &s)
{
    if (s.empty()) {
        return {};
    }
    int          n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

std::wstring lastErr(DWORD e)
{
    LPWSTR buf = nullptr;
    DWORD  n =
            FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                           nullptr,
                           e,
                           MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                           (LPWSTR)&buf,
                           0,
                           nullptr);
    std::wstring s = n ? std::wstring(buf, n) : L"";
    if (buf) {
        LocalFree(buf);
    }
    wchar_t tail[32];
    swprintf(tail, 32, L" (0x%08lX)", e);
    while (!s.empty() && (s.back() == L'\r' || s.back() == L'\n' || s.back() == L' ')) {
        s.pop_back();
    }
    return s + tail;
}

static bool parseVidPid(const std::wstring &path, uint16_t &vid, uint16_t &pid)
{
    std::wstring p = path;
    std::transform(p.begin(), p.end(), p.begin(), ::towlower);
    auto v = p.find(L"vid_");
    auto d = p.find(L"pid_");
    if (v == std::wstring::npos || d == std::wstring::npos) {
        return false;
    }
    vid = (uint16_t)wcstoul(p.substr(v + 4, 4).c_str(), nullptr, 16);
    pid = (uint16_t)wcstoul(p.substr(d + 4, 4).c_str(), nullptr, 16);
    return true;
}

// ---- WinUSB interface discovery (composite-safe) ---------------------------
// A PL27A1 cable is usually a composite device (data interface + a virtual CD).
// winusb.sys binds to the DATA interface, a child devnode, which registers its
// own device-interface GUID. We must open THAT path, not the composite parent
// (GUID_DEVINTERFACE_USB_DEVICE) -- opening the parent makes WinUsb_Initialize
// fail with ERROR_NOT_ENOUGH_MEMORY (0x8).

static std::wstring drvService(DEVINST d)
{
    wchar_t buf[256]{};
    ULONG   len = sizeof(buf), type = 0;
    if (CM_Get_DevNode_Registry_PropertyW(d, CM_DRP_SERVICE, &type, buf, &len, 0) == CR_SUCCESS) {
        return buf;
    }
    return L"";
}

static std::vector<GUID> ifaceGuids(DEVINST d)
{
    std::vector<GUID> out;
    // DeviceInterfaceGUIDs live in the hardware key (Device Parameters); some
    // drivers use the software key. Try hardware first, then software.
    for (ULONG where : {(ULONG)CM_REGISTRY_HARDWARE, (ULONG)CM_REGISTRY_SOFTWARE}) {
        HKEY k = nullptr;
        if (CM_Open_DevNode_Key(d, KEY_READ, 0, RegDisposition_OpenExisting, &k, where) != CR_SUCCESS) {
            continue;
        }
        for (const wchar_t *name : {L"DeviceInterfaceGUIDs", L"DeviceInterfaceGUID"}) {
            DWORD type = 0, cb = 0;
            if (RegQueryValueExW(k, name, nullptr, &type, nullptr, &cb) != ERROR_SUCCESS || !cb) {
                continue;
            }
            std::vector<wchar_t> buf(cb / sizeof(wchar_t) + 2, 0);
            if (RegQueryValueExW(k, name, nullptr, &type, (LPBYTE)buf.data(), &cb) != ERROR_SUCCESS) {
                continue;
            }
            for (const wchar_t *p = buf.data(); *p; p += wcslen(p) + 1) {
                GUID g;
                if (CLSIDFromString(p, &g) == NOERROR) {
                    out.push_back(g);
                }
            }
        }
        RegCloseKey(k);
        if (!out.empty()) {
            break;
        }
    }
    return out;
}

static std::wstring instanceId(DEVINST d)
{
    ULONG len = 0;
    if (CM_Get_Device_ID_Size(&len, d, 0) != CR_SUCCESS) {
        return L"";
    }
    std::vector<wchar_t> buf(len + 1, 0);
    if (CM_Get_Device_IDW(d, buf.data(), len + 1, 0) != CR_SUCCESS) {
        return L"";
    }
    return buf.data();
}

static void pathsForGuidNode(const GUID &g, const std::wstring &id, std::vector<std::wstring> &out)
{
    ULONG len = 0;
    auto *pid = const_cast<wchar_t *>(id.c_str());
    if (CM_Get_Device_Interface_List_SizeW(&len, (LPGUID)&g, pid, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS ||
        len < 2) {
        return;
    }
    std::vector<wchar_t> buf(len, 0);
    if (CM_Get_Device_Interface_ListW((LPGUID)&g, pid, buf.data(), len, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) !=
        CR_SUCCESS) {
        return;
    }
    for (const wchar_t *p = buf.data(); *p; p += wcslen(p) + 1) {
        out.push_back(p);
    }
}

static void collectWinusb(DEVINST d, std::vector<std::wstring> &out)
{
    if (_wcsicmp(drvService(d).c_str(), L"WinUSB") == 0) {
        std::wstring id = instanceId(d);
        for (auto &g : ifaceGuids(d)) {
            pathsForGuidNode(g, id, out);
        }
    }
    DEVINST c;
    if (CM_Get_Child(&c, d, 0) == CR_SUCCESS) {
        do {
            collectWinusb(c, out);
        } while (CM_Get_Sibling(&c, c, 0) == CR_SUCCESS);
    }
}

std::vector<DeviceInfo> UsbDevice::list(uint16_t vid)
{
    std::vector<std::wstring> paths;
    HDEVINFO                  di = SetupDiGetClassDevsW(
            &GUID_DEVINTERFACE_USB_DEVICE, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (di != INVALID_HANDLE_VALUE) {
        SP_DEVICE_INTERFACE_DATA ifd{};
        ifd.cbSize = sizeof(ifd);
        for (DWORD i = 0; SetupDiEnumDeviceInterfaces(di, nullptr, &GUID_DEVINTERFACE_USB_DEVICE, i, &ifd); ++i) {
            DWORD req = 0;
            SetupDiGetDeviceInterfaceDetailW(di, &ifd, nullptr, 0, &req, nullptr);
            if (!req) {
                continue;
            }
            std::vector<BYTE> buf(req);
            auto              d = reinterpret_cast<PSP_DEVICE_INTERFACE_DETAIL_DATA_W>(buf.data());
            d->cbSize           = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
            SP_DEVINFO_DATA dd{};
            dd.cbSize = sizeof(dd);
            if (!SetupDiGetDeviceInterfaceDetailW(di, &ifd, d, req, nullptr, &dd)) {
                continue;
            }
            uint16_t v = 0, p = 0;
            parseVidPid(d->DevicePath, v, p);
            if (vid && v != vid) {
                continue;
            }
            collectWinusb(dd.DevInst, paths); // parent + children; keeps only WinUSB nodes
        }
        SetupDiDestroyDeviceInfoList(di);
    }

    std::vector<DeviceInfo> out;
    std::set<std::wstring>  seen;
    for (auto &path : paths) {
        if (!seen.insert(path).second) {
            continue;
        }
        DeviceInfo info;
        info.path = path;
        parseVidPid(path, info.vid, info.pid);
        out.push_back(std::move(info));
    }
    return out;
}

UsbDevice::~UsbDevice()
{
    close();
}

bool UsbDevice::valid() const
{
    return wu_ != nullptr;
}

void UsbDevice::close()
{
    if (wu_) {
        WinUsb_Free(wu_);
        wu_ = nullptr;
    }
    if (h_ != INVALID_HANDLE_VALUE) {
        CloseHandle(h_);
        h_ = INVALID_HANDLE_VALUE;
    }
    if (hEvtIn_) {
        CloseHandle(hEvtIn_);
        hEvtIn_ = nullptr;
    }
    if (hEvtOut_) {
        CloseHandle(hEvtOut_);
        hEvtOut_ = nullptr;
    }
    epIn_ = epOut_ = 0;
}

bool UsbDevice::initPipes(std::wstring *err)
{
    USB_INTERFACE_DESCRIPTOR id{};
    if (!WinUsb_QueryInterfaceSettings(wu_, 0, &id)) {
        if (err) {
            *err = L"QueryInterfaceSettings: " + lastErr();
        }
        return false;
    }
    bool gotIn = false, gotOut = false;
    for (UCHAR i = 0; i < id.bNumEndpoints; ++i) {
        WINUSB_PIPE_INFORMATION pi{};
        if (!WinUsb_QueryPipe(wu_, 0, i, &pi)) {
            continue;
        }
        if (pi.PipeType != UsbdPipeTypeBulk) {
            continue;
        }
        if (USB_ENDPOINT_DIRECTION_IN(pi.PipeId) && !gotIn) {
            epIn_  = pi.PipeId;
            inMax_ = pi.MaximumPacketSize;
            gotIn  = true;
        } else if (!USB_ENDPOINT_DIRECTION_IN(pi.PipeId) && !gotOut) {
            epOut_  = pi.PipeId;
            outMax_ = pi.MaximumPacketSize;
            gotOut  = true;
        }
    }
    if (!gotIn || !gotOut) {
        if (err) {
            *err = L"device has no bulk IN/OUT pipe pair";
        }
        return false;
    }

    trace::log("pipes: in 0x%02x (packet %u), out 0x%02x (packet %u)", epIn_, inMax_, epOut_, outMax_);

    ULONG tmo = 0;
    UCHAR on  = 1;
    WinUsb_SetPipePolicy(wu_, epIn_, PIPE_TRANSFER_TIMEOUT, sizeof(tmo), &tmo);
    WinUsb_SetPipePolicy(wu_, epIn_, AUTO_CLEAR_STALL, sizeof(on), &on);
    WinUsb_SetPipePolicy(wu_, epIn_, ALLOW_PARTIAL_READS, sizeof(on), &on);
    WinUsb_SetPipePolicy(wu_, epOut_, PIPE_TRANSFER_TIMEOUT, sizeof(tmo), &tmo);
    WinUsb_SetPipePolicy(wu_, epOut_, SHORT_PACKET_TERMINATE, sizeof(on), &on);

    UCHAR off = 0;
    WinUsb_SetPowerPolicy(wu_, AUTO_SUSPEND, sizeof(off), &off);

    hEvtIn_  = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    hEvtOut_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    return hEvtIn_ && hEvtOut_;
}

bool UsbDevice::open(const std::wstring &path, std::wstring *err)
{
    close();
    noWrites_ = false;
    h_        = CreateFileW(path.c_str(),
                     GENERIC_READ | GENERIC_WRITE,
                     FILE_SHARE_READ | FILE_SHARE_WRITE,
                     nullptr,
                     OPEN_EXISTING,
                     FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
                     nullptr);
    if (h_ == INVALID_HANDLE_VALUE) {
        if (err) {
            *err = L"CreateFile: " + lastErr();
        }
        return false;
    }
    if (!WinUsb_Initialize(h_, &wu_)) {
        if (err) {
            *err = L"WinUsb_Initialize: " + lastErr();
        }
        CloseHandle(h_);
        h_ = INVALID_HANDLE_VALUE;
        return false;
    }
    if (!initPipes(err)) {
        close();
        return false;
    }
    return true;
}

bool UsbDevice::openByVidPid(uint16_t                     vid,
                             const std::vector<uint16_t> &pids,
                             std::wstring                *chosenPath,
                             std::wstring                *err)
{
    auto devs = list(vid);
    if (devs.empty()) {
        wchar_t vh[16];
        swprintf(vh, 16, L"%04X", vid);
        if (err) {
            *err = L"no WinUSB-bound interface for VID_" + std::wstring(vh) +
                   L". Run 'install' to bind the cable's data interface (replug after).";
        }
        return false;
    }
    std::wstring lastE = L"no matching PID";
    for (auto &d : devs) {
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
        lastE = e;
    }
    if (err) {
        *err = lastE;
    }
    return false;
}

int UsbDevice::read(uint8_t *buf, size_t cap, uint32_t timeoutMs, std::wstring *err)
{
    if (!wu_) {
        if (err) {
            *err = L"not open";
        }
        return -1;
    }
    OVERLAPPED ov{};
    ov.hEvent = hEvtIn_;
    ResetEvent(hEvtIn_);
    ULONG got = 0;
    if (WinUsb_ReadPipe(wu_, epIn_, buf, (ULONG)cap, &got, &ov)) {
        trace::bytes("in", buf, got);
        return (int)got;
    }
    if (GetLastError() != ERROR_IO_PENDING) {
        if (err) {
            *err = L"ReadPipe: " + lastErr();
        }
        return -1;
    }
    DWORD w = WaitForSingleObject(hEvtIn_, timeoutMs);
    if (w == WAIT_TIMEOUT) {
        WinUsb_AbortPipe(wu_, epIn_);
        WaitForSingleObject(hEvtIn_, INFINITE);
        // A transfer can complete in the race between the wait expiring and the
        // abort. Return any bytes it received instead of dropping them: losing
        // them desyncs the framer and corrupts the tunneled stream (RDP 0xc06).
        ULONG g2 = 0;
        WinUsb_GetOverlappedResult(wu_, &ov, &g2, FALSE);
        if (g2) {
            trace::bytes("in", buf, g2);
        }
        return (int)g2;
    }
    if (!WinUsb_GetOverlappedResult(wu_, &ov, &got, FALSE)) {
        DWORD e = GetLastError();
        if (e == ERROR_OPERATION_ABORTED) {
            return 0;
        }
        if (err) {
            *err = L"GetOverlappedResult(in): " + lastErr(e);
        }
        return -1;
    }
    trace::bytes("in", buf, got);
    return (int)got;
}

bool UsbDevice::write(const uint8_t *data, size_t len, std::wstring *err, uint32_t timeoutMs)
{
    trace::bytes("out", data, len);
    if (!wu_) {
        if (err) {
            *err = L"not open";
        }
        return false;
    }
    size_t off = 0;
    while (off < len) {
        if (noWrites_) {
            if (err) {
                *err = L"WritePipe: cancelled";
            }
            return false;
        }
        OVERLAPPED ov{};
        ov.hEvent = hEvtOut_;
        ResetEvent(hEvtOut_);
        ULONG sent  = 0;
        ULONG chunk = (ULONG)std::min<size_t>(len - off, 0x100000);
        BOOL  ok    = WinUsb_WritePipe(wu_, epOut_, const_cast<uint8_t *>(data + off), chunk, &sent, &ov);
        if (!ok) {
            if (GetLastError() != ERROR_IO_PENDING) {
                if (err) {
                    *err = L"WritePipe: " + lastErr();
                }
                return false;
            }
            const ULONGLONG end = GetTickCount64() + timeoutMs;
            DWORD           w;
            while ((w = WaitForSingleObject(hEvtOut_, 50)) == WAIT_TIMEOUT && !noWrites_ && GetTickCount64() < end) {
            }
            if (w == WAIT_TIMEOUT) {
                WinUsb_AbortPipe(wu_, epOut_);
                WaitForSingleObject(hEvtOut_, INFINITE);
                trace::log("out: given up, the cable takes no data");
                if (err) {
                    *err = noWrites_ ? L"WritePipe: cancelled" : L"WritePipe: timeout (peer not reading)";
                }
                return false;
            }
            if (!WinUsb_GetOverlappedResult(wu_, &ov, &sent, FALSE)) {
                if (err) {
                    *err = L"GetOverlappedResult(out): " + lastErr();
                }
                WinUsb_ResetPipe(wu_, epOut_); // so that the next write can work
                return false;
            }
        }
        off += sent;
    }
    return true;
}
