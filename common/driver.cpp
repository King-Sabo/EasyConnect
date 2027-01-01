// Self-contained WinUSB self-install. Generates a WinUSB INF, builds a SHA256
// catalog with the in-box New-FileCatalog cmdlet, self-signs it with a generated
// code-signing cert trusted machine-wide, and binds it with pnputil, with no
// external deps. Requires admin (self-elevates) and Windows 10 1809+.
#include "driver.h"
#include "device.h" // wtoutf8, lastErr
#include <windows.h>
#include <wincrypt.h>
#include <objbase.h>
#include <shellapi.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <string>
#include <vector>
#include <regex>
#include <cstdio>

#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")

namespace
{
constexpr uint16_t kVid = 0x067B;
inline bool        pidMatch(uint16_t p)
{
    return p == 0x27A7 || p == 0x27A1;
}

const wchar_t *kKeyContainer = L"EasyConnectWinUSB";
const wchar_t *kCertSubject  = L"CN=EasyConnect Self-Signed (WinUSB)";
const wchar_t *kClassGuid    = L"{88BAE032-5A81-49f0-BC3D-A4FF138216D6}"; // USBDevice

std::wstring widen(const std::string &s)
{
    return std::wstring(s.begin(), s.end());
}

int runCapture(const std::wstring &cmd, std::string &out)
{
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE              rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        return -1;
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{};
    si.cb         = sizeof(si);
    si.dwFlags    = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError  = wr;
    PROCESS_INFORMATION  pi{};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    if (!CreateProcessW(nullptr, buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(rd);
        CloseHandle(wr);
        return -1;
    }
    CloseHandle(wr);
    char  t[4096];
    DWORD n = 0;
    while (ReadFile(rd, t, sizeof(t), &n, nullptr) && n) {
        out.append(t, n);
    }
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (int)code;
}

std::wstring certThumbprint(PCCERT_CONTEXT cert)
{
    BYTE  hash[20];
    DWORD cb = sizeof(hash);
    if (!CertGetCertificateContextProperty(cert, CERT_HASH_PROP_ID, hash, &cb)) {
        return L"";
    }
    static const wchar_t *H = L"0123456789ABCDEF";
    std::wstring          s;
    for (DWORD i = 0; i < cb; ++i) {
        s += H[hash[i] >> 4];
        s += H[hash[i] & 0xF];
    }
    return s;
}

std::wstring tempDir()
{
    wchar_t t[MAX_PATH];
    GetTempPathW(MAX_PATH, t);
    std::wstring d = std::wstring(t) + L"EasyConnectWinUSB";
    CreateDirectoryW(d.c_str(), nullptr);
    return d;
}

// Find the cable's data interface hardware id (prefers the vendor-class MI_xx).
bool findTarget(int mi, std::wstring &hwid, std::wstring &friendly, std::wstring *err)
{
    HDEVINFO di = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_PRESENT | DIGCF_ALLCLASSES);
    if (di == INVALID_HANDLE_VALUE) {
        if (err) {
            *err = L"SetupDiGetClassDevs failed";
        }
        return false;
    }
    SP_DEVINFO_DATA dd{};
    dd.cbSize = sizeof(dd);
    // Preference: vendor-class (FF) > any non-storage > storage (last resort).
    std::wstring hVendor, hOther, hStorage, nVendor, nOther, nStorage;
    for (DWORD i = 0; SetupDiEnumDeviceInfo(di, i, &dd); ++i) {
        auto getMsz = [&](DWORD prop) {
            std::vector<wchar_t> b(1024);
            DWORD                rt = 0;
            if (!SetupDiGetDeviceRegistryPropertyW(
                        di, &dd, prop, &rt, (PBYTE)b.data(), (DWORD)(b.size() * sizeof(wchar_t)), nullptr)) {
                return std::wstring();
            }
            return std::wstring(b.data());
        };
        std::wstring hw = getMsz(SPDRP_HARDWAREID);
        if (hw.empty()) {
            continue;
        }
        std::wstring low = hw;
        for (auto &c : low) {
            c = (wchar_t)towlower(c);
        }
        wchar_t vp[32];
        swprintf(vp, 32, L"vid_%04x", kVid);
        if (low.find(vp) == std::wstring::npos) {
            continue;
        }
        if (low.find(L"pid_27a7") == std::wstring::npos && low.find(L"pid_27a1") == std::wstring::npos) {
            continue;
        }
        if (mi >= 0) {
            wchar_t want[8];
            swprintf(want, 8, L"&mi_%02x", mi);
            if (low.find(want) == std::wstring::npos) {
                continue;
            }
        }
        std::wstring cl = getMsz(SPDRP_COMPATIBLEIDS);
        for (auto &c : cl) {
            c = (wchar_t)towlower(c);
        }
        bool         isVendor  = cl.find(L"class_ff") != std::wstring::npos;
        bool         isStorage = cl.find(L"class_08") != std::wstring::npos;
        std::wstring name      = getMsz(SPDRP_FRIENDLYNAME);
        if (name.empty()) {
            name = getMsz(SPDRP_DEVICEDESC);
        }
        if (isVendor) {
            if (hVendor.empty()) {
                hVendor = hw;
                nVendor = name;
            }
        } else if (isStorage) {
            if (hStorage.empty()) {
                hStorage = hw;
                nStorage = name;
            }
        } else {
            if (hOther.empty()) {
                hOther = hw;
                nOther = name;
            }
        }
    }
    SetupDiDestroyDeviceInfoList(di);
    if (!hVendor.empty()) {
        hwid     = hVendor;
        friendly = nVendor;
        return true;
    }
    if (!hOther.empty()) {
        hwid     = hOther;
        friendly = nOther;
        return true;
    }
    if (!hStorage.empty()) {
        hwid     = hStorage;
        friendly = nStorage;
        return true;
    } // mass-storage: last resort
    if (err) {
        *err = L"cable not found (VID_067B PID_27A7/27A1). Plugged in?";
    }
    return false;
}

bool writeInf(const std::wstring &dir, const std::wstring &hwid, std::wstring &infPath, std::wstring *err)
{
    GUID g;
    CoCreateGuid(&g);
    wchar_t gs[64];
    StringFromGUID2(g, gs, 64);
    std::wstring inf = L"[Version]\r\n"
                       L"Signature=\"$WINDOWS NT$\"\r\n"
                       L"Class=USBDevice\r\n"
                       L"ClassGuid=" +
                       std::wstring(kClassGuid) +
                       L"\r\n"
                       L"Provider=%P%\r\n"
                       L"CatalogFile=easyconnect.cat\r\n"
                       L"DriverVer=01/01/2026,1.0.0.0\r\n"
                       L"PnpLockdown=1\r\n\r\n"
                       L"[Manufacturer]\r\n%P%=M,NTamd64,NTarm64\r\n\r\n"
                       L"[M.NTamd64]\r\n%DN%=Inst," +
                       hwid +
                       L"\r\n\r\n"
                       L"[M.NTarm64]\r\n%DN%=Inst," +
                       hwid +
                       L"\r\n\r\n"
                       L"[Inst.NT]\r\nInclude=winusb.inf\r\nNeeds=WINUSB.NT\r\n\r\n"
                       L"[Inst.NT.Services]\r\nInclude=winusb.inf\r\nNeeds=WINUSB.NT.Services\r\n\r\n"
                       L"[Inst.NT.HW]\r\nAddReg=HWReg\r\n\r\n"
                       L"[HWReg]\r\nHKR,,DeviceInterfaceGUIDs,0x10000,\"" +
                       std::wstring(gs) +
                       L"\"\r\n"
                       // Allow SYSTEM, Administrators and all users to open the device (no elevation needed).
                       L"HKR,,Security,,\"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;WD)\"\r\n\r\n"
                       L"[Strings]\r\nP=\"EasyConnect\"\r\nDN=\"EasyConnect Cable (WinUSB)\"\r\n";
    infPath  = dir + L"\\easyconnect.inf";
    HANDLE f = CreateFileW(infPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        if (err) {
            *err = L"cannot write INF";
        }
        return false;
    }
    DWORD         w      = 0;
    unsigned char bom[2] = {0xFF, 0xFE};
    WriteFile(f, bom, 2, &w, nullptr);
    WriteFile(f, inf.data(), (DWORD)(inf.size() * sizeof(wchar_t)), &w, nullptr);
    CloseHandle(f);
    return true;
}

// Self-signed code-signing cert, trusted machine-wide, key reachable for signing.
PCCERT_CONTEXT makeCert(std::wstring *err)
{
    HCRYPTPROV prov = 0;
    if (!CryptAcquireContextW(&prov, kKeyContainer, MS_ENH_RSA_AES_PROV_W, PROV_RSA_AES, CRYPT_MACHINE_KEYSET)) {
        CryptAcquireContextW(
                &prov, kKeyContainer, MS_ENH_RSA_AES_PROV_W, PROV_RSA_AES, CRYPT_NEWKEYSET | CRYPT_MACHINE_KEYSET);
    }
    if (!prov) {
        if (err) {
            *err = L"CryptAcquireContext failed (admin?)";
        }
        return nullptr;
    }
    HCRYPTKEY key = 0;
    if (!CryptGetUserKey(prov, AT_SIGNATURE, &key)) {
        CryptGenKey(prov, AT_SIGNATURE, (0x0800 << 16), &key); // 2048-bit, non-exportable
    }
    if (key) {
        CryptDestroyKey(key);
    }

    CERT_NAME_BLOB subj{};
    DWORD          cb = 0;
    CertStrToNameW(X509_ASN_ENCODING, kCertSubject, CERT_X500_NAME_STR, nullptr, nullptr, &cb, nullptr);
    std::vector<BYTE> nameBuf(cb);
    CertStrToNameW(X509_ASN_ENCODING, kCertSubject, CERT_X500_NAME_STR, nullptr, nameBuf.data(), &cb, nullptr);
    subj.cbData = cb;
    subj.pbData = nameBuf.data();

    LPSTR             ekuOid[] = {(LPSTR)szOID_PKIX_KP_CODE_SIGNING};
    CERT_ENHKEY_USAGE eku{1, ekuOid};
    DWORD             ekuCb = 0;
    CryptEncodeObject(X509_ASN_ENCODING, X509_ENHANCED_KEY_USAGE, &eku, nullptr, &ekuCb);
    std::vector<BYTE> ekuBuf(ekuCb);
    CryptEncodeObject(X509_ASN_ENCODING, X509_ENHANCED_KEY_USAGE, &eku, ekuBuf.data(), &ekuCb);
    CERT_EXTENSION ext{};
    ext.pszObjId     = (LPSTR)szOID_ENHANCED_KEY_USAGE;
    ext.fCritical    = FALSE;
    ext.Value.cbData = ekuCb;
    ext.Value.pbData = ekuBuf.data();
    CERT_EXTENSIONS exts{1, &ext};

    CRYPT_KEY_PROV_INFO kpi{};
    kpi.pwszContainerName = (LPWSTR)kKeyContainer;
    kpi.pwszProvName      = (LPWSTR)MS_ENH_RSA_AES_PROV_W;
    kpi.dwProvType        = PROV_RSA_AES;
    kpi.dwFlags           = CRYPT_MACHINE_KEYSET;
    kpi.dwKeySpec         = AT_SIGNATURE;
    CRYPT_ALGORITHM_IDENTIFIER algo{};
    algo.pszObjId = (LPSTR)szOID_RSA_SHA256RSA;
    SYSTEMTIME st;
    GetSystemTime(&st);
    SYSTEMTIME en = st;
    en.wYear      = (WORD)(en.wYear + 10);

    PCCERT_CONTEXT cert = CertCreateSelfSignCertificate(prov, &subj, 0, &kpi, &algo, &st, &en, &exts);
    CryptReleaseContext(prov, 0);
    if (!cert) {
        if (err) {
            *err = L"CertCreateSelfSignCertificate failed";
        }
        return nullptr;
    }

    for (const wchar_t *storeName : {L"Root", L"TrustedPublisher", L"My"}) {
        HCERTSTORE s = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, CERT_SYSTEM_STORE_LOCAL_MACHINE, storeName);
        if (s) {
            CertAddCertificateContextToStore(s, cert, CERT_STORE_ADD_REPLACE_EXISTING, nullptr);
            CertCloseStore(s, 0);
        }
    }
    return cert;
}

