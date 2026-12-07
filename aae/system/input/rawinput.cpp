/* =============================================================================
 * File: rawinput.cpp
 * Component: Windows Raw Input backend (keyboard and mouse)
 *
 * Overview
 * --------
 * RawInput_ProcessInput (called from WM_INPUT) and RawInput_Inject hand one
 * RAWINPUT record to the library. Each record is processed under one state
 * mutex: it updates the merged state (key[], mouse_b, motion) and the state of
 * the device it came from, and collects the callbacks to call. The callbacks
 * run after the mutex is released.
 *
 * Threading Model
 * ---------------
 * - Threaded mode (default): ProcessInput copies the record into a vector
 *   under the queue mutex and wakes the worker. The worker swaps that vector
 *   with its own, releases the queue mutex, processes each record, and clears
 *   its vector, keeping the capacity, so there is no allocation in steady
 *   state. Synchronous mode has no worker: records are processed inline.
 * - state mutex: guards the key tables, mouse_b, the device registration and
 *   the pause flag. Readers of the state take no lock (see below).
 * - queue mutex: guards the queue, the worker's "running" and "busy" flags.
 *   It is never held while a record is processed. Lock order when both are
 *   needed: state mutex, then queue mutex.
 * - lifecycle mutex: serializes Initialize and Shutdown.
 * - usb mutex: guards the usb.ids path and table. Taken only while a new
 *   device is being named, never together with another mutex.
 *
 * Readers take no lock. Motion values are atomics (fetch_add by the writer,
 * exchange(0) by a reader, so no movement is lost). key[], the hold counters
 * and the per-device key bytes are plain bytes written by one thread under
 * the state mutex and read by others without one; that is the long-standing
 * policy of this library and is safe for single naturally aligned bytes and
 * ints on the supported targets. Device tables only ever grow, a slot is
 * complete before its count is published (release store, acquire load), and
 * Initialize is the only thing that clears them.
 *
 * See README.md for the behavior contract and rawinput.h for the API.
 *
 * ---------------------------------------------------------------------------
 * License (GPLv3):
 *   This file is part of the shared rawinput library.
 *
 *   rawinput is free software: you can redistribute it and/or modify
 *   it under the terms of the GNU General Public License as published by
 *   the Free Software Foundation, either version 3 of the License, or
 *   (at your option) any later version.
 *
 *   rawinput is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *   GNU General Public License for more details.
 *
 *   You should have received a copy of the GNU General Public License
 *   along with rawinput.  If not, see <https://www.gnu.org/licenses/>.
 *
 *   Copyright (C) 2025-2026  Tim Cottrill
 *   SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Authors:
 *   - Jay Tennant (original implementation)
 *   - TC (Allegro compatibility, full keyboard support, modernization,
 *     GLFW-style callbacks, multi-device support)
 *
 * The master copy lives in C:\Source2026\shared\rawinput. Programs vendor a
 * copy and keep it in sync with that master.
 * ============================================================================= */

// This file uses the VK_* and AAEKEY_* names only; the classic KEY_* macros
// are not needed here.
#define RAWINPUT_NO_LEGACY_KEY_NAMES
#include "rawinput.h"

#include <atomic>
#include <climits>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <hidsdi.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <devpkey.h>

#include "device_names.h"

#pragma comment(lib, "hid.lib")
#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "advapi32.lib")

// The two globals of the public contract (declared in sys_input.h).
unsigned char key[256];
int mouse_b;

namespace {

constexpr const char* kUnknownDevice = "UNKNOWN DEVICE";
constexpr size_t kMaxNameLength = 63;                          // names are shown in small UI fields
constexpr std::streamoff kMaxUsbIdsBytes = 4 * 1024 * 1024;

// One registered device. The slot is written completely under the state
// mutex before its table count is published, and is read-only afterwards, so
// the name and path pointers handed out stay valid until Initialize.
struct DeviceBase {
    HANDLE handle = nullptr;
    std::string name;                // display name
    std::string path;                // sanitized device path: the stable identity
    std::atomic<int> seen{ 0 };      // 1 once the device has sent input
};

struct MouseDev : DeviceBase {
    std::atomic<int> buttons{ 0 };   // bit0 left, bit1 right, bit2 middle
    // Motion since the last read. Added to by the processing thread,
    // exchanged to zero by readers, so nothing is lost between them.
    std::atomic<long> dx{ 0 };
    std::atomic<long> dy{ 0 };
    std::atomic<long> dwheel{ 0 };

    void reset() {
        handle = nullptr;
        name.clear();
        path.clear();
        seen = 0;
        buttons = 0;
        dx = 0;
        dy = 0;
        dwheel = 0;
    }
};

struct KbdDev : DeviceBase {
    unsigned char keys[256] = {};    // VK-indexed, same fix-ups as the merged key[]

    void reset() {
        handle = nullptr;
        name.clear();
        path.clear();
        seen = 0;
        std::memset(keys, 0, sizeof(keys));
    }
};

template <class Dev, int Capacity>
struct DeviceTable {
    Dev devs[Capacity];
    // Number of complete slots. Changed only with the state mutex held; the
    // release store publishes the slot, readers use an acquire load.
    std::atomic<int> count{ 0 };

    int size() const { return count.load(std::memory_order_acquire); }

    int find(HANDLE handle) const {
        const int n = size();
        for (int i = 0; i < n; i++)
            if (devs[i].handle == handle) return i;
        return -1;
    }

    void reset() {
        count.store(0, std::memory_order_release);
        for (Dev& d : devs) d.reset();
    }
};

// All library state. It is allocated once by state() and never freed: a
// function-local static object would be destroyed at exit in an unspecified
// order relative to other statics (a late call from another static's
// destructor would touch a dead mutex), and destroying a joinable std::thread
// calls std::terminate.
struct State {
    // Serializes Initialize and Shutdown. Guards 'initialized'.
    std::mutex lifecycleMutex;
    bool initialized = false;

    // Set when a session is running; gates ProcessInput and Inject.
    std::atomic<bool> active{ false };
    // The mode requested by SetSynchronous, and the mode of the running
    // session (latched by Initialize, so a change cannot affect a session).
    std::atomic<bool> synchronousRequested{ false };
    std::atomic<bool> threaded{ false };
    std::atomic<HWND> hwnd{ nullptr };

