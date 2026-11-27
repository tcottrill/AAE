//==========================================================================
// AAE - Another Arcade Emulator
// Copyright (C) 2025-2026 Tim Cottrill - GNU GPL v3 or later.
//==========================================================================
// device_names: portable (no Win32) helpers for naming raw input devices:
// usb.ids parsing, VID/PID from a device path, and name source selection.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>

struct UsbIdsTable {
    std::unordered_map<uint16_t, std::string> vendors;   // vid -> name
    std::unordered_map<uint32_t, std::string> products;  // (vid << 16) | pid -> name
};

// Parses the vendor/product section of a usb.ids file (stops at the first "C " line).
void usb_ids_parse(const char* text, size_t len, UsbIdsTable* out);

// Vendor found -> true; *product empty when the pid is not listed.
bool usb_ids_find(const UsbIdsTable& t, uint16_t vid, uint16_t pid, std::string* vendor, std::string* product);

// "VID_xxxx&PID_xxxx" anywhere in the path, case-insensitive.
bool device_path_vid_pid(const char* path, uint16_t* vid, uint16_t* pid);

// Raw DeviceDesc starts with "@input.inf,", "@keyboard.inf," or "@msmouse.inf," (case-insensitive).
bool device_desc_is_generic(const char* rawDesc);

struct DeviceNameSources {
    std::string vendorDesc;   // trimmed DeviceDesc from a non-generic inf, else empty
    std::string hidProduct;
    std::string idsProduct;
    std::string idsVendor;
    bool        hasVidPid = false;
    uint16_t    pid = 0;
    std::string genericDesc;  // trimmed generic DeviceDesc text, else empty
    std::string shortForm;    // existing VID/PID short form
};

// First non-empty of: vendorDesc, hidProduct, idsProduct, "idsVendor PPPP" (pid as 4 upper-case hex,
// only when idsVendor non-empty and hasVidPid), genericDesc, shortForm.
std::string device_pick_name(const DeviceNameSources& s);

// Reduces a UTF-8 name to what the vector font can draw: UTF-8 multi-byte sequences are dropped,
// control bytes become '?', runs of spaces collapse, leading/trailing spaces are trimmed.
std::string device_name_ascii(const std::string& s);
