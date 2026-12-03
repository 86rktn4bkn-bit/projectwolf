#pragma once

#include <cstdint>
#include <string>

namespace wolf
{
    struct GamepadState
    {
        uint32_t packet = 0;
        uint16_t buttons = 0;
        uint8_t leftTrigger = 0, rightTrigger = 0;
        int16_t thumbLX = 0, thumbLY = 0, thumbRX = 0, thumbRY = 0;
    };

    struct Keystroke
    {
        uint16_t virtualKey = 0;
        uint16_t unicode = 0;
        uint16_t flags = 0;       // 1 = key down, 2 = key up, 4 = repeat
        uint8_t hidCode = 0;
    };

    // Xbox 360 gamepad button bits
    enum : uint16_t
    {
        kPadUp = 0x0001, kPadDown = 0x0002, kPadLeft = 0x0004, kPadRight = 0x0008,
        kPadStart = 0x0010, kPadBack = 0x0020, kPadLThumb = 0x0040, kPadRThumb = 0x0080,
        kPadLB = 0x0100, kPadRB = 0x0200, kPadA = 0x1000, kPadB = 0x2000, kPadX = 0x4000, kPadY = 0x8000,
    };

    void InputInit();
    bool InputIsConnected(uint32_t user);
    GamepadState InputGetGamepad(uint32_t user);
    void InputSetVibration(uint32_t user, uint16_t left, uint16_t right);

    // keyboard (fed by the window)
    // modifiers: XINPUT_KEYSTROKE flag bits (0x08 shift, 0x10 ctrl, 0x20 alt)
    void InputOnKey(uint16_t virtualKey, uint16_t unicode, bool down, bool repeat, uint16_t modifiers = 0);
    bool InputPopKeystroke(Keystroke& out);
    void InputSetKeyboardFocus(bool focused);

    // Debug overlay: while blocked, keyboard and mouse belong to the overlay (gamepads still reach the game).
    void InputSetBlocked(bool blocked);
    // Types a command into the game's developer console (opens it with the console key if needed).
    void InputSendConsoleCommand(const std::string& command);
}
