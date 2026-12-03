// Gamepad input (XInput on Windows) plus keyboard: keystrokes for the developer console
// and a keyboard-to-gamepad mapping for people without a controller.
#include "input.h"
#include "../core/log.h"

#include <deque>
#include <cstring>
#include <algorithm>
#include <mutex>
#include <atomic>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <xinput.h>
#endif

namespace wolf
{
    static std::mutex s_keyLock;
    static std::deque<Keystroke> s_keys;
    static bool s_keyDown[256] = {};
    static bool s_typing = false;   // console open: keyboard no longer drives the virtual gamepad
    static std::atomic<uint32_t> s_packet{ 0 };
    static std::atomic<bool> s_focused{ true };

    void InputInit() {}

    void InputSetKeyboardFocus(bool focused)
    {
        s_focused = focused;
        if (!focused)
        {
            std::lock_guard lock(s_keyLock);
            memset(s_keyDown, 0, sizeof(s_keyDown));
        }
    }

    void InputOnKey(uint16_t vk, uint16_t unicode, bool down, bool repeat)
    {
        std::lock_guard lock(s_keyLock);
        if (vk < 256) s_keyDown[vk] = down;
        if (down && !repeat && vk == 0xC0) s_typing = !s_typing;   // console key (VK_OEM_3)
        Keystroke k;
        k.virtualKey = vk;
        k.unicode = unicode;
        k.flags = uint16_t((down ? 1 : 2) | (repeat ? 4 : 0));
        s_keys.push_back(k);
        if (s_keys.size() > 256) s_keys.pop_front();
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
        if (!s_focused || s_typing) return s;
        auto k = [](int vk) { return s_keyDown[vk & 0xFF]; };
        // Movement on WASD, look on arrow keys, actions on the right hand.
        if (k('W')) s.thumbLY = 32767;
        if (k('S')) s.thumbLY = -32767;
        if (k('A')) s.thumbLX = -32767;
        if (k('D')) s.thumbLX = 32767;
        if (k(0x26)) s.thumbRY = 32767;     // up
        if (k(0x28)) s.thumbRY = -32767;    // down
        if (k(0x25)) s.thumbRX = -32767;    // left
        if (k(0x27)) s.thumbRX = 32767;     // right
        if (k(0x0D) || k(0x20)) s.buttons |= kPadA;        // Enter / Space
        if (k(0x1B)) s.buttons |= kPadB;                   // Escape
        if (k('E')) s.buttons |= kPadX;
        if (k('R')) s.buttons |= kPadY;
        if (k(0x09)) s.buttons |= kPadBack;                // Tab
        if (k('P')) s.buttons |= kPadStart;
        if (k('Q')) s.buttons |= kPadLB;
        if (k('F')) s.buttons |= kPadRB;
        if (k('I')) s.buttons |= kPadUp;
        if (k('K')) s.buttons |= kPadDown;
        if (k('J')) s.buttons |= kPadLeft;
        if (k('L')) s.buttons |= kPadRight;
        if (k(0x10)) s.buttons |= kPadLThumb;              // Shift
        if (k('C')) s.buttons |= kPadRThumb;
        if (k('Z')) s.leftTrigger = 255;
        if (k('X')) s.rightTrigger = 255;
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
