#pragma once
// Thin loader for Wintun (WireGuard's signed userland TUN). We link nothing at
// build time; wintun.dll is loaded at run time and must sit next to EasyTun.exe
// (or in System32). The DLL carries the signed .sys as a resource and installs
// it on WintunCreateAdapter -- that step needs administrator rights.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <string>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "device.h" // lastErr

#pragma comment(lib, "iphlpapi.lib")

class TunAdapter
{
  public:
    TunAdapter()                              = default;
    TunAdapter(const TunAdapter &)            = delete;
    TunAdapter &operator=(const TunAdapter &) = delete;
    ~TunAdapter()
    {
        stop();
        if (adapter_ && pClose_) {
            pClose_(adapter_);
        }
        if (dll_) {
            FreeLibrary(dll_);
        }
    }

    bool open(std::wstring *err)
    {
        return load(err) && create(L"EasyTun", err);
    }

    std::wstring name() const
    {
        return L"EasyTun";
    }

    // One packet the OS routed into the tunnel. 1 = packet, 0 = timeout, -1 = error.
    int recvPacket(std::vector<uint8_t> &pkt, uint32_t timeoutMs)
    {
        for (int attempt = 0; attempt < 2; ++attempt) {
            DWORD sz = 0;
            if (BYTE *p = pRecv_(session_, &sz)) {
                pkt.assign(p, p + sz);
                pRelease_(session_, p);
                return 1;
            }
            if (GetLastError() != ERROR_NO_MORE_ITEMS) {
                return -1;
            }
            if (attempt == 0 && WaitForSingleObject(pWaitEv_(session_), timeoutMs) != WAIT_OBJECT_0) {
                return 0;
            }
        }
        return 0;
    }

    // Inject one packet into the stack; dropped if the ring is full.
    void sendPacket(const uint8_t *p, size_t n)
    {
        if (BYTE *out = pAlloc_(session_, (DWORD)n)) {
            memcpy(out, p, n);
            pSend_(session_, out);
        }
    }

    bool load(std::wstring *err)
    {
        dll_ = LoadLibraryExW(
                L"wintun.dll", nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll_) {
            dll_ = LoadLibraryW(L"wintun.dll");
        }
        if (!dll_) {
            if (err) {
                *err = L"wintun.dll not found (place it next to EasyTun.exe)";
            }
            return false;
        }
        pCreate_  = (CreateAdapter_t)GetProcAddress(dll_, "WintunCreateAdapter");
        pOpen_    = (OpenAdapter_t)GetProcAddress(dll_, "WintunOpenAdapter");
        pClose_   = (CloseAdapter_t)GetProcAddress(dll_, "WintunCloseAdapter");
        pLuid_    = (GetLuid_t)GetProcAddress(dll_, "WintunGetAdapterLUID");
        pStart_   = (StartSession_t)GetProcAddress(dll_, "WintunStartSession");
        pEnd_     = (EndSession_t)GetProcAddress(dll_, "WintunEndSession");
        pWaitEv_  = (GetReadWaitEvent_t)GetProcAddress(dll_, "WintunGetReadWaitEvent");
        pRecv_    = (ReceivePacket_t)GetProcAddress(dll_, "WintunReceivePacket");
        pRelease_ = (ReleaseReceivePacket_t)GetProcAddress(dll_, "WintunReleaseReceivePacket");
        pAlloc_   = (AllocateSendPacket_t)GetProcAddress(dll_, "WintunAllocateSendPacket");
        pSend_    = (SendPacket_t)GetProcAddress(dll_, "WintunSendPacket");
        if (!pCreate_ || !pOpen_ || !pClose_ || !pLuid_ || !pStart_ || !pEnd_ || !pWaitEv_ || !pRecv_ || !pRelease_ ||
            !pAlloc_ || !pSend_) {
            if (err) {
                *err = L"wintun.dll is missing required exports (need a current build)";
            }
            return false;
        }
        return true;
    }

    // Create (or reopen) the adapter and remember its LUID.
    bool create(const std::wstring &name, std::wstring *err)
    {
        adapter_ = pCreate_(name.c_str(), L"EasyTun", nullptr);
        if (!adapter_) {
            adapter_ = pOpen_(name.c_str());
        }
        if (!adapter_) {
            if (err) {
                *err = L"WintunCreateAdapter failed (run elevated): " + lastErr();
            }
            return false;
        }
        pLuid_(adapter_, &luid_);
        return true;
    }