// Remove our self-signed cert from the machine stores and delete its key container.
void removeCert()
{
    for (const wchar_t *storeName : {L"Root", L"TrustedPublisher", L"My"}) {
        HCERTSTORE s = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, CERT_SYSTEM_STORE_LOCAL_MACHINE, storeName);
        if (!s) {
            continue;
        }
        for (;;) {
            PCCERT_CONTEXT c = CertFindCertificateInStore(
                    s, X509_ASN_ENCODING, 0, CERT_FIND_SUBJECT_STR, L"EasyConnect Self-Signed (WinUSB)", nullptr);
            if (!c) {
                break;
            }
            CertDeleteCertificateFromStore(c); // frees the context
        }
        CertCloseStore(s, 0);
    }
    HCRYPTPROV p = 0;
    CryptAcquireContextW(
            &p, kKeyContainer, MS_ENH_RSA_AES_PROV_W, PROV_RSA_AES, CRYPT_DELETEKEYSET | CRYPT_MACHINE_KEYSET);
}
} // namespace

bool drv::isElevated()
{
    HANDLE t = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) {
        return false;
    }
    TOKEN_ELEVATION e{};
    DWORD           cb = 0;
    BOOL            ok = GetTokenInformation(t, TokenElevation, &e, sizeof(e), &cb);
    CloseHandle(t);
    return ok && e.TokenIsElevated;
}

