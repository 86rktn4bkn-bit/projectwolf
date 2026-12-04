// Gamepad input (XInput on Windows) plus keyboard: keystrokes for the developer console
// and a keyboard-to-gamepad mapping for people without a controller.
#include "input.h"
#include "../core/log.h"

#include <deque>
#include <cstring>
#include <algorithm>
#include <mutex>
#include <atomic>
#include <chrono>
#include <vector>
#include <string>
#include <cstdlib>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <xinput.h>
#endif

namespace wolf
{
    static std::mutex s_keyLock;
    static std::deque<Keystroke> s_keys;
    static bool s_keyDown[256] = {};
    static bool s_typing = false;   // console open: keyboard no longer drives the virtual gamepad
    static bool s_blocked = false;  // debug overlay open: keyboard belongs to the overlay
    constexpr size_t kMaxQueuedKeys = 2048;
    static std::atomic<uint32_t> s_packet{ 0 };
    static std::atomic<bool> s_focused{ true };

    // Test hook: WOLF_AUTOPAD="<sec>:<buttons> <sec>:<buttons> ..." presses controller buttons at
    // the given times (each press lasts 0.3 s, overlapping presses combine). Buttons are joined with
    // '+': a b x y start back up down left right lb rb lt rt.
    struct PadEvent { double time; uint16_t buttons; bool lt, rt; };
    static std::vector<PadEvent> s_padScript;
    static std::chrono::steady_clock::time_point s_inputStart;

    void InputInit()
    {
        s_inputStart = std::chrono::steady_clock::now();
        const char* script = getenv("WOLF_AUTOPAD");
        if (!script) return;
        std::string all = script;
        size_t pos = 0;
        while (pos < all.size())
        {
            size_t end = all.find(' ', pos);
            if (end == std::string::npos) end = all.size();
            std::string item = all.substr(pos, end - pos);
            pos = end + 1;
            size_t colon = item.find(':');
            if (colon == std::string::npos) continue;
            PadEvent e{ atof(item.substr(0, colon).c_str()), 0, false, false };
            std::string names = item.substr(colon + 1) + "+";
            size_t p = 0;
            while (p < names.size())
            {
                size_t q = names.find('+', p);
                std::string n = names.substr(p, q - p);
                p = q + 1;
                if (n == "a") e.buttons |= kPadA; else if (n == "b") e.buttons |= kPadB;
                else if (n == "x") e.buttons |= kPadX; else if (n == "y") e.buttons |= kPadY;
                else if (n == "start") e.buttons |= kPadStart; else if (n == "back") e.buttons |= kPadBack;
                else if (n == "up") e.buttons |= kPadUp; else if (n == "down") e.buttons |= kPadDown;
                else if (n == "left") e.buttons |= kPadLeft; else if (n == "right") e.buttons |= kPadRight;
                else if (n == "lb") e.buttons |= kPadLB; else if (n == "rb") e.buttons |= kPadRB;
                else if (n == "lt") e.lt = true; else if (n == "rt") e.rt = true;
            }
            s_padScript.push_back(e);
        }
        LOGI("WOLF_AUTOPAD: %zu events", s_padScript.size());
    }

    void InputSetKeyboardFocus(bool focused)
    {
        s_focused = focused;
        if (!focused)
        {
            std::lock_guard lock(s_keyLock);
            memset(s_keyDown, 0, sizeof(s_keyDown));
        }
    }

    void InputOnKey(uint16_t vk, uint16_t unicode, bool down, bool repeat, uint16_t modifiers)
    {
        std::lock_guard lock(s_keyLock);
        if (s_blocked) return;
        if (vk < 256) s_keyDown[vk] = down;
        if (down && !repeat && vk == 0xC0) s_typing = !s_typing;   // console key (VK_OEM_3)
        if (down && vk == 0x1B) s_typing = false;                   // Escape closes the console
        Keystroke k;
        k.virtualKey = vk;
        k.unicode = unicode;
        k.flags = uint16_t((down ? 1 : 2) | (repeat ? 4 : 0) | modifiers);
        s_keys.push_back(k);
        if (s_keys.size() > kMaxQueuedKeys) s_keys.pop_front();
    }

    void InputSetBlocked(bool blocked)
    {
        std::lock_guard lock(s_keyLock);
        s_blocked = blocked;
        memset(s_keyDown, 0, sizeof(s_keyDown));
    }

    // US-layout virtual key for a character, plus whether it needs shift.
    static uint16_t VirtualKeyFor(char c, bool& shift)
    {
        shift = false;
        if (c >= 'a' && c <= 'z') return uint16_t(c - 'a' + 'A');
        if (c >= 'A' && c <= 'Z') { shift = true; return uint16_t(c); }
        if (c >= '0' && c <= '9') return uint16_t(c);
        switch (c)
        {
        case ' ': return 0x20;
        case '-': return 0xBD;
        case '_': shift = true; return 0xBD;
        case '=': return 0xBB;
        case '+': shift = true; return 0xBB;
        case '.': return 0xBE;
        case ',': return 0xBC;
        case '/': return 0xBF;
        case '\\': return 0xDC;
        case ';': return 0xBA;
        case ':': shift = true; return 0xBA;
        case '\'': return 0xDE;
        case '"': shift = true; return 0xDE;
        case '[': return 0xDB;
        case ']': return 0xDD;
        default: return 0;
        }
    }