    // Guards everything in this block. 'running' is true while the worker
    // accepts and processes records; it, and 'busy', change only with
    // queueMutex held. If they changed outside the lock, the worker could
    // check its wait predicate, miss both the change and the notification,
    // and sleep forever while Shutdown joins it. "Work available" is simply
    // !queue.empty(); the idle state RawInput_Drain waits for is
    // queue.empty() && !busy.
    std::mutex queueMutex;
    std::condition_variable workCv;     // wakes the worker
    std::condition_variable idleCv;     // wakes RawInput_Drain
    std::vector<RAWINPUT> queue;
    bool running = false;
    bool busy = false;                  // the worker holds a batch it is processing
    std::thread worker;                 // started and joined with lifecycleMutex held

    // Guards the tables, the hold counters, key[], mouse_b and the pause
    // flag. Readers do not take it.
    std::mutex stateMutex;
    std::atomic<bool> paused{ false };  // changed only with stateMutex held
    unsigned int lastkey[256] = {};     // hold counters, plain like key[]
    DeviceTable<MouseDev, RI_MAX_MICE> mice;
    DeviceTable<KbdDev, RI_MAX_KBDS> kbds;

    // Merged mouse state. Atomics: written by the processing thread, read and
    // reset by any thread, without a lock.
    std::atomic<long> x{ 0 }, y{ 0 }, wheel{ 0 };
    std::atomic<long> dx{ 0 }, dy{ 0 }, dwheel{ 0 };
    std::atomic<float> mouseScale{ 1.0f };

    // Settings and callbacks: set by the application thread, read by the
    // processing thread. Independent values, so relaxed ordering is enough.
    std::atomic<KeyCallback> keyCallback{ nullptr };
    std::atomic<MouseButtonCallback> mouseButtonCallback{ nullptr };
    std::atomic<CursorPositionCallback> cursorCallback{ nullptr };
    std::atomic<void (*)(const char*)> logCallback{ nullptr };

