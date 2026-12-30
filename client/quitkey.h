#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>

// Finds the local quit keys of EasyClient in the keyboard input: Ctrl-] and
// Ctrl+F12. Ctrl-] cannot be typed on many keyboard layouts (on a German one ']'
// is AltGr+9). A key arrives as
//   - the byte 0x1D (Ctrl-]) or the sequence ESC [ 24 ; 5 ~ (Ctrl+F12), or
//   - ESC [ Vk ; Sc ; Uc ; Kd ; Cs ; Rc _ once a Windows server has switched the
//     Windows console to win32-input-mode.
// A sequence may be split over several reads.
class QuitKey
{
  public:
    // Returns how many of the n bytes come before the quit key; n if there is none.
    size_t scan(const uint8_t *p, size_t n)
    {
        size_t start = 0; // of the current sequence, 0 if in an earlier read
        for (size_t i = 0; i < n && !hit_; ++i) {
            const uint8_t c = p[i];
            if (c == 0x1D) {
                hit_ = true;
                return i;
            }
            if (c == 0x1B) {
                state_ = State::Esc;
                start  = i;
            } else if (state_ == State::Esc) {
                state_ = c == '[' ? State::Csi : State::Text;
                params_.clear();
            } else if (state_ == State::Csi && c >= 0x20 && c < 0x40 && params_.size() < 64) {
                params_ += (char)c;
            } else if (state_ == State::Csi) {
                state_ = State::Text;
                if (isQuit((char)c)) {
                    hit_ = true;
                    return start;
                }
            }
        }
        return n;
    }
    bool hit() const
    {
        return hit_;
    }

  private:
    bool isQuit(char final) const
    {
        if (final == '~') {
            return params_ == "24;5";
        }
        if (final != '_') {
            return false;
        }
        long        v[6] = {0, 0, 0, 0, 0, 1};
        const char *s    = params_.c_str();
        for (long &x : v) {
            char *end = nullptr;
            long  k   = strtol(s, &end, 10);
            if (end != s) {
                x = k;
            }
            if (*end != ';') {
                break;
            }
            s = end + 1;
        }
        const long vk = v[0], ch = v[2], down = v[3], mods = v[4];
        const bool ctrl = mods & 0x0C, altOrShift = mods & 0x13;
        return down == 1 && (ch == 0x1D || (vk == 0x7B && ctrl && !altOrShift));
    }

    enum class State {
        Text,
        Esc,
        Csi
    };
    State       state_ = State::Text;
    std::string params_;
    bool        hit_ = false;
};