    void InputSendConsoleCommand(const std::string& command)
    {
        std::lock_guard lock(s_keyLock);
        auto press = [](uint16_t vk, uint16_t ch, bool shift) {
            Keystroke k;
            k.virtualKey = vk;
            k.unicode = ch;
            k.flags = uint16_t(1 | (shift ? 0x08 : 0));   // XINPUT_KEYSTROKE_KEYDOWN | SHIFT
            s_keys.push_back(k);
            k.flags = uint16_t(2 | (shift ? 0x08 : 0));   // KEYUP
            s_keys.push_back(k);
        };
        bool wasOpen = s_typing;
        if (!wasOpen) press(0xC0, '`', false);
        for (char c : command)
        {
            bool shift;
            uint16_t vk = VirtualKeyFor(c, shift);
            press(vk, uint16_t((unsigned char)c), shift);
        }
        press(0x0D, '\r', false);
        // loading a map closes the console by itself; otherwise restore the previous state
        bool loadsMap = command.rfind("devmap ", 0) == 0 || command.rfind("map ", 0) == 0;
        if (!wasOpen && !loadsMap) press(0xC0, '`', false);
        s_typing = wasOpen && !loadsMap;
        while (s_keys.size() > kMaxQueuedKeys) s_keys.pop_front();
    }

    bool InputPopKeystroke(Keystroke& out)
    {
        std::lock_guard lock(s_keyLock);
        if (s_keys.empty()) return false;
        out = s_keys.front();
        s_keys.pop_front();
        return true;
    }

    static GamepadState KeyboardPad()
    {
        GamepadState s;
        std::lock_guard lock(s_keyLock);
        if (!s_focused || s_typing || s_blocked) return s;
        auto k = [](int vk) { return s_keyDown[vk & 0xFF]; };
        // Movement on WASD, look on IJKL, D-pad on the arrow keys (menus), actions on the right hand.
        if (k('W')) s.thumbLY = 32767;
        if (k('S')) s.thumbLY = -32767;
        if (k('A')) s.thumbLX = -32767;
        if (k('D')) s.thumbLX = 32767;
        if (k('I')) s.thumbRY = 32767;
        if (k('K')) s.thumbRY = -32767;
        if (k('J')) s.thumbRX = -32767;
        if (k('L')) s.thumbRX = 32767;
        if (k(0x0D) || k(0x20)) s.buttons |= kPadA;        // Enter / Space
        if (k(0x1B)) s.buttons |= kPadB;                   // Escape
        if (k('E')) s.buttons |= kPadX;
        if (k('R')) s.buttons |= kPadY;
        if (k(0x09)) s.buttons |= kPadBack;                // Tab
        if (k('P')) s.buttons |= kPadStart;
        if (k('Q')) s.buttons |= kPadLB;
        if (k('F')) s.buttons |= kPadRB;
        if (k(0x26)) s.buttons |= kPadUp;                  // arrow keys
        if (k(0x28)) s.buttons |= kPadDown;
        if (k(0x25)) s.buttons |= kPadLeft;
        if (k(0x27)) s.buttons |= kPadRight;
        if (k(0x10)) s.buttons |= kPadLThumb;              // Shift
        if (k('C')) s.buttons |= kPadRThumb;
        if (k('Z') || k(0x21)) s.leftTrigger = 255;       // Z / Page Up
        if (k('X') || k(0x22)) s.rightTrigger = 255;      // X / Page Down
        return s;
    }

    bool InputIsConnected(uint32_t user)
    {
        return user == 0;  // user 0 is always present (controller or keyboard)
    }

    GamepadState InputGetGamepad(uint32_t user)
    {
        GamepadState s;
        if (user == 0) s = KeyboardPad();
        if (user == 0 && !s_padScript.empty())
        {
            double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - s_inputStart).count();
            for (auto& e : s_padScript)
                if (now >= e.time && now < e.time + 0.3)
                {
                    s.buttons |= e.buttons;
                    if (e.lt) s.leftTrigger = 255;
                    if (e.rt) s.rightTrigger = 255;
                }
        }
#ifdef _WIN32
        XINPUT_STATE xs{};
        if (XInputGetState(user, &xs) == ERROR_SUCCESS)
        {
            s.buttons |= xs.Gamepad.wButtons;
            s.leftTrigger = std::max<uint8_t>(s.leftTrigger, xs.Gamepad.bLeftTrigger);
            s.rightTrigger = std::max<uint8_t>(s.rightTrigger, xs.Gamepad.bRightTrigger);
            if (xs.Gamepad.sThumbLX || xs.Gamepad.sThumbLY) { s.thumbLX = xs.Gamepad.sThumbLX; s.thumbLY = xs.Gamepad.sThumbLY; }
            if (xs.Gamepad.sThumbRX || xs.Gamepad.sThumbRY) { s.thumbRX = xs.Gamepad.sThumbRX; s.thumbRY = xs.Gamepad.sThumbRY; }
        }
#endif
        s.packet = ++s_packet;
        return s;
    }

    void InputSetVibration(uint32_t user, uint16_t left, uint16_t right)
    {
#ifdef _WIN32
        XINPUT_VIBRATION v{ left, right };
        XInputSetState(user, &v);
#else
        (void)user; (void)left; (void)right;
#endif
    }
}