    // Guards the usb.ids path and table. The file is read once, on the first
    // lookup after the path was set.
    std::mutex usbMutex;
    std::string usbIdsPath;
    bool usbIdsLoaded = false;
    UsbIdsTable usbIds;
};

State& state() {
    static State* instance = new State;
    return *instance;
}

// True on the worker thread. Lets Drain, Initialize and Shutdown refuse to
// wait for (or join) the very thread they were called on.
thread_local bool t_onWorker = false;

// ---------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------

void logMessage(const char* format, ...) {
    const auto callback = state().logCallback.load(std::memory_order_relaxed);
    if (!callback) return;
    char text[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    callback(text);
}

// ---------------------------------------------------------------------------
// Device paths and names
// ---------------------------------------------------------------------------

// The device path as the ANSI API returns it. Empty when the call fails, for
// example for a handle that does not name a real device.
std::string rawDevicePath(HANDLE device) {
    UINT size = 0;
    if (GetRawInputDeviceInfoA(device, RIDI_DEVICENAME, nullptr, &size) != 0 || size == 0)
        return std::string();
    std::string path(size, '\0');
    if (GetRawInputDeviceInfoA(device, RIDI_DEVICENAME, &path[0], &size) == (UINT)-1)
        return std::string();
    path.resize(std::strlen(path.c_str()));
    return path;
}

// Store device paths in an ini-safe form: an ini parser may treat ';' or '#'
// as the start of a comment, and raw device paths are full of '#'
// ("\\?\HID#VID_...#instance#{guid}"). Mapping every non-alphanumeric
// character to '_' keeps the string unique per device instance and survives
// any round trip. This exact rule is what saved player assignments were
// stored with, so it must not change.
std::string sanitizePath(std::string path) {
    for (char& c : path) {
        const bool ok = (c >= '0' && c <= '9') ||
                        (c >= 'A' && c <= 'Z') ||
                        (c >= 'a' && c <= 'z');
        if (!ok) c = '_';
    }
    return path;
}

// The Windows-generated Terminal Services / RDP redirected input devices
// ("\\?\Root#RDP_MOU#0000#...", RDP_KBD for keyboards). They exist on most
// systems even without a remote session and never carry local input, so they
// are excluded from the device list.
bool isRdpDevice(const std::string& path) {
    return path.find("RDP_MOU") != std::string::npos ||
           path.find("RDP_KBD") != std::string::npos ||
           path.find("Root#RDP") != std::string::npos;
}

// Short stable name derived from the device path, e.g.
// "\\?\HID#VID_046D&PID_C077#..." -> "HID#VID_046D&PID_C077".
std::string shortDeviceName(const std::string& path) {
    const char* p = path.c_str();
    if (p[0] == '\\' && p[1] == '\\' && p[2] == '?' && p[3] == '\\')
        p += 4;

    // copy up to the second '#'
    std::string out;
    int hashes = 0;
    for (; *p && out.size() < kMaxNameLength; p++) {
        if (*p == '#' && ++hashes >= 2) break;
        out.push_back(*p);
    }
    return out.empty() ? std::string(kUnknownDevice) : out;
}

// DeviceDesc values look like "@input.inf,%hid...%;HID-compliant mouse":
// everything before the final ';' is an inf reference - trim it.
const char* trimDescPrefix(const char* desc) {
    const char* semi = std::strrchr(desc, ';');
    return semi ? semi + 1 : desc;
}

// "\\?\HID#VID_2516&PID_007F#instance#{guid}" ->
// "SYSTEM\CurrentControlSet\Enum\HID\VID_2516&PID_007F\instance"
bool deviceRegistryPath(const std::string& rawName, std::string* out) {
    if (rawName.compare(0, 4, "\\\\?\\") != 0 && rawName.compare(0, 4, "\\??\\") != 0)
        return false;

    std::string reg = "SYSTEM\\CurrentControlSet\\Enum\\";
    for (size_t i = 4; i < rawName.size(); i++)
        reg.push_back(rawName[i] == '#' ? '\\' : rawName[i]);

    // drop the trailing "{DeviceClasses-guid}" chunk
    const size_t last = reg.rfind('\\');
    if (last == std::string::npos) return false;
    reg.resize(last);
    *out = std::move(reg);
    return true;
}

// A REG_SZ / REG_EXPAND_SZ value; empty when missing, of another type or empty.
std::string registryString(HKEY keyHandle, const char* valueName) {
    DWORD type = 0, bytes = 0;
    if (RegQueryValueExA(keyHandle, valueName, nullptr, &type, nullptr, &bytes) != ERROR_SUCCESS)
        return std::string();
    if (type != REG_SZ && type != REG_EXPAND_SZ)
        return std::string();
    std::string value(static_cast<size_t>(bytes) + 1, '\0');   // room for a missing terminator
    DWORD length = bytes;
    if (RegQueryValueExA(keyHandle, valueName, nullptr, &type,
                         reinterpret_cast<LPBYTE>(&value[0]), &length) != ERROR_SUCCESS)
        return std::string();
    value.resize(std::strlen(value.c_str()));
    return value;
}

// Name of subkey 'index' of 'parent'; false at the end of the list.
bool registrySubkeyName(HKEY parent, DWORD index, std::string* name) {
    char buffer[256];   // a registry key name is at most 255 characters
    DWORD length = sizeof(buffer);
    if (RegEnumKeyExA(parent, index, buffer, &length, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS)
        return false;
    name->assign(buffer, length);
    return true;
}

// USB-tree fallback for HID nodes without a DeviceDesc: find the USB device
// whose ParentIdPrefix prefixes our instance id and return its raw DeviceDesc
// (untrimmed); empty if none.
std::string usbTreeDeviceDesc(const std::string& hidRegistryPath) {
    // instance id = final chunk of the HID registry path, e.g. "7&2f4c...&0&0000"
    const size_t slash = hidRegistryPath.rfind('\\');
    if (slash == std::string::npos) return std::string();
    const std::string parentId = hidRegistryPath.substr(slash + 1);

    HKEY usbKey;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Enum\\USB",
                      0, KEY_READ, &usbKey) != ERROR_SUCCESS)
        return std::string();

    std::string found;
    std::string vidName;
    for (DWORD i = 0; found.empty() && registrySubkeyName(usbKey, i, &vidName); i++) {
        HKEY vidKey;
        if (RegOpenKeyExA(usbKey, vidName.c_str(), 0, KEY_READ, &vidKey) != ERROR_SUCCESS)
            continue;

        std::string instanceName;
        for (DWORD j = 0; found.empty() && registrySubkeyName(vidKey, j, &instanceName); j++) {
            HKEY instanceKey;
            if (RegOpenKeyExA(vidKey, instanceName.c_str(), 0, KEY_READ, &instanceKey) != ERROR_SUCCESS)
                continue;

            const std::string prefix = registryString(instanceKey, "ParentIdPrefix");
            if (!prefix.empty() && parentId.compare(0, prefix.size(), prefix) == 0)
                found = registryString(instanceKey, "DeviceDesc");
            RegCloseKey(instanceKey);
        }
        RegCloseKey(vidKey);
    }
    RegCloseKey(usbKey);
    return found;
}

// Keyboard/mouse HID collections cannot be opened, so the product name is read
// from the bus-reported description of the device node or its parent (up to
// 3 nodes).
std::string busReportedName(const std::string& path) {
    const int wideLength = MultiByteToWideChar(CP_ACP, 0, path.c_str(), -1, nullptr, 0);
    if (wideLength <= 0) return std::string();
    std::vector<WCHAR> widePath(static_cast<size_t>(wideLength));
    if (MultiByteToWideChar(CP_ACP, 0, path.c_str(), -1, widePath.data(), wideLength) <= 0)
        return std::string();

    WCHAR instanceId[MAX_DEVICE_ID_LEN] = {};
    ULONG size = sizeof(instanceId);
    DEVPROPTYPE type = 0;
    if (CM_Get_Device_Interface_PropertyW(widePath.data(), &DEVPKEY_Device_InstanceId, &type,
            reinterpret_cast<PBYTE>(instanceId), &size, 0) != CR_SUCCESS ||
        type != DEVPROP_TYPE_STRING || !instanceId[0])
        return std::string();

    DEVINST node = 0;
    if (CM_Locate_DevNodeW(&node, instanceId, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS)
        return std::string();

    for (int depth = 0; depth < 3; ++depth) {
        WCHAR name[256] = {};
        size = sizeof(name) - sizeof(WCHAR);
        type = 0;
        if (CM_Get_DevNode_PropertyW(node, &DEVPKEY_Device_BusReportedDeviceDesc, &type,
                reinterpret_cast<PBYTE>(name), &size, 0) == CR_SUCCESS &&
            type == DEVPROP_TYPE_STRING && name[0]) {
            char utf8[512] = {};
            if (WideCharToMultiByte(CP_UTF8, 0, name, -1, utf8, sizeof(utf8), nullptr, nullptr) > 0)
                return std::string(utf8);
            return std::string();
        }
        DEVINST parent = 0;
        if (CM_Get_Parent(&parent, node, 0) != CR_SUCCESS)
            break;
        node = parent;
    }
    return std::string();
}

// The HID product string, read through a query-only handle to the device.
std::string hidProductString(const std::string& path) {
    const HANDLE device = CreateFileA(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                      nullptr, OPEN_EXISTING, 0, nullptr);
    if (device == INVALID_HANDLE_VALUE) return std::string();

    std::string product;
    WCHAR buffer[128] = {};
    if (HidD_GetProductString(device, buffer, static_cast<ULONG>(sizeof(buffer) - sizeof(WCHAR))) && buffer[0]) {
        char utf8[512] = {};
        if (WideCharToMultiByte(CP_UTF8, 0, buffer, -1, utf8, sizeof(utf8), nullptr, nullptr) > 0)
            product = utf8;
    }
    CloseHandle(device);
    return product;
}

// Reads the usb.ids file named by usbIdsPath into usbIds. Returns the message
// to log (the caller logs it after releasing the usb mutex). Called with the
// usb mutex held.
std::string loadUsbIds(State& s) {
    s.usbIds = UsbIdsTable();

    const int wideLength = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.usbIdsPath.c_str(), -1, nullptr, 0);
    std::vector<WCHAR> widePath(wideLength > 0 ? static_cast<size_t>(wideLength) : 1);
    if (wideLength <= 0 ||
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.usbIdsPath.c_str(), -1, widePath.data(), wideLength) <= 0)
        return "RawInput: usb.ids path is not valid UTF-8; device names without it";

    std::ifstream file(widePath.data(), std::ios::binary);
    if (!file)
        return "RawInput: usb.ids not found; device names without it";

    file.seekg(0, std::ios::end);
    const std::streamoff size = file.tellg();
    file.seekg(0, std::ios::beg);
    if (size > kMaxUsbIdsBytes)
        return "RawInput: usb.ids larger than 4 MB; ignored";
    if (size > 0) {
        std::string text(static_cast<size_t>(size), '\0');
        file.read(&text[0], size);
        text.resize(static_cast<size_t>(file.gcount()));
        usb_ids_parse(text.data(), text.size(), &s.usbIds);
    }
    return "RawInput: usb.ids loaded";
}

