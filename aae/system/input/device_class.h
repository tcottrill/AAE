//==========================================================================
// AAE - Another Arcade Emulator
// Copyright (C) 2025-2026 Tim Cottrill - GNU GPL v3 or later.
//==========================================================================
// Joystick device classification: gamepad, arcade encoder or analog stick.
// Pure logic, no platform code.
#pragma once
#include <cstdint>

enum class JoyClass : uint8_t { Gamepad = 0, Arcade = 1, AnalogStick = 2 };
enum class JoyClassSource : uint8_t { User, Table, GamepadDb, Default };
struct JoyClassResult { JoyClass cls; JoyClassSource src; };

// Looks the USB vendor/product id up in the built-in table.
bool joy_class_from_table(uint16_t vid, uint16_t pid, JoyClass* out);

// Order: user choice, VID:PID table, is_gamepad, else Arcade.
// user_choice: -1 = none, else a JoyClass value (anything out of range = none).
JoyClassResult joy_classify(int user_choice, uint16_t vid, uint16_t pid, bool is_gamepad);

const char* joy_class_token(JoyClass);                          // "gamepad" | "arcade" | "analog"
bool        joy_class_parse(const char* token, JoyClass* out);  // case-insensitive; false on anything else
const char* joy_class_label(JoyClass);                          // "GAMEPAD" | "ARCADE" | "ANALOG STICK"
const char* joy_class_source_text(JoyClassSource);              // "user" | "table" | "gamepad db" | "default"
