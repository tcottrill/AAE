//==========================================================================
// AAE - Another Arcade Emulator
// Copyright (C) 2025-2026 Tim Cottrill - GNU GPL v3 or later.
//==========================================================================
#include "device_names.h"
#include <cstdio>
#include <cstring>

namespace {

int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Parses exactly 4 hex digits at p (caller guarantees 4 readable chars).
bool hex4(const char* p, uint16_t* out)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
        int h = hexval(p[i]);
        if (h < 0) return false;
        v = (v << 4) | (uint32_t)h;
    }
    *out = (uint16_t)v;
    return true;
}

char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }

bool starts_with_nocase(const char* s, const char* prefix)
{
    for (; *prefix; ++s, ++prefix) {
        if (!*s || lower(*s) != lower(*prefix)) return false;
    }
    return true;
}

} // namespace

void usb_ids_parse(const char* text, size_t len, UsbIdsTable* out)
{
    if (!out) return;
    out->vendors.clear();
    out->products.clear();
    if (!text || len == 0) return;

    uint16_t curVid = 0;
    bool haveVendor = false;
    size_t pos = 0;
    while (pos < len) {
        size_t end = pos;
        while (end < len && text[end] != '\n') ++end;
        size_t lineEnd = end;
        if (lineEnd > pos && text[lineEnd - 1] == '\r') --lineEnd;
        const char* line = text + pos;
        size_t n = lineEnd - pos;
        pos = end + 1;

        if (n == 0 || line[0] == '#') continue;
        if (line[0] == 'C' && n >= 2 && line[1] == ' ') break;   // class sections follow
        if (line[0] == '\t') {
            if (n >= 2 && line[1] == '\t') continue;             // interface-level line
            if (!haveVendor || n < 7) continue;
            uint16_t pid;
            if (!hex4(line + 1, &pid) || line[5] != ' ' || line[6] != ' ') continue;
            out->products[((uint32_t)curVid << 16) | pid] = std::string(line + 7, n - 7);
        } else {
            if (n < 6) { haveVendor = false; continue; }
            uint16_t vid;
            if (!hex4(line, &vid) || line[4] != ' ' || line[5] != ' ') { haveVendor = false; continue; }
            curVid = vid;
            haveVendor = true;
            out->vendors[vid] = std::string(line + 6, n - 6);
        }
    }
}

bool usb_ids_find(const UsbIdsTable& t, uint16_t vid, uint16_t pid, std::string* vendor, std::string* product)
{
    auto v = t.vendors.find(vid);
    if (v == t.vendors.end()) return false;
    if (vendor) *vendor = v->second;
    if (product) {
        auto p = t.products.find(((uint32_t)vid << 16) | pid);
        if (p != t.products.end()) *product = p->second;
        else product->clear();
    }
    return true;
}

bool device_path_vid_pid(const char* path, uint16_t* vid, uint16_t* pid)
{
    if (!path) return false;
    // "VID_xxxx&PID_xxxx" is 17 chars.
    for (const char* p = path; *p; ++p) {
        if (!starts_with_nocase(p, "VID_")) continue;
        uint16_t v, d;
        if (!hex4(p + 4, &v)) continue;
        if (p[8] != '&' || !starts_with_nocase(p + 9, "PID_")) continue;
        if (!hex4(p + 13, &d)) continue;
        if (vid) *vid = v;
        if (pid) *pid = d;
        return true;
    }
    return false;
}

bool device_desc_is_generic(const char* rawDesc)
{
    if (!rawDesc) return false;
    return starts_with_nocase(rawDesc, "@input.inf,") ||
           starts_with_nocase(rawDesc, "@keyboard.inf,") ||
           starts_with_nocase(rawDesc, "@msmouse.inf,");
}

std::string device_pick_name(const DeviceNameSources& s)
{
    if (!s.vendorDesc.empty()) return s.vendorDesc;
    if (!s.hidProduct.empty()) return s.hidProduct;
    if (!s.idsProduct.empty()) return s.idsProduct;
    if (!s.idsVendor.empty() && s.hasVidPid) {
        char buf[8];
        std::snprintf(buf, sizeof(buf), "%04X", (unsigned)s.pid);
        return s.idsVendor + " " + buf;
    }
    if (!s.genericDesc.empty()) return s.genericDesc;
    return s.shortForm;
}

std::string device_name_ascii(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 0x80) continue;                      // multi-byte lead or continuation byte: drop
        if (c < 0x20 || c == 0x7F) c = '?';
        if (c == ' ' && (out.empty() || out.back() == ' ')) continue;   // collapse and trim leading
        out.push_back((char)c);
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}