bool usbIdsFind(State& s, uint16_t vid, uint16_t pid, std::string* vendor, std::string* product) {
    std::string note;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(s.usbMutex);
        if (s.usbIdsPath.empty()) return false;
        if (!s.usbIdsLoaded) {
            note = loadUsbIds(s);
            s.usbIdsLoaded = true;
        }
        found = usb_ids_find(s.usbIds, vid, pid, vendor, product);
    }
    if (!note.empty()) logMessage("%s", note.c_str());
    return found;
}

// Resolves the best display name for a device (see device_pick_name for the
// order; the algorithm is adapted from MAME's rawinput_device_improve_name).
// 'path' is the ANSI device path and is not empty.
std::string friendlyDeviceName(State& s, const std::string& path) {
    DeviceNameSources src;

    // Registry DeviceDesc: HID node first; when missing or generic, the USB tree too.
    std::string rawDesc;
    std::string registryPath;
    if (deviceRegistryPath(path, &registryPath)) {
        HKEY node;
        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, registryPath.c_str(), 0, KEY_READ, &node) == ERROR_SUCCESS) {
            rawDesc = registryString(node, "DeviceDesc");
            RegCloseKey(node);
        }

        const bool needUsb = rawDesc.empty() || device_desc_is_generic(rawDesc.c_str());
        if (needUsb && registryPath.find("HID") != std::string::npos) {
            const std::string usbDesc = usbTreeDeviceDesc(registryPath);
            // keep a generic HID-node value as the fallback unless the USB one is better
            if (!usbDesc.empty() && (rawDesc.empty() || !device_desc_is_generic(usbDesc.c_str())))
                rawDesc = usbDesc;
        }
    }
    if (!rawDesc.empty()) {
        if (device_desc_is_generic(rawDesc.c_str()))
            src.genericDesc = trimDescPrefix(rawDesc.c_str());
        else
            src.vendorDesc = trimDescPrefix(rawDesc.c_str());
    }

    src.hidProduct = hidProductString(path);
    if (src.hidProduct.empty())
        src.hidProduct = busReportedName(path);

    // usb.ids lookup, only when nothing better has named the device.
    uint16_t vid = 0, pid = 0;
    if (device_path_vid_pid(path.c_str(), &vid, &pid)) {
        src.hasVidPid = true;
        src.pid = pid;
        if (src.vendorDesc.empty() && src.hidProduct.empty()) {
            std::string vendor, product;
            if (usbIdsFind(s, vid, pid, &vendor, &product)) {
                src.idsVendor = vendor;
                src.idsProduct = product;
            }
        }
    }

    src.shortForm = shortDeviceName(path);

    std::string name = device_name_ascii(device_pick_name(src));
    if (name.size() > kMaxNameLength) name.resize(kMaxNameLength);
    return name;
}

struct ResolvedDevice {
    bool reject = false;       // an RDP virtual device: never registered
    std::string name;
    std::string path;          // sanitized
};

// Looks a new device up: the path, the RDP check and the friendly name. This
// reads the registry and opens the device, so the caller does not hold the
// state mutex. A handle the system does not know (as the tests use) still
// registers, with the fallback name and an empty path.
ResolvedDevice resolveDevice(State& s, HANDLE device) {
    ResolvedDevice resolved;
    const std::string path = rawDevicePath(device);
    if (isRdpDevice(path)) {
        resolved.reject = true;
        return resolved;
    }
    resolved.name = path.empty() ? std::string(kUnknownDevice) : friendlyDeviceName(s, path);
    resolved.path = sanitizePath(path);
    return resolved;
}

// Finds the slot for 'device' in 'table', registering the device first if it
// is new. Returns -1 for injected input (null handle), RDP devices, and a
// full table. Called with 'lock' (on the state mutex) held. For a new device
// the lock is released while the name is resolved and while the registration
// is logged, and is held again on return - so the caller must check the
// pause flag again afterwards.
template <class Dev, int Capacity>
int deviceSlot(State& s, std::unique_lock<std::mutex>& lock, DeviceTable<Dev, Capacity>& table,
               HANDLE device, const char* kind) {
    if (!device) return -1;

    int slot = table.find(device);
    if (slot >= 0) return slot;
    if (table.size() >= Capacity) return -1;

    lock.unlock();
    ResolvedDevice resolved = resolveDevice(s, device);
    lock.lock();

    if (resolved.reject) return -1;
    slot = table.find(device);          // another thread may have registered it meanwhile
    if (slot >= 0) return slot;
    slot = table.size();
    if (slot >= Capacity) return -1;

    Dev& dev = table.devs[slot];
    dev.reset();
    dev.handle = device;
    dev.name = resolved.name;
    dev.path = std::move(resolved.path);
    table.count.store(slot + 1, std::memory_order_release);

    lock.unlock();
    logMessage("RawInput: %s %d registered: %s", kind, slot + 1, table.devs[slot].name.c_str());
    lock.lock();
    return slot;
}

// Pre-registers every mouse and keyboard present at initialization, so counts
// and names are available before any of them produces input.
void enumerateDevices(State& s) {
    UINT count = 0;
    if (GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST)) != 0 || count == 0)
        return;

    std::vector<RAWINPUTDEVICELIST> list(count);
    count = GetRawInputDeviceList(list.data(), &count, sizeof(RAWINPUTDEVICELIST));
    if (count == (UINT)-1) return;

    for (UINT i = 0; i < count; i++) {
        std::unique_lock<std::mutex> lock(s.stateMutex);
        if (list[i].dwType == RIM_TYPEMOUSE)
            deviceSlot(s, lock, s.mice, list[i].hDevice, "mouse");
        else if (list[i].dwType == RIM_TYPEKEYBOARD)
            deviceSlot(s, lock, s.kbds, list[i].hDevice, "keyboard");
    }
}

// ---------------------------------------------------------------------------
// Record processing
// ---------------------------------------------------------------------------

