//==========================================================================
// AAE - Another Arcade Emulator
// Copyright (C) 2026 Tim Cottrill - GNU GPL v3 or later.
//==========================================================================
//==============================================================================
// evdev_joystick.cpp -- the Linux implementation of the joystick.h contract.
//
// Sibling of system/input/Joystick.cpp, which is the Win32 (XInput/WinMM)
// implementation of the same header. The split mirrors Windows deliberately:
// there, rawinput.cpp owns keyboards and mice and Joystick.cpp owns pads, each
// enumerating its own devices. Same here.
//
// joy[] is filled to match the XInput layout that joystick.h documents and
// Joystick.cpp produces - two sticks, sixteen buttons in a fixed order. Axes
// are normalised to raw floats; the shared shaping pass (joy_shape_pass,
// built on stick_shape) then sets pos (-127..127), the digital flags d1/d2
// and the shaped values from the stick settings. The D-pad is applied after
// it as a dpad_x/dpad_y overlay on pos and d1/d2, never written to shaped.
// Anything reading joy_x / joy_b1 / joy_hat must not be able to tell which
// platform it is on.
//
// HOW A PAD'S EVDEV CODES BECOME THAT LAYOUT is decided per device by pad_db.h:
// the device is looked up in SDL's gamepad mapping database (SDL_GAMECONTROLLERCONFIG,
// an optional gamecontrollerdb.txt, then the built-in SDL list), else SDL's Linux
// automapper rules, else - for flight sticks and arcade encoders - raw button
// order. The result is a PadLayout ("canonical control <- evdev source") that
// the event handler and PublishPad below simply follow.
//==============================================================================
#include "evdev_device.h"

#include "device_class.h"
#include "joystick.h"
#include "joy_shape_pass.h"
#include "pad_db.h"
#include "pad_map.h"
#include "sdl_gamepad_db_linux.h"
#include "stick_shape.h"
#include "sys_log.h"

#include <algorithm>
#include <cerrno>
#include <climits>      // PATH_MAX
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>        // clock_gettime, for the input timing lines in the log
#include <string>
#include <vector>

//------------------------------------------------------------------------------
// Globals the contract declares extern.
//------------------------------------------------------------------------------
int num_joysticks = 0;
int _joystick_installed = 0;
JOYSTICK_INFO joy[MAX_JOYSTICKS] = {};

namespace {

constexpr int RESCAN_FRAMES       = 120;  // ~2s at 60fps

const char* const kButtonNames[16] = {
	"A", "B", "X", "Y",
	"LB", "RB",
	"Back", "Start",
	"LStick", "RStick",
	"DPadUp", "DPadDown", "DPadLeft", "DPadRight",
	"LT", "RT"
};

//------------------------------------------------------------------------------
// One connected pad.
//
// Slots are STABLE: a pad keeps its joy[] index for the life of the process,
// identified by its by-id path, so a mid-session unplug does not renumber the
// other players. This is the same guarantee Joystick.cpp gives by mapping
// XInput slot directly to joy index.
//------------------------------------------------------------------------------
struct PadSlot {
	int         devIndex  = -1;      // into s_devices, -1 when detached
	bool        connected = false;
	// True when the device resolved to a gamepad layout (an SDL database hit or
	// the automapper, see pad_db.h) - which includes a DirectInput-style pad the
	// database knows although it has no BTN_GAMEPAD. A raw joystick (flight
	// stick, arcade encoder: Classify() also admits those, and bare ABS_X/ABS_Y
	// devices) is NOT a gamepad and never fires system chords.
	bool        isGamepad = false;
	// Steam virtual pad while Steam is not hiding the physical ones (see
	// pad_demote_steam_virtual). The ONE kind of slot that may move: a physical
	// gamepad hotplugged later is inserted ahead of it (pad_hotplug_slot).
	bool        demoted   = false;
	PadLayout   layout;             // canonical control <- evdev source
	std::string name;
	// What the slot is kept under: the by-id path, or for a pad without one a
	// stable string built from its ids (PadIdentity). Never the event number.
	std::string identity;
	// The node it is on now, in the form older builds saved as its identity
	// ("_dev_input_event29"), so an aae.ini from one still finds it.
	std::string legacyNode;
	// USB ids of the device, copied to joy[].vendor_id/product_id by SetupDescriptor.
	uint16_t vendorId = 0, productId = 0;

	uint16_t buttons = 0;          // AAE_JOYBTN_* bitmask, derived in PublishPad

	// Raw axis values as reported, plus the range needed to scale them, BY ABS
	// CODE (one code can feed several controls, e.g. lefttrigger:+a2 and
	// righttrigger:-a2). The range is read per device with EVIOCGABS and NEVER
	// assumed: the test pad advertises 0..1023 for the left stick and
	// -2048..2047 for the right, and code with an XInput-shaped -32768..32767
	// assumption reads both as pinned hard over. Only codes the layout uses are
	// read at attach; the rest stay !present.
	struct Axis {
		bool present = false;
		int  raw = 0, min = 0, max = 0;
	};
	Axis abs[PADDB_NUM_ABS];

	// Non-gamepad devices (flight sticks, arcade encoders): every absolute axis
	// the device has beyond the canonical stick 0 / stick 1 sources, each exposed
	// as its own unsigned 1-axis stick (stick[2 + e]). Decided at attach.
	int extraCode[MAX_JOYSTICK_STICKS] = {};
	int numExtra = 0;

	// Key state by code, kept raw like the axes; controls are derived from it
	// (and from the layout) in PublishPad.
	bool keyDown[PADDB_NUM_KEYS] = {};

	int comboHoldFrames[JOY_MAX_COMBOS] = {0};

	// The kernel's `fuzz` filtering on this device's analog axes (see ClearFuzz).
	// fuzzAxes is decided at attach: the axes AAE may clear, empty for a device it
	// must leave alone (an arcade encoder). `changed` is set only for an axis whose
	// fuzz AAE really wrote to 0; `original` is what to put back. fuzzCleared is
	// true between ClearFuzz and RestoreFuzz.
	struct FuzzAxis {
		int  code = 0;
		char name[12] = {0};
		int  original = 0;
		bool changed = false;
	};
	std::vector<FuzzAxis> fuzzAxes;
	bool fuzzCleared = false;

