//==========================================================================
// AAE - Another Arcade Emulator
// Copyright (C) 2025-2026 Tim Cottrill - GNU GPL v3 or later.
//==========================================================================
#include "device_class.h"

namespace {

struct ClassRow { uint16_t vid, pid; JoyClass cls; };

// Every row cites its source. Add nothing without one.
const ClassRow kTable[] = {
    // Ultimarc A-PAC, logs as "G-PAC Controller" (owner's log).
    { 0xd209, 0x0306, JoyClass::Arcade },
    // "Ultimarc Ultra-Stik Player 1" (owner's aae_log.txt).
    { 0xd209, 0x0501, JoyClass::AnalogStick },
};

bool ieq(const char* a, const char* b)
{
    for (;; ++a, ++b) {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x = char(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = char(y - 'A' + 'a');
        if (x != y) return false;
        if (!x) return true;
    }
}

} // namespace

bool joy_class_from_table(uint16_t vid, uint16_t pid, JoyClass* out)
{
    for (const ClassRow& r : kTable) {
        if (r.vid == vid && r.pid == pid) {
            if (out) *out = r.cls;
            return true;
        }
    }
    return false;
}

JoyClassResult joy_classify(int user_choice, uint16_t vid, uint16_t pid, bool is_gamepad)
{
    if (user_choice >= 0 && user_choice <= 2)
        return { static_cast<JoyClass>(user_choice), JoyClassSource::User };
    JoyClass c;
    if (joy_class_from_table(vid, pid, &c)) return { c, JoyClassSource::Table };
    if (is_gamepad) return { JoyClass::Gamepad, JoyClassSource::GamepadDb };
    return { JoyClass::Arcade, JoyClassSource::Default };
}

const char* joy_class_token(JoyClass c)
{
    switch (c) {
    case JoyClass::Gamepad:     return "gamepad";
    case JoyClass::Arcade:      return "arcade";
    case JoyClass::AnalogStick: return "analog";
    }
    return "arcade";
}

bool joy_class_parse(const char* token, JoyClass* out)
{
    if (!token) return false;
    const JoyClass all[] = { JoyClass::Gamepad, JoyClass::Arcade, JoyClass::AnalogStick };
    for (JoyClass c : all) {
        if (ieq(token, joy_class_token(c))) {
            if (out) *out = c;
            return true;
        }
    }
    return false;
}

const char* joy_class_label(JoyClass c)
{
    switch (c) {
    case JoyClass::Gamepad:     return "GAMEPAD";
    case JoyClass::Arcade:      return "ARCADE";
    case JoyClass::AnalogStick: return "ANALOG STICK";
    }
    return "ARCADE";
}

const char* joy_class_source_text(JoyClassSource s)
{
    switch (s) {
    case JoyClassSource::User:      return "user";
    case JoyClassSource::Table:     return "table";
    case JoyClassSource::GamepadDb: return "gamepad db";
    case JoyClassSource::Default:   return "default";
    }
    return "default";
}