void processKeyboard(State& s, const RAWINPUT& record) {
    const RAWKEYBOARD& kbd = record.data.keyboard;
    UINT virtualKey = kbd.VKey;
    UINT scanCode = kbd.MakeCode;
    const bool isE0 = (kbd.Flags & RI_KEY_E0) != 0;
    const bool isE1 = (kbd.Flags & RI_KEY_E1) != 0;
    const bool isBreak = (kbd.Flags & RI_KEY_BREAK) != 0;

    if (virtualKey == 255) return;

    // With NumLock on, Windows wraps the dedicated cursor/navigation keys in
    // synthetic Shift make/break events (E0-prefixed 0x2A / 0x36). A real
    // Shift key never carries E0, so drop these before they reach the key
    // state or the callback; otherwise a program sees Shift around the arrows.
    if ((virtualKey == VK_SHIFT || virtualKey == VK_LSHIFT || virtualKey == VK_RSHIFT) && isE0 &&
        ((scanCode & 0x7F) == 0x2A || (scanCode & 0x7F) == 0x36))
        return;

    if (virtualKey == VK_SHIFT)
        virtualKey = MapVirtualKey(scanCode, MAPVK_VSC_TO_VK_EX);
    else if (virtualKey == VK_NUMLOCK)
        scanCode |= 0x100;

    // E0 and E1 are escape sequences used for certain special keys, such as
    // PRINT and PAUSE/BREAK.
    // See http://www.win.tue.nl/~aeb/linux/kbd/scancodes-1.html
    if (isE1 && virtualKey == VK_PAUSE)
        scanCode = 0x45;
    else if (isE1)
        scanCode = MapVirtualKey(virtualKey, MAPVK_VK_TO_VSC);

    switch (virtualKey) {
    case VK_CONTROL: virtualKey = isE0 ? VK_RCONTROL : VK_LCONTROL; break;
    case VK_MENU: virtualKey = isE0 ? VK_RMENU : VK_LMENU; break;
    case VK_RETURN: if (isE0) virtualKey = VK_SEPARATOR; break;
    case VK_INSERT: if (!isE0) virtualKey = VK_NUMPAD0; break;
    case VK_DELETE: if (!isE0) virtualKey = VK_DECIMAL; break;
    case VK_HOME: if (!isE0) virtualKey = VK_NUMPAD7; break;
    case VK_END: if (!isE0) virtualKey = VK_NUMPAD1; break;
    case VK_PRIOR: if (!isE0) virtualKey = VK_NUMPAD9; break;
    case VK_NEXT: if (!isE0) virtualKey = VK_NUMPAD3; break;
    case VK_LEFT: if (!isE0) virtualKey = VK_NUMPAD4; break;
    case VK_RIGHT: if (!isE0) virtualKey = VK_NUMPAD6; break;
    case VK_UP: if (!isE0) virtualKey = VK_NUMPAD8; break;
    case VK_DOWN: if (!isE0) virtualKey = VK_NUMPAD2; break;
    case VK_CLEAR: if (!isE0) virtualKey = VK_NUMPAD5; break;
    default: break;
    }

    // Every table index is masked, so a bad VKey cannot write outside the
    // tables; the callback sees the same code that key[] was written with.
    const unsigned int index = virtualKey & 0xFF;

    {
        std::unique_lock<std::mutex> lock(s.stateMutex);
        if (s.paused.load(std::memory_order_relaxed)) return;
        const int slot = deviceSlot(s, lock, s.kbds, record.header.hDevice, "keyboard");
        // deviceSlot may have released the lock for a new device: a pause
        // that arrived meanwhile must still win, or this record would set a
        // key after the pause cleared them all.
        if (s.paused.load(std::memory_order_relaxed)) return;

        if (isBreak) {
            key[index] = 0;
            s.lastkey[index] = 0;
        } else {
            key[index] = 1;
            // Counts the make and every auto-repeat. It stops at the top of
            // its range instead of wrapping, so a held key never reads as 0.
            if (s.lastkey[index] != UINT_MAX) ++s.lastkey[index];
        }

        // per-device state: same fixed-up key, so a device table always
        // agrees with the merged key[] for the same event
        if (slot >= 0) {
            KbdDev& dev = s.kbds.devs[slot];
            dev.seen.store(1, std::memory_order_relaxed);
            dev.keys[index] = isBreak ? 0 : 1;
        }
    }

    // Callbacks run with no lock held, so they may call back into the library.
    const KeyCallback callback = s.keyCallback.load(std::memory_order_relaxed);
    if (callback)
        callback(static_cast<int>(index), static_cast<int>(scanCode), isBreak ? 0 : 1, GetModifierFlags());
}

void processMouse(State& s, const RAWINPUT& record) {
    const RAWMOUSE& mouse = record.data.mouse;
    const long deltaX = mouse.lLastX;
    const long deltaY = mouse.lLastY;
    const USHORT buttonFlags = mouse.usButtonFlags;

    // usButtonFlags is a bitmask - several flags can be set in one record.
    // The wheel delta is a signed 16-bit value stored in an unsigned field.
    const long wheelDelta = (buttonFlags & RI_MOUSE_WHEEL)
        ? static_cast<long>(static_cast<SHORT>(mouse.usButtonData)) : 0L;

    struct ButtonEvent { int button; int action; };
    ButtonEvent events[6];
    int eventCount = 0;
    long positionX = 0, positionY = 0;

    {
        std::unique_lock<std::mutex> lock(s.stateMutex);
        if (s.paused.load(std::memory_order_relaxed)) return;
        const int slot = deviceSlot(s, lock, s.mice, record.header.hDevice, "mouse");
        // see processKeyboard: the pause check must come after deviceSlot
        if (s.paused.load(std::memory_order_relaxed)) return;

        // The merged motion accumulates every delta. The absolute position
        // advances by this record's delta only.
        s.dx.fetch_add(deltaX, std::memory_order_relaxed);
        s.dy.fetch_add(deltaY, std::memory_order_relaxed);
        positionX = s.x.fetch_add(deltaX, std::memory_order_relaxed) + deltaX;
        positionY = s.y.fetch_add(deltaY, std::memory_order_relaxed) + deltaY;
        if (wheelDelta) {
            s.dwheel.fetch_add(wheelDelta, std::memory_order_relaxed);
            s.wheel.fetch_add(wheelDelta, std::memory_order_relaxed);
        }

        // Button transitions, in a fixed order: for each button, down then up.
        int merged = mouse_b;
        int perDevice = 0;
        MouseDev* dev = nullptr;
        if (slot >= 0) {
            dev = &s.mice.devs[slot];
            perDevice = dev->buttons.load(std::memory_order_relaxed);
            dev->seen.store(1, std::memory_order_relaxed);
            dev->dx.fetch_add(deltaX, std::memory_order_relaxed);
            dev->dy.fetch_add(deltaY, std::memory_order_relaxed);
            if (wheelDelta) dev->dwheel.fetch_add(wheelDelta, std::memory_order_relaxed);
        }
        static const struct {
            USHORT downFlag;
            USHORT upFlag;
        } kButtons[3] = {
            { RI_MOUSE_LEFT_BUTTON_DOWN,   RI_MOUSE_LEFT_BUTTON_UP },
            { RI_MOUSE_RIGHT_BUTTON_DOWN,  RI_MOUSE_RIGHT_BUTTON_UP },
            { RI_MOUSE_MIDDLE_BUTTON_DOWN, RI_MOUSE_MIDDLE_BUTTON_UP },
        };
        for (int b = 0; b < 3; b++) {
            const int bit = 1 << b;
            if (buttonFlags & kButtons[b].downFlag) {
                merged |= bit;
                perDevice |= bit;
                events[eventCount++] = { b, 1 };
            }
            if (buttonFlags & kButtons[b].upFlag) {
                merged &= ~bit;
                perDevice &= ~bit;
                events[eventCount++] = { b, 0 };
            }
        }
        mouse_b = merged;
        if (dev) dev->buttons.store(perDevice, std::memory_order_relaxed);
    }

    // Callbacks run with no lock held. The modifier state is read only when a
    // button callback will use it.
    const CursorPositionCallback cursor = s.cursorCallback.load(std::memory_order_relaxed);
    if (cursor)
        cursor(static_cast<double>(positionX), static_cast<double>(positionY));

    const MouseButtonCallback button = s.mouseButtonCallback.load(std::memory_order_relaxed);
    if (button && eventCount > 0) {
        const int mods = GetModifierFlags();
        for (int i = 0; i < eventCount; i++)
            button(events[i].button, events[i].action, mods);
    }
}