    bool setIp(const std::string &ip, int prefix, std::wstring *err)
    {
        MIB_UNICASTIPADDRESS_ROW row;
        InitializeUnicastIpAddressEntry(&row);
        row.InterfaceLuid           = luid_;
        row.Address.si_family       = AF_INET;
        row.Address.Ipv4.sin_family = AF_INET;
        if (InetPtonA(AF_INET, ip.c_str(), &row.Address.Ipv4.sin_addr) != 1) {
            if (err) {
                *err = L"bad --tun-ip address";
            }
            return false;
        }
        row.OnLinkPrefixLength = (UINT8)prefix;
        row.DadState           = IpDadStatePreferred;
        DWORD r                = CreateUnicastIpAddressEntry(&row);
        if (r != NO_ERROR && r != ERROR_OBJECT_ALREADY_EXISTS) {
            if (err) {
                *err = L"CreateUnicastIpAddressEntry: " + lastErr(r);
            }
            return false;
        }
        return true;
    }

    // Best-effort MTU set; a failure here is not fatal.
    void setMtu(int mtu)
    {
        MIB_IPINTERFACE_ROW row;
        InitializeIpInterfaceEntry(&row);
        row.Family        = AF_INET;
        row.InterfaceLuid = luid_;
        if (GetIpInterfaceEntry(&row) != NO_ERROR) {
            return;
        }
        row.NlMtu            = (ULONG)mtu;
        row.SitePrefixLength = 0; // required when writing an IPv4 interface row
        SetIpInterfaceEntry(&row);
    }

    // Route a destination (CIDR, e.g. "192.168.1.50/32") into the tunnel,
    // on-link via this adapter (Wintun is point-to-point, no next hop / ARP).
    bool addRoute(const std::string &cidr, std::wstring *err)
    {
        std::string ip    = cidr;
        int         plen  = 32;
        size_t      slash = cidr.find('/');
        if (slash != std::string::npos) {
            ip   = cidr.substr(0, slash);
            plen = atoi(cidr.c_str() + slash + 1);
        }
        MIB_IPFORWARD_ROW2 row;
        InitializeIpForwardEntry(&row);
        row.InterfaceLuid                            = luid_;
        row.DestinationPrefix.Prefix.si_family       = AF_INET;
        row.DestinationPrefix.Prefix.Ipv4.sin_family = AF_INET;
        if (InetPtonA(AF_INET, ip.c_str(), &row.DestinationPrefix.Prefix.Ipv4.sin_addr) != 1) {
            if (err) {
                *err = L"bad --route address";
            }
            return false;
        }
        row.DestinationPrefix.PrefixLength = (UINT8)plen;
        row.NextHop.si_family              = AF_INET; // 0.0.0.0 -> on-link
        row.NextHop.Ipv4.sin_family        = AF_INET;
        row.Metric                         = 0;
        row.Protocol                       = static_cast<NL_ROUTE_PROTOCOL>(MIB_IPPROTO_NETMGMT);
        DWORD r                            = CreateIpForwardEntry2(&row);
        if (r != NO_ERROR && r != ERROR_OBJECT_ALREADY_EXISTS) {
            if (err) {
                *err = L"CreateIpForwardEntry2: " + lastErr(r);
            }
            return false;
        }
        return true;
    }

    bool start(std::wstring *err)
    {
        session_ = pStart_(adapter_, 0x400000); // 4 MiB ring
        if (!session_) {
            if (err) {
                *err = L"WintunStartSession: " + lastErr();
            }
            return false;
        }
        return true;
    }
    void stop()
    {
        if (session_ && pEnd_) {
            pEnd_(session_);
            session_ = nullptr;
        }
    }

  private:
    typedef void *(WINAPI *CreateAdapter_t)(LPCWSTR, LPCWSTR, const GUID *);
    typedef void *(WINAPI *OpenAdapter_t)(LPCWSTR);
    typedef void(WINAPI *CloseAdapter_t)(void *);
    typedef void(WINAPI *GetLuid_t)(void *, NET_LUID *);
    typedef void *(WINAPI *StartSession_t)(void *, DWORD);
    typedef void(WINAPI *EndSession_t)(void *);
    typedef HANDLE(WINAPI *GetReadWaitEvent_t)(void *);
    typedef BYTE *(WINAPI *ReceivePacket_t)(void *, DWORD *);
    typedef void(WINAPI *ReleaseReceivePacket_t)(void *, const BYTE *);
    typedef BYTE *(WINAPI *AllocateSendPacket_t)(void *, DWORD);
    typedef void(WINAPI *SendPacket_t)(void *, const BYTE *);

    HMODULE  dll_     = nullptr;
    void    *adapter_ = nullptr;
    void    *session_ = nullptr;
    NET_LUID luid_{};

    CreateAdapter_t        pCreate_  = nullptr;
    OpenAdapter_t          pOpen_    = nullptr;
    CloseAdapter_t         pClose_   = nullptr;
    GetLuid_t              pLuid_    = nullptr;
    StartSession_t         pStart_   = nullptr;
    EndSession_t           pEnd_     = nullptr;
    GetReadWaitEvent_t     pWaitEv_  = nullptr;
    ReceivePacket_t        pRecv_    = nullptr;
    ReleaseReceivePacket_t pRelease_ = nullptr;
    AllocateSendPacket_t   pAlloc_   = nullptr;
    SendPacket_t           pSend_    = nullptr;
};