	// Input timing over the current ~10 s window, for the log (see
	// poll_joystick). A report is one SYN_REPORT packet from the device.
	int    statReports   = 0;      // reports read
	double statMaxAgeMs  = 0.0;    // oldest a report was when read (kernel stamp -> read)
	int    statMaxBatch  = 0;      // most reports read in one poll
	double statBatchGapMs = 0.0;   // how long the pad had been silent before that poll
	double statLastReportMs = 0.0; // kernel time of the last report seen
	double statMaxGapMs  = 0.0;    // longest gap between two consecutive reports in use
};

PadSlot s_pads[MAX_JOYSTICKS];
int s_numPads = 0;

std::vector<EvdevDevice> s_devices;

// Nodes already probed and decided about, including rejects - see ScanPads.
std::vector<std::string> s_examined;

// Known pad nodes (in s_devices) whose replugged device was refused - not a
// gamepad, or filtered by joystick_ignore / Steam's hiding vars. Kept closed
// until the node disappears, so the refusal is logged once.
std::vector<std::string> s_replugRejected;

// Nodes of Steam virtual pads left out because a physical gamepad is connected
// (pad_leave_out_steam_copy). Not probed again while that holds; when the last
// physical gamepad goes they are forgotten here and in s_examined, so the next
// scan attaches them (ScanPads).
std::vector<std::string> s_suppressed;

// aae.ini [input] joystick_ignore, set by the entry point before install_joystick
// (the backend cannot read the ini itself - see joystick.h).
std::string s_ignoreList;

// Steam's SDL_GAMECONTROLLER_IGNORE_DEVICES[_EXCEPT] (see joystick.h): the
// physical pads Steam replaced with virtual ones. Empty = unset.
std::string s_steamIgnore;
std::string s_steamExcept;

// aae.ini [input] linux_axis_fuzz (joystick_set_axis_fuzz_clear). Default: clear.
// install_joystick runs before the ini is read, so pads attached at install time
// are cleared under this default and put back if the setter later says keep.
bool s_fuzzClear = true;

// Extra SDL mapping lines (joystick_set_mapping_sources), searched before the
// built-in list. The pointer vectors are what pad_db_find walks.
std::vector<std::string> s_envLines, s_userLines;
std::vector<const char*> s_envPtrs,  s_userPtrs;

JoystickHotplugCallback s_hotplugCallback = nullptr;
bool s_deviceChangePending = false;
int  s_rescanCountdown = 0;

// Combo mask -> index, allocated on first use. Same scheme as Joystick.cpp.
uint16_t s_comboMasks[JOY_MAX_COMBOS] = {0};
int      s_numCombos = 0;

int GetComboIndex(uint16_t mask)
{
	for (int i = 0; i < s_numCombos; i++)
		if (s_comboMasks[i] == mask) return i;
	if (s_numCombos >= JOY_MAX_COMBOS) return 0;
	s_comboMasks[s_numCombos] = mask;
	return s_numCombos++;
}

int ClampInt(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

//------------------------------------------------------------------------------
// An axis is normalised from its OWN advertised range (EVIOCGABS) to -1..1 by
// stickshape::Normalize; the dead zone, saturation and digital thresholds are
// the shared pass's business (joy_shape_pass.h), not this backend's. A device's
// resting value is the CENTRE of its range, not zero: the test pad's left stick
// rests at 511 within 0..1023. The driver's own `flat` is deliberately ignored,
// so the user's configured dead zone is the only one applied.
//------------------------------------------------------------------------------
float NormalizeAxis(const PadSlot::Axis& a, bool invert)
{
	if (!a.present) return 0.0f;
	// Normalise about the true midpoint (doubled values): an 8-bit axis resting at 128
	// (0..255) gives 0, not 1/128, so an idle encoder never counts as "moved".
	return stickshape::Normalize(2 * a.raw,
		stickshape::AxisCal{ 2 * a.min, a.min + a.max, 2 * a.max, invert });
}

// Name shown for an extra axis.
const char* ExtraAxisName(int code)
{
	switch (code) {
	case ABS_Z:        return "Z";
	case ABS_RX:       return "RX";
	case ABS_RY:       return "RY";
	case ABS_RZ:       return "RZ";
	case ABS_THROTTLE: return "Throttle";
	case ABS_RUDDER:   return "Rudder";
	case ABS_WHEEL:    return "Wheel";
	case ABS_GAS:      return "Gas";
	case ABS_BRAKE:    return "Brake";
	case ABS_MISC:     return "Misc";
	default:           return "Axis";
	}
}

// Absolute axes a non-gamepad device may expose beyond its canonical sticks, in
// the order they are appended. Never the hats (ABS_HAT*), which are D-pad sources.
const int kExtraAxisCodes[] = {
	ABS_Z, ABS_RX, ABS_RY, ABS_RZ, ABS_THROTTLE, ABS_RUDDER, ABS_WHEEL,
	ABS_GAS, ABS_BRAKE, ABS_MISC
};

void ResetJoyEntry(int index)
{
	JOYSTICK_INFO& j = joy[index];
	j.flags = 0;
	j.num_sticks = 0;
	j.num_buttons = 0;
	j.is_gamepad = 0;
	j.vendor_id = 0;
	j.product_id = 0;
	for (int s = 0; s < MAX_JOYSTICK_STICKS; s++) {
		j.stick[s].flags = 0;
		j.stick[s].gate4 = 0;
		j.stick[s].num_axis = 0;
		j.stick[s].name = "n/a";
		for (int a = 0; a < MAX_JOYSTICK_AXIS; a++) {
			j.stick[s].axis[a].pos = 0;
			j.stick[s].axis[a].d1 = 0;
			j.stick[s].axis[a].d2 = 0;
			j.stick[s].axis[a].name = "n/a";
		}
	}
	for (int b = 0; b < MAX_JOYSTICK_BUTTONS; b++) {
		j.button[b].b = 0;
		j.button[b].name = "n/a";
	}
	// Also zeroes raw/shaped/has_raw/dpad/triggers and this slot's latches.
	// Only ever reached on install, remove, disconnect and a slot move - never
	// from the per-poll path - so dropping the latches here is right.
	joy_shape_clear(j, index);
}

void SetupDescriptor(int index)
{
	JOYSTICK_INFO& j = joy[index];
	const PadSlot& p = s_pads[index];
	j.flags = JOYFLAG_DIGITAL | JOYFLAG_ANALOGUE | JOYFLAG_SIGNED;
	// Same meaning as on Windows (joystick.h): 1 = fills the canonical XInput
	// layout and is eligible for system chords. Gated on BTN_GAMEPAD rather
	// than hardcoded because Classify() also attaches BTN_JOYSTICK sticks.
	j.is_gamepad = p.isGamepad ? 1 : 0;
	j.vendor_id = p.vendorId;
	j.product_id = p.productId;

	j.stick[0].flags = j.flags;
	j.stick[0].num_axis = 2;
	j.stick[0].name = "Left Stick";
	j.stick[0].axis[0].name = "X";
	j.stick[0].axis[1].name = "Y";
	j.stick[0].has_raw = 1;

	j.stick[1].flags = j.flags;
	j.stick[1].num_axis = 2;
	j.stick[1].name = "Right Stick";
	j.stick[1].axis[0].name = "X";
	j.stick[1].axis[1].name = "Y";
	j.stick[1].has_raw = 1;

	int n = 2;
	if (!p.isGamepad) {
		for (int e = 0; e < p.numExtra && n < MAX_JOYSTICK_STICKS; e++, n++) {
			JOYSTICK_STICK_INFO& st = j.stick[n];
			st.flags = JOYFLAG_DIGITAL | JOYFLAG_ANALOGUE | JOYFLAG_UNSIGNED;
			st.num_axis = 1;
			st.name = ExtraAxisName(p.extraCode[e]);
			st.axis[0].name = "";
			st.has_raw = 1;
		}
	}
	for (int s = n; s < MAX_JOYSTICK_STICKS; s++) j.stick[s].has_raw = 0;
	j.num_sticks = n;

	// Gamepads carry two analog triggers (the pass ORs them into buttons 14/15).
	j.num_triggers = p.isGamepad ? 2 : 0;

	j.num_buttons = 16;
	for (int b = 0; b < 16; b++)
		j.button[b].name = kButtonNames[b];
}

//------------------------------------------------------------------------------
// Layout -> values. Everything below reads the PadLayout, never an evdev code
// by name.
//------------------------------------------------------------------------------

// Only called for codes the layout uses, which came from the device's own
// capability bits, so EVIOCGABS success is the presence test (no extra ioctl).
void ReadAxisRange(const EvdevDevice& dev, int code, PadSlot::Axis& out)
{
	input_absinfo info {};
	if (code < 0 || code >= PADDB_NUM_ABS || !dev.GetAbsInfo(code, &info)) {
		out.present = false;
		return;
	}
	out.present = true;
	out.min  = info.minimum;
	out.max  = info.maximum;
	out.raw  = info.value;      // current position, so a stick held at startup
	                            // is not reported as centred
}

// Which abs codes a layout reads (a hat reads its X axis and the one after it).
void UsedAbsCodes(const PadLayout& l, bool used[PADDB_NUM_ABS])
{
	for (int i = 0; i < PADDB_NUM_ABS; i++) used[i] = false;
	auto mark = [&](const PadSrc& s) {
		if (s.kind == PADSRC_AXIS && s.code < PADDB_NUM_ABS) used[s.code] = true;
		if (s.kind == PADSRC_HAT && s.code + 1 < PADDB_NUM_ABS) used[s.code] = used[s.code + 1] = true;
	};
	for (const PadSrc& s : l.btn)   mark(s);
	for (const PadSrc& s : l.stick) mark(s);
}

// Where an axis stands as 0..255 for a trigger or an axis-as-button source.
// A full-range source measures min..max; a half-range one measures from the
// centre of the range to the + (or -) end, so "+a2" is zero until the axis
// leaves its centre. `invert` flips the result.
int AxisNorm255(const PadSlot::Axis& a, int half, bool invert)
{
	if (!a.present) return 0;
	return pad_db_axis_norm255(a.raw, a.min, a.max, half, invert);
}

// A left/right stick axis, -1..1, no dead zone (the shared pass applies it). A
// half-range source (unusual for a stick) keeps its 0..1 magnitude for either
// half, never negative - the same as before the shaping pass existed.
float StickRaw(const PadSlot& p, const PadSrc& s)
{
	if (s.kind != PADSRC_AXIS || s.code >= PADDB_NUM_ABS) return 0.0f;
	const PadSlot::Axis& a = p.abs[s.code];
	if (s.axisHalf != 0)
		return (float)AxisNorm255(a, s.axisHalf, s.invert) / 255.0f;
	return NormalizeAxis(a, s.invert);
}

// A hat's current direction against the SDL mask bits. A digital hat reports
// -1/0/+1, but a pad the automapper guessed digital may use another range
// (e.g. 0..2), so "negative"/"positive" is judged against the range midpoint.
bool HatPressed(const PadSlot& p, const PadSrc& s)
{
	if (s.code + 1 >= PADDB_NUM_ABS || !s.hatMask) return false;
	auto dir = [](const PadSlot::Axis& a) {
		if (!a.present) return 0;
		const int mid = (a.min + a.max) / 2;
		return a.raw < mid ? -1 : (a.raw > mid ? 1 : 0);
	};
	const int x = dir(p.abs[s.code]), y = dir(p.abs[s.code + 1]);
	const int bits = (y < 0 ? PADDB_HAT_UP : 0) | (x > 0 ? PADDB_HAT_RIGHT : 0) |
	                 (y > 0 ? PADDB_HAT_DOWN : 0) | (x < 0 ? PADDB_HAT_LEFT : 0);
	return (bits & s.hatMask) == s.hatMask;
}

// Is a digital control (button, d-pad direction, trigger-as-button) down?
// An axis counts as pressed past half of its (half) range.
bool SrcPressed(const PadSlot& p, const PadSrc& s)
{
	switch (s.kind) {
	case PADSRC_KEY:  return s.code < PADDB_NUM_KEYS && p.keyDown[s.code];
	case PADSRC_HAT:  return HatPressed(p, s);
	case PADSRC_AXIS: return s.code < PADDB_NUM_ABS &&
	                         AxisNorm255(p.abs[s.code], s.axisHalf, s.invert) > 127;
	default:          return false;
	}
}

// An analog trigger, 0..1. A full-range axis source measures min..max, a half
// range one from the centre to its end; a key/hat source is not analog (the
// caller handles the button, this reports 1 while it is down).
float TriggerRaw(const PadSlot& p, const PadSrc& s)
{
	if (s.kind == PADSRC_AXIS && s.code < PADDB_NUM_ABS) {
		const PadSlot::Axis& a = p.abs[s.code];
		if (!a.present) return 0.0f;
		if (s.axisHalf != 0)
			return (float)pad_db_axis_norm255(a.raw, a.min, a.max, s.axisHalf, s.invert) / 255.0f;
		return stickshape::NormalizeUnipolar(a.raw,
			stickshape::AxisCal{ a.min, (a.min + a.max) / 2, a.max, s.invert });
	}
	return SrcPressed(p, s) ? 1.0f : 0.0f;
}

// "LX=abs0 LY=abs1 RX=abs2 RY=abs5 LT=abs10 RT=abs9 dpad=hat0 A=key0x130 ..."
// (the formatter is shared with the Windows backend: pad_db_describe_layout)
std::string DescribeLayout(const PadLayout& l)
{
	char buf[512];
	pad_db_describe_layout(l, buf, sizeof(buf), PADDB_DESCRIBE_LINUX);
	return buf;
}

// Resolve one device: caps, then SDL_GAMECONTROLLERCONFIG, the user's
// gamecontrollerdb.txt, the built-in SDL list, the automapper, raw order - in
// that priority (see pad_db_resolve). Once per device, never per frame.
void ResolveLayout(const EvdevDevice& dev, PadDbCaps* caps, PadLayout* layout, bool* gamepad)
{
	dev.FillPadDbCaps(caps);

	PadDbList lists[3];
	int n = 0;
	if (!s_envPtrs.empty()) {
		lists[n].lines = s_envPtrs.data();
		lists[n].count = s_envPtrs.size();
		lists[n].label = "SDL_GAMECONTROLLERCONFIG";
		n++;
	}
	if (!s_userPtrs.empty()) {
		lists[n].lines = s_userPtrs.data();
		lists[n].count = s_userPtrs.size();
		lists[n].label = "user gamecontrollerdb.txt";
		n++;
	}
	lists[n].lines = kSdlLinuxGamepadDb;
	lists[n].count = sizeof(kSdlLinuxGamepadDb) / sizeof(kSdlLinuxGamepadDb[0]);
	lists[n].label = "SDL db";
	n++;

	pad_db_resolve(*caps, lists, n, layout, gamepad);
}

int RankOfLayout(const PadLayout& l) { return pad_rank(pad_db_layout_caps(l)); }

// "/dev/input/event12" -> 12. Numeric, because the nodes arrive sorted as
// strings (event10 before event2). Unparseable -> 0.
int EventNumber(const std::string& devNode)
{
	size_t i = devNode.size();
	while (i > 0 && devNode[i - 1] >= '0' && devNode[i - 1] <= '9') --i;
	return (i < devNode.size()) ? atoi(devNode.c_str() + i) : 0;
}

// True when the kernel device behind an event node was created in software
// (uinput) rather than by a hardware driver: its sysfs path resolves under
// /sys/devices/virtual/. Steam Input's pads are made this way, and the legacy
// one reports 045e:028e - the same ids as a real wired Xbox 360 pad. Steam's
// SDL_GAMECONTROLLER_IGNORE_DEVICES names PHYSICAL pads only, so it must never
// be applied to a virtual node, or hiding a real 360 pad would also hide the
// virtual pad that replaces it and leave no controller at all. Uses sysfs, not
// /dev/input/by-id: Bluetooth pads are physical but have no by-id entry.
// If sysfs cannot be read (unusual sandbox), the node is treated as physical,
// which is the pre-existing behaviour.
bool IsVirtualInputNode(const std::string& devNode)
{
	const size_t slash = devNode.find_last_of('/');
	const std::string base = (slash == std::string::npos) ? devNode : devNode.substr(slash + 1);
	const std::string sysPath = "/sys/class/input/" + base;
	char resolved[PATH_MAX] = {0};
	if (!realpath(sysPath.c_str(), resolved)) return false;
	return strstr(resolved, "/devices/virtual/") != nullptr;
}

//------------------------------------------------------------------------------
// Whether `dev`, opened from `devNode`, is a Steam virtual pad standing in for
// a physical one Steam is not hiding (pad_demote_steam_virtual). Decided per
// attach, not per slot: see AttachPad.
bool IsDemotedPad(const std::string& devNode, const EvdevDevice& dev)
{
	return pad_demote_steam_virtual(IsVirtualInputNode(devNode), dev.vendorId(),
	                                dev.productId(), s_steamIgnore.c_str(),
	                                s_steamExcept.c_str());
}

// The filters every gamepad passes before it gets a slot, on first attach AND
// on replug (see ScanPads). True = do not attach; the reason is logged.
bool PadFilteredOut(const std::string& devNode, const EvdevDevice& dev)
{
	if (pad_ignore_match(s_ignoreList.c_str(), dev.vendorId(), dev.productId(),
	                     dev.name().c_str())) {
		LOG_INFO("evdev: ignoring '%s' [%04x:%04x] on %s (aae.ini [input] joystick_ignore)",
		         dev.name().c_str(), dev.vendorId(), dev.productId(), devNode.c_str());
		return true;
	}

	// Steam virtualizes some physical pads (Deck controls 28de:1205, Xbox
	// pads via xpad, ...) and tells games to hide the originals through
	// SDL's env vars. We read evdev, not SDL, so honour them here or the
	// same person would show up as two players. Physical nodes only - see
	// IsVirtualInputNode.
	if (!IsVirtualInputNode(devNode) &&
	    pad_env_ignore_match(s_steamIgnore.c_str(), s_steamExcept.c_str(),
	                         dev.vendorId(), dev.productId())) {
		LOG_INFO("evdev: skipping '%s' [%04x:%04x] on %s (hidden by Steam via "
		         "SDL_GAMECONTROLLER_IGNORE_DEVICES[_EXCEPT])",
		         dev.name().c_str(), dev.vendorId(), dev.productId(), devNode.c_str());
		return true;
	}
	return false;
}

// A physical gamepad (full or basic pad layout, not a Steam virtual copy) holds
// a slot right now.
bool PhysicalGamepadConnected()
{
	for (int i = 0; i < s_numPads; i++)
		if (s_pads[i].connected && !s_pads[i].demoted && s_pads[i].isGamepad &&
		    RankOfLayout(s_pads[i].layout) <= 1)
			return true;
	return false;
}

// Remember a Steam virtual pad's node as left out, and say so once.
void RememberLeftOut(const std::string& devNode, const std::string& name)
{
	if (std::find(s_suppressed.begin(), s_suppressed.end(), devNode) != s_suppressed.end())
		return;
	s_suppressed.push_back(devNode);
	LOG_INFO("evdev: '%s' on %s is Steam's virtual copy of a pad that is connected "
	         "directly: left out (it repeats the same input a moment later). It is "
	         "used again if no physical gamepad is connected",
	         name.c_str(), devNode.c_str());
}

// The identity a pad's slot is kept under. A by-id path when the device has
// one. Otherwise NOT the event number (the kernel reuses those, so a pad that
// reconnected could land in another pad's slot and a saved Player assignment
// on another device) but pad_stable_identity. Two identical pads with no
// unique id get "_2", "_3" in the order they connect.
std::string PadIdentity(int devIndex, const EvdevDevice& dev)
{
	if (!dev.weakIdentity()) return dev.identity();

	char base[128];
	pad_stable_identity(dev.vendorId(), dev.productId(), dev.uniq().c_str(),
	                    dev.name().c_str(), base, sizeof(base));
	std::string id = base;
	for (int n = 2; n <= MAX_JOYSTICKS; n++) {
		bool taken = false;
		for (int i = 0; i < s_numPads; i++)
			if (s_pads[i].identity == id && s_pads[i].connected &&
			    s_pads[i].devIndex != devIndex) { taken = true; break; }
		if (!taken) break;
		id = std::string(base) + "_" + std::to_string(n);
	}
	return id;
}

// Log text for one axis: the kernel's own range and filtering, read once at attach.
// "NAME=abs0[-32768..32767 fuzz=255 flat=4095 res=0]". Diagnostics only: nothing
// here is used to normalise or filter an axis.
void AppendAxisDiag(std::string& out, const EvdevDevice& dev, const char* name, int code)
{
	char buf[160];
	input_absinfo info {};
	if (dev.GetAbsInfo(code, &info))
		snprintf(buf, sizeof(buf), " %s=abs%d[%d..%d fuzz=%d flat=%d res=%d]", name, code,
		         info.minimum, info.maximum, info.fuzz, info.flat, info.resolution);
	else
		snprintf(buf, sizeof(buf), " %s=abs%d[unreadable]", name, code);
	out += buf;
}

// The bus the device sits on, as a word (a Bluetooth pad reports far less often
// than a wired one, so the log needs to say which this is).
std::string BusWord(uint16_t bus)
{
	switch (bus) {
	case BUS_USB:       return "usb";
	case BUS_BLUETOOTH: return "bluetooth";
	case BUS_VIRTUAL:   return "virtual";
	default: {
		char buf[16];
		snprintf(buf, sizeof(buf), "0x%04x", (unsigned)bus);
		return buf;
	}
	}
}

// One line per attached pad: the bus and every axis the slot uses (the four stick
// axes and the two triggers for a gamepad; the stick axes and every extra axis for
// a raw device).
void LogAxisDiag(int slot, const EvdevDevice& dev, const PadSlot& p)
{
	std::string line = "bus=" + BusWord(dev.busType());
	static const char* const kStickNames[PADDB_STICK_COUNT] = { "LX", "LY", "RX", "RY" };
	for (int s = 0; s < PADDB_STICK_COUNT; s++) {
		const PadSrc& src = p.layout.stick[s];
		if (src.kind == PADSRC_AXIS && src.code < PADDB_NUM_ABS)
			AppendAxisDiag(line, dev, kStickNames[s], src.code);
		else
			line += std::string(" ") + kStickNames[s] + "=-";
	}
	if (p.isGamepad) {
		const PadSrc& lt = p.layout.btn[PAD_BTN_LT];
		const PadSrc& rt = p.layout.btn[PAD_BTN_RT];
		if (lt.kind == PADSRC_AXIS && lt.code < PADDB_NUM_ABS) AppendAxisDiag(line, dev, "LT", lt.code);
		if (rt.kind == PADSRC_AXIS && rt.code < PADDB_NUM_ABS) AppendAxisDiag(line, dev, "RT", rt.code);
	} else {
		for (int e = 0; e < p.numExtra; e++)
			AppendAxisDiag(line, dev, ExtraAxisName(p.extraCode[e]), p.extraCode[e]);
	}
	LOG_INFO("evdev: gamepad %d axes: %s", slot, line.c_str());
}

//------------------------------------------------------------------------------
// The kernel's input core filters absolute-axis events by the axis's `fuzz`
// before any program sees them (small changes dropped, medium ones passed on
// only partly); an Xbox pad reports fuzz=255 on its sticks over Bluetooth. AAE
// applies its own dead zone and shaping, so on a gamepad (or an analog stick)
// it sets fuzz to 0 at attach with EVIOCSABS and puts the kernel's value back
// when the pad is closed. EVIOCSABS changes the DEVICE for every program until
// it goes away, which is why every path that closes a pad calls RestoreFuzz
// first. Hats and arcade encoders are never touched. Attach, detach, shutdown
// and setting changes only - nothing here runs per frame.
//------------------------------------------------------------------------------

// The axes the slot may clear: the same set LogAxisDiag lists (stick axes and, for
// a gamepad, the triggers; for a raw device the extra axes), plus, for a raw
// device, every other non-hat absolute axis it exposes. Each code once (one code
// can feed several controls).
void CollectFuzzAxes(PadSlot& p, const PadDbCaps& caps)
{
	p.fuzzAxes.clear();
	auto add = [&p](int code, const char* name) {
		if (code < 0 || code >= PADDB_NUM_ABS) return;
		if (code >= PADDB_ABS_HAT0X && code <= PADDB_ABS_HAT3Y) return;
		for (const PadSlot::FuzzAxis& f : p.fuzzAxes)
			if (f.code == code) return;
		PadSlot::FuzzAxis f;
		f.code = code;
		snprintf(f.name, sizeof(f.name), "%s", name);
		p.fuzzAxes.push_back(f);
	};
	static const char* const kStickNames[PADDB_STICK_COUNT] = { "LX", "LY", "RX", "RY" };
	for (int s = 0; s < PADDB_STICK_COUNT; s++) {
		const PadSrc& src = p.layout.stick[s];
		if (src.kind == PADSRC_AXIS) add(src.code, kStickNames[s]);
	}
	if (p.isGamepad) {
		const PadSrc& lt = p.layout.btn[PAD_BTN_LT];
		const PadSrc& rt = p.layout.btn[PAD_BTN_RT];
		if (lt.kind == PADSRC_AXIS) add(lt.code, "LT");
		if (rt.kind == PADSRC_AXIS) add(rt.code, "RT");
	} else {
		for (int e = 0; e < p.numExtra; e++)
			add(p.extraCode[e], ExtraAxisName(p.extraCode[e]));
		for (int code = 0; code <= ABS_MISC; code++) {
			if (!caps.hasAbs[code]) continue;
			char nm[12];
			snprintf(nm, sizeof(nm), "abs%d", code);
			add(code, nm);
		}
	}
}

// Whether AAE may touch this device's fuzz: never an arcade encoder. A gamepad
// is eligible unless the class table says Arcade; a raw device only when the
// table classes it AnalogStick.
bool FuzzEligible(const PadSlot& p)
{
	JoyClass cls;
	const bool inTable = joy_class_from_table(p.vendorId, p.productId, &cls);
	if (p.isGamepad) return !(inTable && cls == JoyClass::Arcade);
	return inTable && cls == JoyClass::AnalogStick;
}

// Put the kernel's fuzz back on every axis AAE changed. Safe on a device that is
// already gone (the ioctl fails; ignored). Must run BEFORE the device is closed.
void RestoreFuzz(PadSlot& p, int slot)
{
	if (!p.fuzzCleared) return;
	p.fuzzCleared = false;
	if (p.devIndex < 0 || p.devIndex >= (int)s_devices.size()) {
		for (PadSlot::FuzzAxis& f : p.fuzzAxes) f.changed = false;
		return;
	}
	const EvdevDevice& dev = s_devices[p.devIndex];
	std::string line;
	for (PadSlot::FuzzAxis& f : p.fuzzAxes) {
		if (!f.changed) continue;
		f.changed = false;
		input_absinfo info {};
		if (!dev.IsOpen() || !dev.GetAbsInfo(f.code, &info)) continue;
		info.fuzz = f.original;
		if (dev.SetAbsInfo(f.code, info)) {
			char buf[40];
			snprintf(buf, sizeof(buf), " %s %d", f.name, f.original);
			line += buf;
		}
	}
	if (!line.empty())
		LOG_INFO("evdev: gamepad %d fuzz restored:%s", slot, line.c_str());
}

// Set fuzz to 0 on every eligible axis with a non-zero fuzz, remembering the
// originals, and log one line. A no-op when already cleared or not eligible.
void ClearFuzz(PadSlot& p, int slot)
{
	if (p.fuzzCleared || p.fuzzAxes.empty()) return;
	if (p.devIndex < 0 || p.devIndex >= (int)s_devices.size()) return;
	const EvdevDevice& dev = s_devices[p.devIndex];
	if (!dev.IsOpen()) return;

	if (!dev.Writable()) {
		LOG_INFO("evdev: gamepad %d fuzz left as is (device not writable)", slot);
		return;
	}

	std::string line;
	int ok = 0, refused = 0, errnoSeen = 0;
	for (PadSlot::FuzzAxis& f : p.fuzzAxes) {
		input_absinfo info {};
		if (!dev.GetAbsInfo(f.code, &info)) continue;
		char buf[48];
		if (info.fuzz == 0) {
			snprintf(buf, sizeof(buf), " %s 0", f.name);
			line += buf;
			continue;
		}
		const int original = info.fuzz;
		info.fuzz = 0;
		if (dev.SetAbsInfo(f.code, info)) {
			f.original = original;
			f.changed = true;
			ok++;
			snprintf(buf, sizeof(buf), " %s %d->0", f.name, original);
		} else {
			if (!errnoSeen) errnoSeen = errno;
			refused++;
			snprintf(buf, sizeof(buf), " %s %d->refused", f.name, original);
		}
		line += buf;
	}
	if (refused > 0 && ok == 0) {
		LOG_INFO("evdev: gamepad %d fuzz left as is (kernel refused: %s)",
		         slot, strerror(errnoSeen));
		return;
	}
	p.fuzzCleared = true;
	LOG_INFO("evdev: gamepad %d fuzz cleared:%s", slot, line.c_str());
}

// Attach-time entry: decide eligibility and clear unless the setting says keep.
void SetupFuzz(PadSlot& p, int slot, const PadDbCaps& caps)
{
	p.fuzzCleared = false;
	p.fuzzAxes.clear();
	if (!FuzzEligible(p)) return;
	CollectFuzzAxes(p, caps);
	if (!s_fuzzClear) {
		LOG_INFO("evdev: gamepad %d fuzz left as is (linux_axis_fuzz=keep)", slot);
		return;
	}
	ClearFuzz(p, slot);
}

// Every path that closes a pad's device goes through this.
void CloseSlotDevice(int slot)
{
	PadSlot& p = s_pads[slot];
	if (p.devIndex < 0 || p.devIndex >= (int)s_devices.size()) return;
	RestoreFuzz(p, slot);
	s_devices[p.devIndex].Close();
}

void AttachPad(int devIndex, const EvdevDevice& dev, const PadDbCaps& caps,
               const PadLayout& layout, bool demoted)
{
	const std::string identity = PadIdentity(devIndex, dev);

	int slot = -1;
	for (int i = 0; i < s_numPads; i++)
		if (s_pads[i].identity == identity) { slot = i; break; }

	if (slot < 0) {
		if (s_numPads >= MAX_JOYSTICKS) {
			LOG_WARN("evdev: more than %d gamepads; '%s' ignored",
			         MAX_JOYSTICKS, dev.name().c_str());
			return;
		}

		// Append - unless this is a physical gamepad arriving after a demoted
		// Steam virtual pad already took a slot. Then it goes in ahead of the
		// demoted pads, which move down one: otherwise a second pad plugged in
		// on SteamOS Desktop became Player 3, behind the first pad's virtual
		// twin. Physical pads never move.
		bool slotDemoted[MAX_JOYSTICKS];
		for (int i = 0; i < s_numPads; i++) slotDemoted[i] = s_pads[i].demoted;
		slot = pad_hotplug_slot(slotDemoted, s_numPads, RankOfLayout(layout), demoted);
		for (int i = s_numPads; i > slot; i--) {
			s_pads[i] = std::move(s_pads[i - 1]);
			LOG_INFO("evdev: gamepad %d -> %d: %s (Steam virtual pad, moved behind "
			         "the newly connected '%s')",
			         i - 1, i, s_pads[i].name.c_str(), dev.name().c_str());
		}
		// joy[] follows on the next poll (PublishPad rewrites every connected
		// slot); clear the moved range now so no stale state shows meanwhile.
		for (int i = slot; i <= s_numPads; i++) ResetJoyEntry(i);
		s_numPads++;

		s_pads[slot] = PadSlot();
		s_pads[slot].identity = identity;
		s_pads[slot].name     = dev.name();
		s_pads[slot].demoted  = demoted;
	}

	PadSlot& p = s_pads[slot];
	p.devIndex  = devIndex;
	p.connected = true;
	p.name      = dev.name();
	p.legacyNode = EvdevSanitizeIdentity(dev.devNode());
	p.vendorId   = dev.vendorId();
	p.productId  = dev.productId();
	// Refreshed on every attach: Steam starting or stopping its hiding between
	// two connections changes whether its virtual pad is a copy.
	p.demoted   = demoted;
	// The layout already carries the per-driver quirks (Sony's X/Y swap, a right
	// stick on Z/RZ, triggers on BRAKE/GAS): see pad_db_automap and the SDL
	// database. isGamepad follows it - a raw joystick is not one.
	p.layout    = layout;
	p.isGamepad = layout.gamepad;
	p.buttons   = 0;
	for (bool& k : p.keyDown) k = false;
	for (PadSlot::Axis& a : p.abs) a = PadSlot::Axis();

	bool used[PADDB_NUM_ABS];
	UsedAbsCodes(layout, used);

	// A non-gamepad device (flight stick, arcade encoder) keeps canonical stick 0
	// and stick 1 as the layout gives them, and every other absolute axis it has
	// (never a hat) becomes an extra unsigned 1-axis stick, up to the table size.
	p.numExtra = 0;
	std::string leftOut;
	if (!layout.gamepad) {
		for (const int code : kExtraAxisCodes) {
			if (code >= PADDB_NUM_ABS || !caps.hasAbs[code] || used[code]) continue;
			if (p.numExtra >= MAX_JOYSTICK_STICKS - 2) {
				leftOut += std::string(leftOut.empty() ? "" : ",") + ExtraAxisName(code);
				continue;
			}
			p.extraCode[p.numExtra++] = code;
		}
		for (int e = 0; e < p.numExtra; e++) used[p.extraCode[e]] = true;
	}

	for (int a = 0; a < PADDB_NUM_ABS; a++)
		if (used[a]) ReadAxisRange(dev, a, p.abs[a]);

	// An extra axis whose range cannot be read is not exposed.
	for (int e = 0; e < p.numExtra; ) {
		if (p.abs[p.extraCode[e]].present) { e++; continue; }
		for (int k = e; k + 1 < p.numExtra; k++) p.extraCode[k] = p.extraCode[k + 1];
		p.numExtra--;
	}
	if (!leftOut.empty())
		LOG_WARN("evdev: device %d '%s': more axes than MAX_JOYSTICK_STICKS allows; left out: %s",
		         slot, p.name.c_str(), leftOut.c_str());

	uint8_t guid[16];
	char guidStr[33];
	pad_db_make_guid(caps.bus, caps.vendor, caps.product, caps.version, caps.name, guid);
	pad_db_guid_to_string(guid, guidStr);

	std::string axisNames = "LX,LY,RX,RY";
	for (int e = 0; e < p.numExtra; e++) { axisNames += ","; axisNames += ExtraAxisName(p.extraCode[e]); }

	LOG_INFO("evdev: gamepad %d connected: %s [%04x:%04x] guid=%s (rank %d, rumble %s) "
	         "type=%s axes=%s map=[%s] %s",
	         slot, p.name.c_str(), dev.vendorId(), dev.productId(), guidStr,
	         RankOfLayout(layout), dev.SupportsRumble() ? "yes" : "no",
	         layout.gamepad ? "gamepad" : "arcade", axisNames.c_str(),
	         layout.source, DescribeLayout(layout).c_str());
	LogAxisDiag(slot, dev, p);   // before SetupFuzz: shows the kernel's own values

	SetupFuzz(p, slot, caps);

	// Describe the pad (is_gamepad, ids, sticks, buttons) NOW, not on the next poll:
	// input_settings_init() resolves every connected device before the first poll
	// and classes it from this description. A slot moved up by an insertion above was
	// reset to an empty entry, so every connected slot from here on is described.
	// SetupDescriptor rewrites the same values every publish, so repeating is safe.
	for (int i = slot; i < s_numPads; i++)
		if (s_pads[i].connected) SetupDescriptor(i);

	if (s_hotplugCallback) s_hotplugCallback(slot, true, nullptr);
}

void DetachPad(int slot)
{
	if (slot < 0 || slot >= s_numPads) return;
	LOG_INFO("evdev: gamepad %d disconnected: %s", slot, s_pads[slot].name.c_str());
	s_pads[slot].devIndex  = -1;
	s_pads[slot].connected = false;
	s_pads[slot].buttons   = 0;
	if (s_hotplugCallback) s_hotplugCallback(slot, false, "Controller disconnected");
}

//------------------------------------------------------------------------------
void ScanPads()
{
	const std::vector<EvdevNode> nodes = EvdevEnumerateNodes();

	// Newly found gamepad-class devices this scan, attached together at the end.
	struct Candidate {
		EvdevDevice dev;
		int rank  = 3;
		int evnum = 0;
		bool demoted = false;   // Steam virtual pad while Steam is not hiding
		                        // the physical one - see pad_demote_steam_virtual
		PadDbCaps caps;         // resolved once here; AttachPad reuses them
		PadLayout layout;
	};
	std::vector<Candidate> found;

	// Forget nodes that have gone, so a replugged pad is probed again.
	auto forgetGone = [&nodes](std::vector<std::string>& list) {
		list.erase(
			std::remove_if(list.begin(), list.end(),
				[&nodes](const std::string& p) {
					return std::none_of(nodes.begin(), nodes.end(),
						[&p](const EvdevNode& n) { return n.devNode == p; });
				}),
			list.end());
	};
	forgetGone(s_examined);
	forgetGone(s_replugRejected);
	forgetGone(s_suppressed);

	// Steam copies that were left out are looked at again once no physical
	// gamepad is connected: then such a pad is the only controller there is
	// (Steam Deck controls on the desktop after an external pad is switched
	// off). Forgetting the node here lets this scan probe and attach it.
	if (!s_suppressed.empty() && !PhysicalGamepadConnected()) {
		for (const std::string& n : s_suppressed)
			s_examined.erase(std::remove(s_examined.begin(), s_examined.end(), n),
			                 s_examined.end());
		s_suppressed.clear();
	}

	for (const EvdevNode& node : nodes) {
		int existing = -1;
		for (size_t i = 0; i < s_devices.size(); i++)
			if (s_devices[i].devNode() == node.devNode) { existing = (int)i; break; }

		if (existing >= 0) {
			if (s_devices[existing].IsOpen()) continue;
			if (std::find(s_replugRejected.begin(), s_replugRejected.end(), node.devNode)
			    != s_replugRejected.end())
				continue;
			if (std::find(s_suppressed.begin(), s_suppressed.end(), node.devNode)
			    != s_suppressed.end())
				continue;
			// Replugged: re-open in place so the pad keeps its joy[] slot.
			//
			// The node is known, but the DEVICE on it may not be: the kernel
			// hands the lowest free event number to whatever is plugged in next,
			// so a keyboard's pad-class node or an ignored stick can arrive on
			// the node a pad just left. It gets the same checks as a first
			// attach. A refusal closes the node and is remembered until the node
			// disappears, so it is logged once, not every rescan.
			EvdevDevice& d = s_devices[existing];
			if (!d.Open(node.devNode, node.identity)) continue;   // retried next scan
			if (d.kind() != EvdevKind::Gamepad || PadFilteredOut(node.devNode, d)) {
				d.Close();
				s_replugRejected.push_back(node.devNode);
				continue;
			}
			PadDbCaps caps;
			PadLayout layout;
			bool gamepad = false;
			ResolveLayout(d, &caps, &layout, &gamepad);
			const bool demoted = IsDemotedPad(node.devNode, d);
			if (pad_leave_out_steam_copy(demoted, PhysicalGamepadConnected())) {
				RememberLeftOut(node.devNode, d.name());
				d.Close();
				continue;
			}
			AttachPad(existing, d, caps, layout, demoted);
			continue;
		}

		// The same trap evdev_input.cpp's ScanDevices documents: every
		// keyboard, mouse and system button on the machine is NOT a gamepad,
		// and re-probing all of them every two seconds - opening, five
		// EVIOCGBIT ioctls, a log line, closing - happens on the thread that
		// is trying to render.
		if (std::find(s_examined.begin(), s_examined.end(), node.devNode) != s_examined.end())
			continue;

		EvdevDevice dev;
		if (!dev.Open(node.devNode, node.identity)) {
			// Not readable YET is not "examined": a pad plugged in a moment ago
			// may still be waiting for udev to grant access (EvdevNodeDenied),
			// and remembering it here lost the pad until it was replugged. A
			// failed open is one cheap syscall, so retrying each scan is fine.
			if (!EvdevNodeDenied(node.devNode)) s_examined.push_back(node.devNode);
			continue;
		}
		s_examined.push_back(node.devNode);
		if (dev.kind() != EvdevKind::Gamepad) continue;

		// Once per device: s_examined above keeps this node from being probed
		// again until it vanishes and comes back.
		if (PadFilteredOut(node.devNode, dev)) continue;
		const bool isVirtual = IsVirtualInputNode(node.devNode);

		// Do not attach yet: slots are handed out in rank order below, not in
		// the order this loop happens to meet the nodes.
		Candidate c;
		bool gamepadLayout = false;
		ResolveLayout(dev, &c.caps, &c.layout, &gamepadLayout);
		c.rank  = RankOfLayout(c.layout);
		c.evnum = EventNumber(node.devNode);
		c.demoted = pad_demote_steam_virtual(isVirtual, dev.vendorId(), dev.productId(),
		                                     s_steamIgnore.c_str(), s_steamExcept.c_str());
		c.dev   = std::move(dev);
		found.push_back(std::move(c));
	}

	// Event numbers are assigned in probe order, and a gaming keyboard's or
	// mouse's extra pad-class nodes probe before a pad plugged in later - so
	// event order alone put the real pad at JOY 4. Full pads first, then the
	// event number as the tie-break (which is also the old behaviour for a
	// machine with only identical pads). std::stable_sort keeps equal keys in
	// enumeration order. Only NEW devices are ranked: a pad hotplugged later
	// appends and physical pads' slots never move - except that a physical
	// gamepad goes in ahead of demoted Steam virtual pads (see AttachPad).
	std::stable_sort(found.begin(), found.end(),
		[](const Candidate& a, const Candidate& b) {
			return pad_slot_before(a.rank, a.demoted, a.evnum,
			                       b.rank, b.demoted, b.evnum);
		});

	// Steam's virtual copies get no slot while a physical gamepad is there:
	// one connected already, or one among the pads found in this scan.
	bool physical = PhysicalGamepadConnected();
	for (const Candidate& c : found)
		if (!c.demoted && c.layout.gamepad && c.rank <= 1) physical = true;

	for (Candidate& c : found) {
		if (pad_leave_out_steam_copy(c.demoted, physical)) {
			RememberLeftOut(c.dev.devNode(), c.dev.name());
			continue;                       // closed when `found` goes away
		}
		if (c.demoted)
			LOG_INFO("evdev: '%s' [%04x:%04x] is a Steam virtual pad, Steam is not hiding "
			         "the physical pads and none is connected: used as the controller",
			         c.dev.name().c_str(), c.dev.vendorId(), c.dev.productId());
		s_devices.push_back(std::move(c.dev));
		const int idx = (int)s_devices.size() - 1;
		AttachPad(idx, s_devices[idx], c.caps, c.layout, c.demoted);
	}

	// A copy that was attached while it was the only controller, and whose
	// physical pad has now arrived (a pad switched on after AAE started): drop
	// it. Quietly - no hotplug callback, nobody unplugged anything.
	if (PhysicalGamepadConnected()) {
		for (int slot = 0; slot < s_numPads; slot++) {
			PadSlot& p = s_pads[slot];
			if (!p.connected || !p.demoted) continue;
			if (p.devIndex >= 0) {
				RememberLeftOut(s_devices[p.devIndex].devNode(), p.name);
				CloseSlotDevice(slot);   // puts the kernel's fuzz back first
			}
			p.devIndex  = -1;
			p.connected = false;
			p.buttons   = 0;
			ResetJoyEntry(slot);
		}
	}
}

//------------------------------------------------------------------------------
void HandlePadEvent(PadSlot& p, const input_event& ev)
{
	// Raw state only: which control a key or axis feeds is the layout's business,
	// and one abs code can feed several controls (lefttrigger:+a2, righttrigger:-a2),
	// so controls are derived from these values in PublishPad rather than decided
	// per event code here.
	if (ev.type == EV_KEY) {
		if (ev.value == 2) return;                 // auto-repeat, not a change
		if (ev.code < PADDB_NUM_KEYS) p.keyDown[ev.code] = (ev.value != 0);
		return;
	}

	if (ev.type == EV_ABS && ev.code < PADDB_NUM_ABS)
		p.abs[ev.code].raw = ev.value;
}

//------------------------------------------------------------------------------
// Publish one pad into joy[].
//------------------------------------------------------------------------------
void PublishPad(int slot)
{
	PadSlot& p = s_pads[slot];
	JOYSTICK_INFO& j = joy[slot];

	SetupDescriptor(slot);

	// Digital controls from the layout. The d-pad slots are ordinary buttons
	// here whichever source feeds them (keys, a hat, half axes). LT/RT are not
	// AAE_JOYBTN bits; they are written separately below.
	static const uint16_t kBtnBits[14] = {
		AAE_JOYBTN_A, AAE_JOYBTN_B, AAE_JOYBTN_X, AAE_JOYBTN_Y,
		AAE_JOYBTN_LEFT_SHOULDER, AAE_JOYBTN_RIGHT_SHOULDER,
		AAE_JOYBTN_BACK, AAE_JOYBTN_START,
		AAE_JOYBTN_LEFT_THUMB, AAE_JOYBTN_RIGHT_THUMB,
		AAE_JOYBTN_DPAD_UP, AAE_JOYBTN_DPAD_DOWN,
		AAE_JOYBTN_DPAD_LEFT, AAE_JOYBTN_DPAD_RIGHT
	};
	uint16_t held = 0;
	for (int i = 0; i < 14; i++)
		if (SrcPressed(p, p.layout.btn[i])) held |= kBtnBits[i];
	p.buttons = held;

	// Normalised only: the shared pass (joy_shape_apply, end of poll_joystick)
	// applies the dead zone, saturation and digital thresholds.
	//
	// Y is NOT negated here, and that is the opposite of what Joystick.cpp
	// does - deliberately, because the two sources disagree at the source:
	//
	//   XInput  reports the stick pushed UP as POSITIVE, so Joystick.cpp
	//           negates to reach AAE's screen-space convention of
	//           "negative = up" (joystick.h).
	//   evdev   already reports UP as NEGATIVE - the kernel gamepad spec puts
	//           left and up at the minimum end - which IS AAE's convention.
	//
	// Negating here as well double-inverts: pushing the stick up and pressing
	// D-pad up produced opposite signs, which is what caught it.
	j.stick[0].axis[0].raw = StickRaw(p, p.layout.stick[PADDB_STICK_LX]);
	j.stick[0].axis[1].raw = StickRaw(p, p.layout.stick[PADDB_STICK_LY]);
	j.stick[1].axis[0].raw = StickRaw(p, p.layout.stick[PADDB_STICK_RX]);
	j.stick[1].axis[1].raw = StickRaw(p, p.layout.stick[PADDB_STICK_RY]);

	// Extra axes of a non-gamepad device: legacy 0..255 position and the 64/192
	// digital rule stay as they were; raw is bipolar for analog bindings.
	if (!p.isGamepad) {
		for (int e = 0; e < p.numExtra; e++) {
			const PadSlot::Axis& a = p.abs[p.extraCode[e]];
			JOYSTICK_AXIS_INFO& ax = j.stick[2 + e].axis[0];
			int pos = 128;
			if (a.present && a.max > a.min)
				pos = ClampInt((int)(((long long)(a.raw - a.min) * 255) / (a.max - a.min)), 0, 255);
			ax.pos = pos;
			ax.d1  = (pos < 64)  ? 1 : 0;
			ax.d2  = (pos > 192) ? 1 : 0;
			ax.raw = NormalizeAxis(a, false);
		}
	}

	// D-pad: direction only; the pass overlays it on stick 0 (left wins over
	// right and up over down, as before).
	j.dpad_x = (p.buttons & AAE_JOYBTN_DPAD_LEFT) ? -1 : ((p.buttons & AAE_JOYBTN_DPAD_RIGHT) ? 1 : 0);
	j.dpad_y = (p.buttons & AAE_JOYBTN_DPAD_UP)   ? -1 : ((p.buttons & AAE_JOYBTN_DPAD_DOWN)  ? 1 : 0);

	// Analog triggers for the pass (it ORs its latch into buttons 14/15).
	if (j.num_triggers == 2) {
		j.trigger[0] = TriggerRaw(p, p.layout.btn[PAD_BTN_LT]);
		j.trigger[1] = TriggerRaw(p, p.layout.btn[PAD_BTN_RT]);
	}

	const uint16_t b = p.buttons;
	j.button[0].b  = (b & AAE_JOYBTN_A) ? 1 : 0;
	j.button[1].b  = (b & AAE_JOYBTN_B) ? 1 : 0;
	j.button[2].b  = (b & AAE_JOYBTN_X) ? 1 : 0;
	j.button[3].b  = (b & AAE_JOYBTN_Y) ? 1 : 0;
	j.button[4].b  = (b & AAE_JOYBTN_LEFT_SHOULDER)  ? 1 : 0;
	j.button[5].b  = (b & AAE_JOYBTN_RIGHT_SHOULDER) ? 1 : 0;
	j.button[6].b  = (b & AAE_JOYBTN_BACK)  ? 1 : 0;
	j.button[7].b  = (b & AAE_JOYBTN_START) ? 1 : 0;
	j.button[8].b  = (b & AAE_JOYBTN_LEFT_THUMB)  ? 1 : 0;
	j.button[9].b  = (b & AAE_JOYBTN_RIGHT_THUMB) ? 1 : 0;
	j.button[10].b = (b & AAE_JOYBTN_DPAD_UP)    ? 1 : 0;
	j.button[11].b = (b & AAE_JOYBTN_DPAD_DOWN)  ? 1 : 0;
	j.button[12].b = (b & AAE_JOYBTN_DPAD_LEFT)  ? 1 : 0;
	j.button[13].b = (b & AAE_JOYBTN_DPAD_RIGHT) ? 1 : 0;
	// Written on EVERY poll: the digital source's state, or 0 for an analog
	// trigger. The pass ORs the analog trigger's latch in afterwards.
	const PadSrc& lt = p.layout.btn[PAD_BTN_LT];
	const PadSrc& rt = p.layout.btn[PAD_BTN_RT];
	j.button[14].b = (lt.kind != PADSRC_AXIS && SrcPressed(p, lt)) ? 1 : 0;
	j.button[15].b = (rt.kind != PADSRC_AXIS && SrcPressed(p, rt)) ? 1 : 0;
}

// num_joysticks is an upper BOUND on slot numbers, not a head count: os_input.cpp
// rejects any slot >= num_joysticks. Slots are stable and can have gaps, so a
// count of connected pads cut off the highest slot whenever a lower one was
// unplugged. Same value Joystick.cpp's XInput path returns (highest + 1).
int HighestConnectedSlot()
{
	int highest = -1;
	for (int i = 0; i < s_numPads; i++)
		if (s_pads[i].connected) highest = i;
	return highest;
}

} // namespace

//==============================================================================
// Public API
//==============================================================================
void joystick_set_ignore_list(const char* list)
{
	s_ignoreList = list ? list : "";
}

void joystick_set_steam_hide_env(const char* ignoreDevices, const char* ignoreDevicesExcept)
{
	s_steamIgnore = ignoreDevices ? ignoreDevices : "";
	s_steamExcept = ignoreDevicesExcept ? ignoreDevicesExcept : "";
	if (!s_steamIgnore.empty() || !s_steamExcept.empty())
		LOG_INFO("evdev: Steam device hiding active: SDL_GAMECONTROLLER_IGNORE_DEVICES='%s' "
		         "SDL_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT='%s'",
		         s_steamIgnore.c_str(), s_steamExcept.c_str());
}

void joystick_set_axis_fuzz_clear(int clear)
{
	const bool want = (clear != 0);
	if (want == s_fuzzClear) return;
	s_fuzzClear = want;
	LOG_INFO("evdev: aae.ini [input] linux_axis_fuzz=%s", want ? "clear" : "keep");

	// Pads already attached: keep = put back what AAE changed; clear = clear the
	// eligible ones not cleared yet. Not per frame - only when the setting changes.
	for (int i = 0; i < s_numPads; i++) {
		PadSlot& p = s_pads[i];
		if (p.devIndex < 0 || !p.connected) continue;
		if (want) ClearFuzz(p, i);
		else      RestoreFuzz(p, i);
	}
}

void joystick_set_mapping_sources(const char* envConfig, const char* userDbText)
{
	s_envLines.clear();
	s_userLines.clear();
	pad_db_load_text(envConfig, &s_envLines);
	pad_db_load_text(userDbText, &s_userLines);

	// The pointer vectors are rebuilt only after both line vectors have settled:
	// a std::string's buffer moves when its vector grows.
	s_envPtrs.clear();
	s_userPtrs.clear();
	for (const std::string& l : s_envLines)  s_envPtrs.push_back(l.c_str());
	for (const std::string& l : s_userLines) s_userPtrs.push_back(l.c_str());

	if (!s_envLines.empty() || !s_userLines.empty())
		LOG_INFO("evdev: gamepad mappings loaded: %d from SDL_GAMECONTROLLERCONFIG, %d from "
		         "gamecontrollerdb.txt", (int)s_envLines.size(), (int)s_userLines.size());
}

int install_joystick()
{
	if (_joystick_installed) return 0;

	for (int i = 0; i < MAX_JOYSTICKS; i++) ResetJoyEntry(i);
	s_numPads = 0;
	num_joysticks = 0;

	ScanPads();

	int connected = 0;
	for (int i = 0; i < s_numPads; i++) if (s_pads[i].connected) connected++;
	num_joysticks = HighestConnectedSlot() + 1;

	_joystick_installed = 1;
	LOG_INFO("evdev joystick: installed, %d pad(s) connected", connected);

	// Succeeds with zero pads on purpose, matching the Windows behaviour the
	// header documents - a pad plugged in later is picked up by the rescan.
	return 0;
}

void remove_joystick()
{
	if (!_joystick_installed) return;

	for (int i = 0; i < s_numPads; i++) {
		if (s_pads[i].devIndex >= 0)
			s_devices[s_pads[i].devIndex].StopRumble();
		RestoreFuzz(s_pads[i], i);   // before s_devices.clear() closes the fds
	}

	s_devices.clear();
	s_numPads = 0;
	num_joysticks = 0;
	for (int i = 0; i < MAX_JOYSTICKS; i++) ResetJoyEntry(i);
	_joystick_installed = 0;
	LOG_INFO("evdev joystick: removed");
}

//------------------------------------------------------------------------------
// Input timing, written to the log about every ten seconds for each pad that
// sent anything. It answers "where is the lag?" with numbers:
//
//   oldest when read   how long a report had waited in the kernel before this
//                      poll took it. Read once a frame, so up to ~17 ms is
//                      normal; more means AAE is late reading.
//   most in one frame  a pad reports every few ms while a control moves, so a
//                      frame normally brings 1 to 4 reports. A frame that
//                      brings many, after a silence, is the link (Bluetooth)
//                      holding reports back and delivering them in a burst:
//                      lag from before the data reaches this program.
//   poll time          the whole of poll_joystick for every pad.
//------------------------------------------------------------------------------
namespace {

constexpr int kStatPolls = 600;          // ~10 s at 60 polls a second
constexpr double kActiveGapMs = 250.0;   // a longer silence than this is not "in use"
int    s_statPollCount = 0;
double s_statMaxPollMs = 0.0;

// The clock evdev stamps events with unless told otherwise.
double RealtimeMs()
{
	timespec ts {};
	clock_gettime(CLOCK_REALTIME, &ts);
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1.0e6;
}

double s_statMaxScanMs = 0.0;            // slowest device rescan (ScanPads)

void LogPadTiming()
{
	bool any = false;
	for (int slot = 0; slot < s_numPads; slot++) {
		PadSlot& p = s_pads[slot];
		if (p.statReports > 0) {
			any = true;
			LOG_INFO("evdev timing: pad %d '%s': %d reports in ~10 s, oldest %.0f ms when read, "
			         "most in one frame %d (after %.0f ms with none), longest gap between "
			         "reports in use %.0f ms",
			         slot, p.name.c_str(), p.statReports, p.statMaxAgeMs,
			         p.statMaxBatch, p.statBatchGapMs, p.statMaxGapMs);
		}
		p.statMaxGapMs = 0.0;
		p.statReports = 0;
		p.statMaxAgeMs = 0.0;
		p.statMaxBatch = 0;
		p.statBatchGapMs = 0.0;
	}
	// Nothing while no pad is being used: an idle frontend would otherwise
	// add a line every ten seconds for ever.
	if (any)
		LOG_INFO("evdev timing: reading every pad took at most %.2f ms a frame; "
		         "slowest device rescan %.2f ms",
		         s_statMaxPollMs, s_statMaxScanMs);
	s_statMaxPollMs = 0.0;
	s_statMaxScanMs = 0.0;
}

} // namespace

int poll_joystick()
{
	if (!_joystick_installed) return -1;

	std::vector<input_event> events;
	const double pollStartMs = RealtimeMs();

	for (int slot = 0; slot < s_numPads; slot++) {
		PadSlot& p = s_pads[slot];
		if (p.devIndex < 0) continue;

		if (!s_devices[p.devIndex].ReadEvents(events)) {
			CloseSlotDevice(slot);   // unplug: the restore ioctl just fails, ignored
			DetachPad(slot);
			ResetJoyEntry(slot);
			continue;
		}

		int    reports = 0;
		double firstMs = 0.0;
		double prevMs = p.statLastReportMs;   // kernel time of the report before this poll's
		for (const input_event& ev : events) {
			if (ev.type == EV_SYN) {
				if (ev.code == SYN_REPORT) {
					const double t = (double)ev.input_event_sec * 1000.0 +
					                 (double)ev.input_event_usec / 1000.0;
					if (reports == 0) firstMs = t;
					// Gap to the previous report, only while the pad was in use: a longer
					// silence is a stick left alone, not a slow link.
					if (prevMs > 0.0) {
						const double gap = t - prevMs;
						if (gap < kActiveGapMs && gap > p.statMaxGapMs) p.statMaxGapMs = gap;
					}
					prevMs = t;
					reports++;
					const double age = pollStartMs - t;
					if (age > p.statMaxAgeMs) p.statMaxAgeMs = age;
				}
				continue;
			}
			HandlePadEvent(p, ev);
		}
		if (reports > 0) {
			p.statReports += reports;
			if (reports > p.statMaxBatch) {
				p.statMaxBatch   = reports;
				p.statBatchGapMs = (p.statLastReportMs > 0.0) ? firstMs - p.statLastReportMs : 0.0;
			}
			const input_event& last = events.back();
			p.statLastReportMs = (double)last.input_event_sec * 1000.0 +
			                     (double)last.input_event_usec / 1000.0;
		}
		PublishPad(slot);
	}

	const double pollMs = RealtimeMs() - pollStartMs;
	if (pollMs > s_statMaxPollMs) s_statMaxPollMs = pollMs;
	if (++s_statPollCount >= kStatPolls) {
		s_statPollCount = 0;
		LogPadTiming();
	}

	if (--s_rescanCountdown <= 0 || s_deviceChangePending) {
		s_rescanCountdown = RESCAN_FRAMES;
		s_deviceChangePending = false;
		const double scanStartMs = RealtimeMs();
		ScanPads();
		const double scanMs = RealtimeMs() - scanStartMs;
		if (scanMs > s_statMaxScanMs) s_statMaxScanMs = scanMs;
	}

	num_joysticks = HighestConnectedSlot() + 1;

	// The backend only normalised raw values above; one shared pass shapes them (dead
	// zone, saturation, digital thresholds, D-pad overlay, trigger buttons).
	joy_shape_apply(joy, num_joysticks, joystick_get_shape_settings());

	return 0;
}

//------------------------------------------------------------------------------
// Rumble
//------------------------------------------------------------------------------
bool joystick_set_rumble(int player, float left_motor_speed, float right_motor_speed)
{
	if (player < 0 || player >= s_numPads) return false;
	if (s_pads[player].devIndex < 0) return false;
	return s_devices[s_pads[player].devIndex].SetRumble(left_motor_speed, right_motor_speed);
}

void joystick_stop_rumble(int player)
{
	if (player < 0 || player >= s_numPads) return;
	if (s_pads[player].devIndex < 0) return;
	s_devices[s_pads[player].devIndex].StopRumble();
}

bool joystick_has_rumble(int player)
{
	if (player < 0 || player >= s_numPads) return false;
	if (s_pads[player].devIndex < 0) return false;
	return s_devices[s_pads[player].devIndex].SupportsRumble();
}

void set_joystick_hotplug_callback(JoystickHotplugCallback callback)
{
	s_hotplugCallback = callback;
}

//------------------------------------------------------------------------------
// Combos -- same contract as Joystick.cpp: system chords are global, scanned
// across every connected pad; the player parameter is legacy and ignored.
// Non-gamepad devices (isGamepad == false) are never scanned, matching the
// Windows rule that raw sticks cannot fire menu/exit/pause; their counters
// are zeroed each scan, which also covers a pad that disconnects mid-hold.
//------------------------------------------------------------------------------
// Devices left out of the chord scan (bit n = joy[n]); see joystick.h.
static uint32_t s_comboExclude = 0;

void joystick_set_combo_exclude(uint32_t joyIndexMask)
{
	s_comboExclude = joyIndexMask;
}

bool joystick_check_combo(int /*player*/, uint16_t buttonMask)
{
	const int idx = GetComboIndex(buttonMask);

	bool triggered = false;
	for (int p = 0; p < s_numPads; ++p) {
		// An excluded pad reads as "not held", which also zeroes its counter.
		const bool excluded = (p < 32) && (s_comboExclude & (1u << p)) != 0;
		const bool held = !excluded && s_pads[p].connected && s_pads[p].isGamepad &&
			(s_pads[p].buttons & buttonMask) == buttonMask;
		if (pad_map_combo_step(held, &s_pads[p].comboHoldFrames[idx]))
			triggered = true;
	}
	return triggered;
}

//------------------------------------------------------------------------------
// Queries
//------------------------------------------------------------------------------
bool joystick_using_xinput() { return false; }

const char* joystick_driver_name() { return "evdev"; }

void joystick_device_change() { s_deviceChangePending = true; }

int joystick_device_count() { return s_numPads; }

const char* joystick_get_display_name(int index)
{
	if (index < 0 || index >= s_numPads) return "NONE";
	return s_pads[index].name.c_str();
}

int joystick_is_connected(int index)
{
	if (index < 0 || index >= s_numPads) return 0;
	return s_pads[index].connected ? 1 : 0;
}

// Identity strings are prefixed by driver, matching the "XINPUT:n" / "DI:{...}"
// convention joystick.h documents, so a config written on one backend is not
// silently matched against a device on another.
const char* joystick_get_id(int index)
{
	static std::string s_id;
	if (index < 0 || index >= s_numPads) return "";
	s_id = "EVDEV:" + s_pads[index].identity;
	return s_id.c_str();
}

// The settings identity is the same as the player-assignment id on Linux.
const char* joystick_get_settings_id(int index)
{
	return joystick_get_id(index);
}

int joystick_find_by_id(const char* id)
{
	if (!id || !id[0]) return -1;
	if (strncmp(id, "EVDEV:", 6) != 0) return -1;
	const char* want = id + 6;
	for (int i = 0; i < s_numPads; i++)
		if (s_pads[i].identity == want) return i;

	// An id saved by an older build for a pad with no by-id entry is its event
	// number ("_dev_input_event29"). Slots are no longer kept under that, so
	// take the pad that is on that node now, if it holds a slot (a Steam copy
	// beside a physical pad does not). When nothing is there the caller treats
	// such an id as AUTO (resolve_joy in os_input.cpp): the number may simply
	// belong to another device since the reboot.
	if (pad_legacy_event_identity(want, nullptr)) {
		for (int i = 0; i < s_numPads; i++)
			if (s_pads[i].connected && s_pads[i].legacyNode == want) return i;
	}
	return -1;
}

bool joystick_any_connected() { return num_joysticks > 0; }
