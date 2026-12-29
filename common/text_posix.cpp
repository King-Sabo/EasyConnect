// String and error helpers declared in device.h, for non-Windows builds.
// wchar_t is one UTF-32 code point here.
#include "device.h"
#include <cerrno>
#include <system_error>

std::string wtoutf8(const std::wstring &w)
{
    std::string s;
    s.reserve(w.size());
    for (wchar_t wc : w) {
        uint32_t c = (uint32_t)wc;
        if (c >= 0x110000 || (c >= 0xD800 && c < 0xE000)) {
            c = 0xFFFD;
        }
        if (c < 0x80) {
            s += (char)c;
        } else if (c < 0x800) {
            s += (char)(0xC0 | (c >> 6));
            s += (char)(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            s += (char)(0xE0 | (c >> 12));
            s += (char)(0x80 | ((c >> 6) & 0x3F));
            s += (char)(0x80 | (c & 0x3F));
        } else {
            s += (char)(0xF0 | (c >> 18));
            s += (char)(0x80 | ((c >> 12) & 0x3F));
            s += (char)(0x80 | ((c >> 6) & 0x3F));
            s += (char)(0x80 | (c & 0x3F));
        }
    }
    return s;
}

std::wstring utf8tow(const std::string &s)
{
    std::wstring w;
    w.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        uint8_t  b = (uint8_t)s[i++];
        int      n = b < 0x80 ? 0 : (b >> 5) == 6 ? 1 : (b >> 4) == 14 ? 2 : (b >> 3) == 30 ? 3 : -1;
        uint32_t c = n <= 0 ? b : b & (0x3Fu >> n);
        if (n < 0) {
            c = 0xFFFD;
        }
        for (; n > 0; --n) {
            if (i >= s.size() || ((uint8_t)s[i] & 0xC0) != 0x80) {
                c = 0xFFFD;
                break;
            }
            c = (c << 6) | ((uint8_t)s[i++] & 0x3F);
        }
        w += (wchar_t)c;
    }
    return w;
}

std::wstring lastErr(int e)
{
    return utf8tow(std::generic_category().message(e)) + L" (errno " + std::to_wstring(e) + L")";
}

std::wstring lastErr()
{
    return lastErr(errno);
}
