#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winusb.h>
#include <string>
#include <vector>
#include <cstdint>

struct DeviceInfo {
    std::wstring path;
    uint16_t     vid = 0;
    uint16_t     pid = 0;
    std::wstring desc;
};

// WinUSB host-to-host bridge: first bulk IN/OUT pipe pair as a raw byte transport.
// Single reader thread uses read(); writes are serialized by the caller.
class UsbDevice {
public:
    UsbDevice() = default;
    ~UsbDevice();
    UsbDevice(const UsbDevice&) = delete;
    UsbDevice& operator=(const UsbDevice&) = delete;

    static std::vector<DeviceInfo> list(uint16_t vid = 0);

    bool open(const std::wstring& path, std::wstring* err);
    bool openByVidPid(uint16_t vid, const std::vector<uint16_t>& pids,
                      std::wstring* chosenPath, std::wstring* err);
    void close();
    bool valid() const { return wu_ != nullptr; }

    bool write(const uint8_t* data, size_t len, std::wstring* err);
    int  read(uint8_t* buf, size_t cap, ULONG timeoutMs, std::wstring* err);

private:
    bool initPipes(std::wstring* err);
    HANDLE                   h_     = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE  wu_    = nullptr;
    UCHAR                    epIn_  = 0;
    UCHAR                    epOut_ = 0;
    USHORT                   inMax_  = 512;
    USHORT                   outMax_ = 512;
    HANDLE                   hEvtIn_  = nullptr;
    HANDLE                   hEvtOut_ = nullptr;
};

std::string  wtoutf8(const std::wstring& w);
std::wstring lastErr(DWORD e = GetLastError());