void processRecord(State& s, const RAWINPUT& record) {
    if (record.header.dwType == RIM_TYPEKEYBOARD)
        processKeyboard(s, record);
    else if (record.header.dwType == RIM_TYPEMOUSE)
        processMouse(s, record);
}

// ---------------------------------------------------------------------------
// Worker thread and submission
// ---------------------------------------------------------------------------

void workerMain(State& s) {
    t_onWorker = true;
    std::vector<RAWINPUT> batch;
    std::unique_lock<std::mutex> lock(s.queueMutex);
    for (;;) {
        s.workCv.wait(lock, [&s] { return !s.running || !s.queue.empty(); });
        if (!s.running)
            return;

        // The queue gets the (empty) vector this thread used last time, so
        // neither side allocates in steady state.
        batch.swap(s.queue);
        s.busy = true;
        lock.unlock();

        for (const RAWINPUT& record : batch)
            processRecord(s, record);
        batch.clear();

        lock.lock();
        s.busy = false;
        if (s.queue.empty())
            s.idleCv.notify_all();
    }
}

// Hands one record to the worker, or processes it here in synchronous mode.
void submit(State& s, const RAWINPUT& record) {
    if (!s.threaded.load(std::memory_order_acquire)) {
        processRecord(s, record);
        return;
    }
    try {
        {
            std::lock_guard<std::mutex> lock(s.queueMutex);
            if (!s.running) return;
            s.queue.push_back(record);
        }
        s.workCv.notify_one();
    } catch (...) {
        // Out of memory: drop this record rather than throw into the window procedure.
    }
}

// Clears every key, button and pending motion. Called with the state mutex held.
void clearInputState(State& s) {
    std::memset(key, 0, sizeof(key));
    std::memset(s.lastkey, 0, sizeof(s.lastkey));
    mouse_b = 0;
    s.dx.store(0, std::memory_order_relaxed);
    s.dy.store(0, std::memory_order_relaxed);
    s.dwheel.store(0, std::memory_order_relaxed);

    const int mice = s.mice.size();
    for (int i = 0; i < mice; i++) {
        MouseDev& dev = s.mice.devs[i];
        dev.dx.store(0, std::memory_order_relaxed);
        dev.dy.store(0, std::memory_order_relaxed);
        dev.dwheel.store(0, std::memory_order_relaxed);
        dev.buttons.store(0, std::memory_order_relaxed);
    }
    const int kbds = s.kbds.size();
    for (int i = 0; i < kbds; i++)
        std::memset(s.kbds.devs[i].keys, 0, sizeof(s.kbds.devs[i].keys));
}

// Unregisters the keyboard and mouse usages. (Removal takes a null target.)
void unregisterDevices() {
    RAWINPUTDEVICE devices[2] = {};
    devices[0].usUsagePage = 0x01;
    devices[0].usUsage = 0x02;
    devices[0].dwFlags = RIDEV_REMOVE;
    devices[1].usUsagePage = 0x01;
    devices[1].usUsage = 0x06;
    devices[1].dwFlags = RIDEV_REMOVE;
    RegisterRawInputDevices(devices, 2, sizeof(devices[0]));
}

// Stops the session. Called with the lifecycle mutex held.
void shutdownLocked(State& s) {
    if (!s.initialized) return;

    // Gate new input first, then stop the worker: nothing can enter the
    // queue after 'running' is cleared, and anything still queued is dropped.
    s.active.store(false, std::memory_order_release);
    unregisterDevices();
    {
        std::lock_guard<std::mutex> lock(s.queueMutex);
        s.running = false;
        s.queue.clear();
    }
    s.workCv.notify_all();
    s.idleCv.notify_all();
    if (s.worker.joinable()) s.worker.join();
    s.initialized = false;
    logMessage("RawInput: shut down");
}

} // namespace

// =============================================================================
// Public API: lifecycle
// =============================================================================

void RawInput_SetSynchronous(bool enabled) {
    state().synchronousRequested.store(enabled, std::memory_order_relaxed);
}

void RawInput_SetLogCallback(void (*fn)(const char* message)) {
    state().logCallback.store(fn, std::memory_order_relaxed);
}

void RawInput_SetUsbIdsPath(const char* utf8Path) {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.usbMutex);
    s.usbIdsPath = utf8Path ? utf8Path : "";
    s.usbIdsLoaded = false;
    s.usbIds = UsbIdsTable();
}