int drv::relaunchElevated(const wchar_t *arg)
{
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    SHELLEXECUTEINFOW si{};
    si.cbSize       = sizeof(si);
    si.fMask        = SEE_MASK_NOCLOSEPROCESS;
    si.lpVerb       = L"runas";
    si.lpFile       = exe;
    si.lpParameters = arg;
    si.nShow        = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&si) || !si.hProcess) {
        return -1;
    }
    WaitForSingleObject(si.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(si.hProcess, &code);
    CloseHandle(si.hProcess);
    return (int)code;
}

bool drv::install(std::wstring *log, std::wstring *err, int mi)
{
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    std::wstring hwid, friendly;
    if (!findTarget(mi, hwid, friendly, err)) {
        return false;
    }

    std::wstring dir     = tempDir(), infPath;
    std::wstring catPath = dir + L"\\easyconnect.cat";
    DeleteFileW(catPath.c_str());
    if (!writeInf(dir, hwid, infPath, err)) {
        return false;
    }

    PCCERT_CONTEXT cert = makeCert(err);
    if (!cert) {
        return false;
    }
    std::wstring tp = certThumbprint(cert);
    CertFreeCertificateContext(cert);
    if (tp.empty()) {
        if (err) {
            *err = L"certThumbprint failed";
        }
        return false;
    }

    // Build the SHA256 catalog over the INF with the in-box cmdlet, then sign it.
    std::wstring ps =
            L"powershell -NoProfile -ExecutionPolicy Bypass -Command \""
            L"$ErrorActionPreference='Stop';"
            L"New-FileCatalog -Path '" +
            infPath + L"' -CatalogFilePath '" + catPath +
            L"' -CatalogVersion 2 | Out-Null;"
            L"$c=Get-ChildItem Cert:\\LocalMachine\\My | ? { $_.Thumbprint -eq '" +
            tp +
            L"' } | Select-Object -First 1;"
            L"if(-not $c){ Write-Output 'NOCERT'; exit 2 };"
            L"$r=Set-AuthenticodeSignature -FilePath '" +
            catPath +
            L"' -Certificate $c -HashAlgorithm SHA256;"
            L"$g=Get-AuthenticodeSignature -FilePath '" +
            catPath +
            L"';"
            L"Write-Output ('cat=' + $r.Status + ' get=' + $g.Status + ' signer=' + [bool]$g.SignerCertificate);"
            L"if(-not $g.SignerCertificate){ exit 3 };"
            L"exit 0\"";
    std::string out;
    int         rc = runCapture(ps, out);
    fwprintf(stderr, L"[cat] %hs\n", out.c_str());
    if (rc != 0) {
        if (err) {
            *err = L"catalog build/sign failed (code " + std::to_wstring(rc) + L")";
        }
        return false;
    }

    std::wstring cmd = L"pnputil /add-driver \"" + infPath + L"\" /install";
    rc               = runCapture(cmd, out);
    if (rc != 0 && rc != 3010) {
        if (err) {
            *err = L"pnputil /add-driver failed (code " + std::to_wstring(rc) + L"). hwid=" + hwid + L"\n" + widen(out);
        }
        return false;
    }
    if (log) {
        *log = L"bound WinUSB to " + (friendly.empty() ? hwid : friendly) + L" [" + hwid + L"]" +
               (rc == 3010 ? L" (reboot recommended)" : L"");
    }
    return true;
}