HRESULT RawInput_Initialize(HWND hWnd) {
    State& s = state();
    if (t_onWorker) {
        logMessage("RawInput_Initialize: called from an input callback; ignored");
        return E_FAIL;
    }
    std::lock_guard<std::mutex> lifecycle(s.lifecycleMutex);

    // Shut the library down at exit even if the program never calls Shutdown:
    // a joinable std::thread alive at exit would otherwise terminate the process.
    static std::once_flag exitHandler;
    std::call_once(exitHandler, [] { std::atexit(RawInput_Shutdown); });

    if (s.initialized) {
        logMessage("RawInput_Initialize: already initialized, shutting down previous session");
        shutdownLocked(s);
    }

    {
        std::lock_guard<std::mutex> lock(s.stateMutex);
        std::memset(key, 0, sizeof(key));
        std::memset(s.lastkey, 0, sizeof(s.lastkey));
        mouse_b = 0;
        s.x = 0;
        s.y = 0;
        s.wheel = 0;
        s.dx = 0;
        s.dy = 0;
        s.dwheel = 0;
        s.mice.reset();
        s.kbds.reset();
    }
    s.hwnd.store(hWnd, std::memory_order_relaxed);

    RAWINPUTDEVICE devices[2] = {};
    devices[0].usUsagePage = 0x01;
    devices[0].usUsage = 0x02;                  // mouse
    devices[0].dwFlags = RIDEV_INPUTSINK;
    devices[0].hwndTarget = hWnd;
    devices[1].usUsagePage = 0x01;
    devices[1].usUsage = 0x06;                  // keyboard
    devices[1].dwFlags = RIDEV_INPUTSINK;
    devices[1].hwndTarget = hWnd;
    if (!RegisterRawInputDevices(devices, 2, sizeof(devices[0]))) {
        logMessage("RawInput_Initialize: RegisterRawInputDevices failed (error %lu)", GetLastError());
        return E_FAIL;
    }

    enumerateDevices(s);
    logMessage("RawInput: %d mouse device(s), %d keyboard device(s) present",
         s.mice.size(), s.kbds.size());

    const bool threaded = !s.synchronousRequested.load(std::memory_order_relaxed);
    if (threaded) {
        try {
            {
                std::lock_guard<std::mutex> lock(s.queueMutex);
                s.queue.clear();
                s.running = true;
                s.busy = false;
            }
            s.worker = std::thread(workerMain, std::ref(s));
        } catch (...) {
            {
                std::lock_guard<std::mutex> lock(s.queueMutex);
                s.running = false;
            }
            unregisterDevices();
            logMessage("RawInput_Initialize: could not start the worker thread");
            return E_FAIL;
        }
    }
    s.threaded.store(threaded, std::memory_order_release);
    s.initialized = true;
    s.active.store(true, std::memory_order_release);
    logMessage("RawInput: initialized (%s)", threaded ? "worker thread" : "synchronous");
    return S_OK;
}

void RawInput_Shutdown() {
    State& s = state();
    if (t_onWorker) {
        logMessage("RawInput_Shutdown: called from an input callback; ignored");
        return;
    }
    std::lock_guard<std::mutex> lifecycle(s.lifecycleMutex);
    shutdownLocked(s);
}

LRESULT RawInput_ProcessInput(HWND hWnd, WPARAM wParam, LPARAM lParam) {
    State& s = state();
    if (s.active.load(std::memory_order_acquire) && !s.paused.load(std::memory_order_relaxed)) {
        RAWINPUT input = {};
        UINT size = sizeof(input);
        const UINT got = GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT,
                                         &input, &size, sizeof(RAWINPUTHEADER));
        // The call returns the bytes copied (less than sizeof(RAWINPUT) for a
        // keyboard record) or (UINT)-1 on failure, including a record too
        // large for the buffer. A failed record is dropped.
        if (got != (UINT)-1 && got >= sizeof(RAWINPUTHEADER))
            submit(s, input);
    }
    // Raw Input requires the default procedure to run for its cleanup.
    return DefWindowProc(hWnd, WM_INPUT, wParam, lParam);
}

void RawInput_Inject(const RAWINPUT& input) {
    State& s = state();
    if (s.active.load(std::memory_order_acquire) && !s.paused.load(std::memory_order_relaxed))
        submit(s, input);
}

void RawInput_Drain() {
    State& s = state();
    // A callback runs on the worker; waiting for the worker from there would
    // wait for itself.
    if (t_onWorker) return;
    std::unique_lock<std::mutex> lock(s.queueMutex);
    // Without a running worker there is nothing to wait for (synchronous
    // mode, no session, or a session that has shut down).
    s.idleCv.wait(lock, [&s] { return !s.running || (s.queue.empty() && !s.busy); });
}

// =============================================================================
// Public API: pause, settings, callbacks
// =============================================================================

void RawInput_SetPaused(bool paused) {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.stateMutex);
    // The flag changes with the state mutex held, and every record checks it
    // under that mutex before it touches any state. A record that was already
    // queued when this ran therefore cannot set a key after the clear below.
    const bool wasPaused = s.paused.exchange(paused);
    if (!paused || wasPaused) return;

    clearInputState(s);

    // Records still queued are discarded unprocessed. (State mutex, then
    // queue mutex: the order documented at the top of the file.)
    std::lock_guard<std::mutex> queueLock(s.queueMutex);
    s.queue.clear();
    if (!s.busy) s.idleCv.notify_all();
}

void set_mouse_mickey_scale(float scale) {
    state().mouseScale.store(scale, std::memory_order_relaxed);
}

void SetKeyCallback(KeyCallback callback) {
    state().keyCallback.store(callback, std::memory_order_relaxed);
}

void SetMouseButtonCallback(MouseButtonCallback callback) {
    state().mouseButtonCallback.store(callback, std::memory_order_relaxed);
}

void SetCursorPositionCallback(CursorPositionCallback callback) {
    state().cursorCallback.store(callback, std::memory_order_relaxed);
}

// Returns a bitmask of the modifier keys held right now, system-wide.
int GetModifierFlags() {
    int mods = 0;
    if (GetAsyncKeyState(VK_SHIFT) & 0x8000)
        mods |= RI_MOD_SHIFT;
    if (GetAsyncKeyState(VK_CONTROL) & 0x8000)
        mods |= RI_MOD_CONTROL;
    if (GetAsyncKeyState(VK_MENU) & 0x8000)
        mods |= RI_MOD_ALT;
    if ((GetAsyncKeyState(VK_LWIN) & 0x8000) || (GetAsyncKeyState(VK_RWIN) & 0x8000))
        mods |= RI_MOD_SUPER;
    return mods;
}

void test_clr() {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.stateMutex);
    std::memset(key, 0, sizeof(key));
    std::memset(s.lastkey, 0, sizeof(s.lastkey));
}

// =============================================================================
// Public API: multiple mice
// =============================================================================

int RawInput_GetMouseCount() {
    return state().mice.size();
}

const char* RawInput_GetMouseName(int index) {
    const DeviceTable<MouseDev, RI_MAX_MICE>& mice = state().mice;
    if (index < 0 || index >= mice.size()) return "NONE";
    return mice.devs[index].name.c_str();
}