bool drv::uninstall(std::wstring *log, std::wstring *err)
{
    std::string out;
    if (runCapture(L"pnputil /enum-drivers", out) < 0) {
        if (err) {
            *err = L"pnputil enum failed";
        }
        return false;
    }
    std::vector<std::string> oems;
    size_t                   start = 0;
    for (size_t i = 0; i <= out.size(); ++i) {
        bool brk = (i == out.size()) ||
                   (out[i] == '\n' && i + 1 < out.size() && (out[i + 1] == '\r' || out[i + 1] == '\n'));
        if (!brk) {
            continue;
        }
        std::string block = out.substr(start, i - start);
        start             = i + 1;
        std::string low   = block;
        for (auto &c : low) {
            c = (char)tolower((unsigned char)c);
        }
        if (low.find("easyconnect.inf") == std::string::npos) {
            continue;
        }
        std::smatch m;
        std::regex  re("oem[0-9]+\\.inf", std::regex::icase);
        if (std::regex_search(block, m, re)) {
            oems.push_back(m.str());
        }
    }
    int failed = 0;
    for (auto &oem : oems) {
        std::wstring cmd = L"pnputil /delete-driver " + widen(oem) + L" /uninstall /force";
        std::string  o;
        if (runCapture(cmd, o) != 0) {
            ++failed;
        }
    }
    removeCert(); // also drop the self-signed cert + key container
    if (failed) {
        if (err) {
            *err = L"some packages failed to remove (cert/key removed)";
        }
        return false;
    }
    if (log) {
        *log = oems.empty() ? L"no driver package found; removed self-signed cert/key if present"
                            : L"removed EasyConnect WinUSB package(s), self-signed cert and key container";
    }
    return true;
}

int drv::handleCli(int argc, wchar_t **argv)
{
    bool inst = false, uninst = false;
    int  mi = -1;
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"install" || a == L"--install") {
            inst = true;
        } else if (a == L"uninstall" || a == L"--uninstall") {
            uninst = true;
        } else if (a == L"--mi" && i + 1 < argc) {
            mi = _wtoi(argv[++i]);
        }
    }
    if (!inst && !uninst) {
        return -2;
    }
    if (!isElevated()) {
        std::wstring a = inst ? L"install" : L"uninstall";
        if (inst && mi >= 0) {
            a += L" --mi " + std::to_wstring(mi);
        }
        return relaunchElevated(a.c_str());
    }
    std::wstring lg, er;
    bool         ok = inst ? install(&lg, &er, mi) : uninstall(&lg, &er);
    if (ok) {
        wprintf(L"%s\n", lg.c_str());
    } else {
        fwprintf(stderr, L"%s failed: %s\n", inst ? L"install" : L"uninstall", er.c_str());
    }
    return ok ? 0 : 1;
}