// Per-device relative motion, read and reset, mickey-scaled.
// index = -1 reads the merged stream (identical to get_mouse_mickeys).
void get_mouse_mickeys_ex(int index, int* mickeyx, int* mickeyy) {
    if (index < 0) {
        get_mouse_mickeys(mickeyx, mickeyy);
        return;
    }

    State& s = state();
    if (index >= s.mice.size()) {
        *mickeyx = *mickeyy = 0;
        return;
    }
    MouseDev& dev = s.mice.devs[index];
    const long movedX = dev.dx.exchange(0, std::memory_order_relaxed);
    const long movedY = dev.dy.exchange(0, std::memory_order_relaxed);
    const float scale = s.mouseScale.load(std::memory_order_relaxed);
    *mickeyx = static_cast<int>(movedX * scale);
    *mickeyy = static_cast<int>(movedY * scale);
}

int RawInput_GetMouseButtons(int index) {
    if (index < 0) return mouse_b;
    const DeviceTable<MouseDev, RI_MAX_MICE>& mice = state().mice;
    if (index >= mice.size()) return 0;
    return mice.devs[index].buttons.load(std::memory_order_relaxed);
}

// 1 once the device has actually produced input. Lets a UI tell real mice
// from phantom mouse collections that composite keyboards expose (which
// enumerate but never move).
int RawInput_MouseSeenInput(int index) {
    const DeviceTable<MouseDev, RI_MAX_MICE>& mice = state().mice;
    if (index < 0 || index >= mice.size()) return 0;
    return mice.devs[index].seen.load(std::memory_order_relaxed);
}

// The sanitized device path - the stable identity used to persist assignments.
const char* RawInput_GetMousePath(int index) {
    const DeviceTable<MouseDev, RI_MAX_MICE>& mice = state().mice;
    if (index < 0 || index >= mice.size()) return "";
    return mice.devs[index].path.c_str();
}

// Looks a device up by its persisted path. Returns the CURRENT index (which
// may differ from the index when the assignment was saved - Windows does not
// guarantee a stable enumeration order), or -1 if the device is not attached.
int RawInput_FindMouseByPath(const char* path) {
    if (!path || !path[0]) return -1;
    const DeviceTable<MouseDev, RI_MAX_MICE>& mice = state().mice;
    const int n = mice.size();
    for (int i = 0; i < n; i++)
        if (mice.devs[i].path == path) return i;
    return -1;
}

// =============================================================================
// Public API: multiple keyboards (twins of the mouse set above)
// =============================================================================

int RawInput_GetKeyboardCount() {
    return state().kbds.size();
}

const char* RawInput_GetKeyboardName(int index) {
    const DeviceTable<KbdDev, RI_MAX_KBDS>& kbds = state().kbds;
    if (index < 0 || index >= kbds.size()) return "NONE";
    return kbds.devs[index].name.c_str();
}

const char* RawInput_GetKeyboardPath(int index) {
    const DeviceTable<KbdDev, RI_MAX_KBDS>& kbds = state().kbds;
    if (index < 0 || index >= kbds.size()) return "";
    return kbds.devs[index].path.c_str();
}

int RawInput_FindKeyboardByPath(const char* path) {
    if (!path || !path[0]) return -1;
    const DeviceTable<KbdDev, RI_MAX_KBDS>& kbds = state().kbds;
    const int n = kbds.size();
    for (int i = 0; i < n; i++)
        if (kbds.devs[i].path == path) return i;
    return -1;
}

int RawInput_KeyboardSeenInput(int index) {
    const DeviceTable<KbdDev, RI_MAX_KBDS>& kbds = state().kbds;
    if (index < 0 || index >= kbds.size()) return 0;
    return kbds.devs[index].seen.load(std::memory_order_relaxed);
}

// Key state on a specific keyboard (VK-indexed, same fix-ups as the merged
// key[]). index = -1 reads the merged state.
int RawInput_IsKeyDownEx(int index, int vk) {
    if (index < 0) return key[vk & 0xff];
    const DeviceTable<KbdDev, RI_MAX_KBDS>& kbds = state().kbds;
    if (index >= kbds.size()) return 0;
    return kbds.devs[index].keys[vk & 0xff];
}

// =============================================================================
// Public API: keyboard state
// =============================================================================

int isKeyHeld(int vkCode) { return static_cast<int>(state().lastkey[vkCode & 0xff]); }

bool IsKeyDown(int vkCode) { return key[vkCode & 0xff] != 0; }

bool IsKeyUp(int vkCode) { return key[vkCode & 0xff] == 0; }

// =============================================================================
// Public API: merged mouse state
// =============================================================================

// The actual cursor position in client coordinates; independent of the raw
// input accumulation.
void get_mouse_win(int* mickeyx, int* mickeyy) {
    POINT cursor = {};
    GetCursorPos(&cursor);
    ScreenToClient(state().hwnd.load(std::memory_order_relaxed), &cursor);
    *mickeyx = cursor.x;
    *mickeyy = cursor.y;
}

// Relative motion since the last call, scaled; resets it. exchange(0) takes
// the accumulated value and zeroes it in one step, so motion that arrives
// meanwhile is kept for the next read.
void get_mouse_mickeys(int* mickeyx, int* mickeyy) {
    State& s = state();
    const long movedX = s.dx.exchange(0, std::memory_order_relaxed);
    const long movedY = s.dy.exchange(0, std::memory_order_relaxed);
    const float scale = s.mouseScale.load(std::memory_order_relaxed);
    *mickeyx = static_cast<int>(movedX * scale);
    *mickeyy = static_cast<int>(movedY * scale);
}

int32_t GetMouseX() { return state().x.load(std::memory_order_relaxed); }
int32_t GetMouseY() { return state().y.load(std::memory_order_relaxed); }
int32_t GetMouseWheel() { return state().wheel.load(std::memory_order_relaxed); }
void SetMouseX(int32_t x) { state().x.store(x, std::memory_order_relaxed); }
void SetMouseY(int32_t y) { state().y.store(y, std::memory_order_relaxed); }
void SetMouseWheel(int32_t wheel) { state().wheel.store(wheel, std::memory_order_relaxed); }

int32_t GetMouseXChange() { return state().dx.load(std::memory_order_relaxed); }
int32_t GetMouseYChange() { return state().dy.load(std::memory_order_relaxed); }
int32_t GetMouseWheelChange() { return state().dwheel.load(std::memory_order_relaxed); }

bool IsMouseLButtonDown() { return (mouse_b & 0x01) != 0; }
bool IsMouseLButtonUp() { return (mouse_b & 0x01) == 0; }
bool IsMouseRButtonDown() { return (mouse_b & 0x02) != 0; }
bool IsMouseRButtonUp() { return (mouse_b & 0x02) == 0; }
bool IsMouseMButtonDown() { return (mouse_b & 0x04) != 0; }
bool IsMouseMButtonUp() { return (mouse_b & 0x04) == 0; }
