//==========================================================================
// AAE - Another Arcade Emulator
// Copyright (C) 2026 Tim Cottrill - GNU GPL v3 or later.
//==========================================================================
//==============================================================================
// evdev_device.cpp -- one /dev/input/event* node: open, classify, read, rumble.
//==============================================================================
#include "evdev_device.h"
#include "pad_map.h"
#include "sys_log.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

//------------------------------------------------------------------------------
// Bit-array helpers. EVIOCGBIT fills an array of unsigned long; the kernel
// headers supply no accessor, so every evdev client writes these two.
//------------------------------------------------------------------------------
namespace {

constexpr size_t kBitsPerLong = 8 * sizeof(unsigned long);
constexpr size_t BitsToLongs(size_t n) { return (n + kBitsPerLong - 1) / kBitsPerLong; }

inline bool TestBit(const unsigned long* arr, size_t bit)
{
	return (arr[bit / kBitsPerLong] >> (bit % kBitsPerLong)) & 1ul;
}

// Count how many of KEY_A..KEY_Z the device reports. A real keyboard has all
// 26; a media-key node or a mouse's macro collection has none or a handful.
int CountLetterKeys(const unsigned long* keyBits)
{
	static const int kLetters[] = {
		KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I,
		KEY_J, KEY_K, KEY_L, KEY_M, KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R,
		KEY_S, KEY_T, KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z
	};
	int n = 0;
	for (int k : kLetters)
		if (TestBit(keyBits, k)) n++;
	return n;
}

// SYN_DROPPED is logged for this many occurrences per device, then goes quiet.
// An overflow is unusual enough to be worth a line and, on a device that keeps
// overflowing, a flood - so the first few say it happened and the rest are
// silent.
constexpr int kMaxDropLogs = 3;

} // namespace

const char* EvdevKindName(EvdevKind kind)
{
	switch (kind) {
	case EvdevKind::Keyboard: return "keyboard";
	case EvdevKind::Mouse:    return "mouse";
	case EvdevKind::Gamepad:  return "gamepad";
	default:                  return "unknown";
	}
}

//------------------------------------------------------------------------------
EvdevDevice& EvdevDevice::operator=(EvdevDevice&& other) noexcept
{
	if (this != &other) {
		Close();
		m_fd           = other.m_fd;
		m_kind         = other.m_kind;
		m_name         = std::move(other.m_name);
		m_devNode      = std::move(other.m_devNode);
		m_identity     = std::move(other.m_identity);
		m_uniq         = std::move(other.m_uniq);
		m_vendorId     = other.m_vendorId;
		m_productId    = other.m_productId;
		m_busType      = other.m_busType;
		m_version      = other.m_version;
		m_weakIdentity = other.m_weakIdentity;
		m_seenInput    = other.m_seenInput;
		m_writable     = other.m_writable;
		m_hasRumble    = other.m_hasRumble;
		// Forgetting a field here is silent and expensive: m_hasLeds was
		// missed when LEDs were added, so the push_back(std::move(...)) in
		// ScanDevices stripped the flag from every device entering the table.
		// Classify() logged leds=1 on the temporary, SupportsLeds() was false
		// on the stored copy, and the LED service found zero targets on a
		// machine with two LED keyboards. Only real hardware could show it -
		// the WSL harness has no devices, so the move path never carried one.
		m_hasLeds      = other.m_hasLeds;
		m_ffEffectId   = other.m_ffEffectId;
		m_keyDown      = other.m_keyDown;
		m_dropping     = other.m_dropping;
		m_synDropCount = other.m_synDropCount;
		other.m_fd     = -1;
		other.m_ffEffectId = -1;
	}
	return *this;
}

//------------------------------------------------------------------------------
bool EvdevDevice::Open(const std::string& devNode, const std::string& identity)
{
	Close();

	// O_RDWR first: force feedback needs write access. Read-only is a valid
	// fallback for everything except rumble, so a device that only opens
	// read-only is still usable - it just cannot vibrate, and SupportsRumble
	// reports that rather than failing silently at the first EVIOCSFF.
	m_fd = open(devNode.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
	m_writable = (m_fd >= 0);
	if (m_fd < 0)
		m_fd = open(devNode.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);

	if (m_fd < 0) {
		// A backend that finds nothing because of permissions looks exactly
		// like a backend on a machine with no hardware. Say which it is, and
		// say the fix - this is the single most common first-run failure on a
		// desktop distro, and it is not discoverable from "no input works".
		if (errno == EACCES || errno == EPERM) {
			// Once per node, not once per rescan. ScanDevices retries every
			// ~2 seconds for hotplug, and an unguarded message here wrote 43
			// identical lines per device in a 45-second run - burying the
			// summary that actually tells you what to do.
			static std::vector<std::string> s_complained;
			if (std::find(s_complained.begin(), s_complained.end(), devNode)
			    == s_complained.end()) {
				s_complained.push_back(devNode);
				LOG_ERROR("evdev: permission denied opening %s - add your user to "
				          "the 'input' group (sudo usermod -aG input $USER), then "
				          "log out and back in", devNode.c_str());
			}
		} else if (errno != ENOENT) {
			LOG_WARN("evdev: open(%s) failed: %s", devNode.c_str(), strerror(errno));
		}
		return false;
	}

	m_devNode = devNode;

	char nameBuf[256] = {0};
	if (ioctl(m_fd, EVIOCGNAME(sizeof(nameBuf) - 1), nameBuf) < 0 || !nameBuf[0])
		snprintf(nameBuf, sizeof(nameBuf), "Unnamed device (%s)", devNode.c_str());
	m_name = nameBuf;

	// Unique id: a Bluetooth device's address, or a serial number. Many
	// devices have none (the ioctl fails or returns an empty string).
	char uniqBuf[128] = {0};
	if (ioctl(m_fd, EVIOCGUNIQ(sizeof(uniqBuf) - 1), uniqBuf) < 0) uniqBuf[0] = 0;
	m_uniq = uniqBuf;

	// USB vendor/product. Zeroed on failure so a device that will not answer
	// EVIOCGID simply matches no family table rather than matching by luck.
	struct input_id id {};
	if (ioctl(m_fd, EVIOCGID, &id) == 0) {
		m_vendorId  = id.vendor;
		m_productId = id.product;
		m_busType   = id.bustype;
		m_version   = id.version;
	} else {
		m_vendorId = m_productId = m_busType = m_version = 0;
	}

	if (!identity.empty()) {
		m_identity     = EvdevSanitizeIdentity(identity);
		m_weakIdentity = false;
	} else {
		// No by-id entry. The event number is assigned in probe order and can
		// change across reboots, so an assignment persisted against it may not
		// come back to the same device. Worth saying out loud - a player whose
		// controls move after a reboot needs to know why.
		m_identity     = EvdevSanitizeIdentity(devNode);
		m_weakIdentity = true;
	}

	Classify();
	return true;
}

//------------------------------------------------------------------------------
void EvdevDevice::Close()
{
	if (m_fd >= 0) {
		StopRumble();
		close(m_fd);
		m_fd = -1;
	}
	m_kind      = EvdevKind::Unknown;
	m_writable  = false;
	m_hasRumble = false;
	m_hasLeds   = false;
	m_ffEffectId = -1;

	// Both describe the stream from THIS open of the node. A re-opened device
	// is a fresh stream: a stale "down" bit would mean a phantom release at the
	// first drop, and a stale m_dropping would swallow the new stream's first
	// packet. m_synDropCount is deliberately kept - see the header.
	m_keyDown.fill(0);
	m_dropping  = false;
}

//------------------------------------------------------------------------------
// Classify by CAPABILITY BITS, never by name.
//
// Names are not usable for this and the failure is not theoretical:
//   * A single USB keyboard commonly exposes two or three event nodes with
//     identical names - one with the actual keys, one with only volume and
//     brightness keys. Picking by name gets whichever enumerated first.
//   * Gaming mice expose a keyboard node for their macro keys, named after
//     the mouse. Name-matching "mouse" registers it as a mouse; it has no
//     REL_X and so never moves anything.
//   * BTN_LEFT (0x110) lives in the KEY_* number space, so "reports EV_KEY"
//     does not mean "keyboard" either.
//
// Order matters. Gamepad is tested first because pads report EV_KEY bits in
// the BTN_ range; mouse before keyboard because a mouse with macro keys should
// still be a mouse if it has REL_X/REL_Y itself.
//------------------------------------------------------------------------------
void EvdevDevice::Classify()
{
	unsigned long evBits [BitsToLongs(EV_MAX  + 1)] = {0};
	unsigned long keyBits[BitsToLongs(KEY_MAX + 1)] = {0};
	unsigned long relBits[BitsToLongs(REL_MAX + 1)] = {0};
	unsigned long absBits[BitsToLongs(ABS_MAX + 1)] = {0};
	unsigned long ffBits [BitsToLongs(FF_MAX  + 1)] = {0};
	unsigned long ledBits[BitsToLongs(LED_MAX + 1)] = {0};

	ioctl(m_fd, EVIOCGBIT(0,      sizeof(evBits)),  evBits);
	const bool hasEvKey = TestBit(evBits, EV_KEY);
	const bool hasEvRel = TestBit(evBits, EV_REL);
	const bool hasEvAbs = TestBit(evBits, EV_ABS);
	const bool hasEvFF  = TestBit(evBits, EV_FF);
	const bool hasEvLed = TestBit(evBits, EV_LED);

	if (hasEvKey) ioctl(m_fd, EVIOCGBIT(EV_KEY, sizeof(keyBits)), keyBits);
	if (hasEvRel) ioctl(m_fd, EVIOCGBIT(EV_REL, sizeof(relBits)), relBits);
	if (hasEvAbs) ioctl(m_fd, EVIOCGBIT(EV_ABS, sizeof(absBits)), absBits);
	if (hasEvFF)  ioctl(m_fd, EVIOCGBIT(EV_FF,  sizeof(ffBits)),  ffBits);
	if (hasEvLed) ioctl(m_fd, EVIOCGBIT(EV_LED, sizeof(ledBits)), ledBits);

	m_hasRumble = hasEvFF && TestBit(ffBits, FF_RUMBLE);

	// Test the three indicators AAE actually drives rather than the EV_LED type
	// bit alone: EV_LED also covers things like LED_MUTE and LED_KANA, so a
	// device can report EV_LED and have nothing we can light.
	m_hasLeds = hasEvLed && (TestBit(ledBits, LED_NUML)  ||
	                         TestBit(ledBits, LED_CAPSL) ||
	                         TestBit(ledBits, LED_SCROLLL));

	const bool padAxes = hasEvAbs &&
		TestBit(absBits, ABS_X) && TestBit(absBits, ABS_Y);

	const bool mouseAxes    = hasEvRel &&
		TestBit(relBits, REL_X) && TestBit(relBits, REL_Y);

	const int letters = hasEvKey ? CountLetterKeys(keyBits) : 0;

	// The decision itself lives in pad_classify_node (pad_map.cpp) so it is
	// unit-tested against real device fixtures. A keyboard, a mouse or anything
	// with BTN_LEFT is never a pad: gaming keyboards and mice expose extra nodes
	// carrying ABS_X/ABS_Y or stray BTN_* bits, which would take JOY 1.
	PadNodeCaps pc;
	pc.hasEvKey   = hasEvKey;
	pc.btnGamepad = hasEvKey && TestBit(keyBits, BTN_GAMEPAD);    // == BTN_SOUTH / BTN_A
	pc.btnJoystick = hasEvKey && TestBit(keyBits, BTN_JOYSTICK);  // == BTN_TRIGGER
	pc.btnLeft    = hasEvKey && TestBit(keyBits, BTN_LEFT);
	pc.relX = hasEvRel && TestBit(relBits, REL_X);
	pc.relY = hasEvRel && TestBit(relBits, REL_Y);
	pc.absX = hasEvAbs && TestBit(absBits, ABS_X);
	pc.absY = hasEvAbs && TestBit(absBits, ABS_Y);
	pc.letters = letters;

	const char* padVeto = nullptr;
	switch (pad_classify_node(pc, &padVeto)) {
	case PADNODE_GAMEPAD:  m_kind = EvdevKind::Gamepad;  break;
	case PADNODE_MOUSE:    m_kind = EvdevKind::Mouse;    break;
	case PADNODE_KEYBOARD: m_kind = EvdevKind::Keyboard; break;
	default:               m_kind = EvdevKind::Unknown;  break;
	}

	LOG_INFO("evdev: %s '%s' -> %s (letters=%d rel=%d abs=%d ff_rumble=%d "
	         "leds=%d writable=%d identity=%s%s)",
	         m_devNode.c_str(), m_name.c_str(), EvdevKindName(m_kind),
	         letters, mouseAxes ? 1 : 0, padAxes ? 1 : 0, m_hasRumble ? 1 : 0,
	         m_hasLeds ? 1 : 0, m_writable ? 1 : 0, m_identity.c_str(),
	         m_weakIdentity ? " WEAK" : "");

	if (padVeto)
		LOG_INFO("evdev: '%s' looks like a pad but is not one (%s) - not a gamepad",
		         m_name.c_str(), padVeto);

	if (m_weakIdentity && m_kind != EvdevKind::Unknown) {
		LOG_WARN("evdev: '%s' has no /dev/input/by-id/ entry, so its identity is "
		         "its event number - a saved player assignment may not survive a "
		         "reboot", m_name.c_str());
	}
	if (m_hasRumble && !m_writable) {
		LOG_WARN("evdev: '%s' supports rumble but opened read-only, so it cannot "
		         "be driven - check write permission on %s",
		         m_name.c_str(), m_devNode.c_str());
	}
	if (m_hasLeds && !m_writable) {
		LOG_WARN("evdev: '%s' has keyboard LEDs but opened read-only, so game "
		         "lamps cannot be driven - add your user to the 'input' group, "
		         "or set a udev rule for %s", m_name.c_str(), m_devNode.c_str());
	}
}

//------------------------------------------------------------------------------
// Reading, and surviving a kernel buffer overflow.
//
// Each client of an event node has a fixed-size queue in the kernel. If we fall
// far enough behind that it fills, the kernel throws the queue away, queues a
// single EV_SYN/SYN_DROPPED in its place, and carries on. What follows is the
// REST of whatever packet was being built when it overflowed, up to the next
// SYN_REPORT - events that are only meaningful as part of the packet we no
// longer have. Everything that changed while the queue was full is gone for
// good: in particular a key or button RELEASED during the overflow is never
// reported, and without this the game holds it down forever (a stuck fire
// button, a coin switch that never lets go).
//
// This is the documented recovery from the kernel's evdev docs / libevdev:
//   1. Throw away SYN_DROPPED and everything up to AND including the next
//      SYN_REPORT. That packet cannot be applied - half of it is missing.
//   2. Ask the device what is true NOW (EVIOCGKEY, EVIOCGABS) and tell the
//      caller about the difference, as ordinary events.
//
// Step 2 is done by emitting the same EV_KEY / EV_ABS events the device would
// have produced, rather than by adding a state API for the callers to poll:
// evdev_input.cpp and evdev_joystick.cpp already apply a batch of events and
// know nothing else, and they stay that way.
//------------------------------------------------------------------------------
bool EvdevDevice::ReadEvents(std::vector<input_event>& out)
{
	out.clear();
	if (m_fd < 0) return false;

	input_event batch[64];
	for (;;) {
		const ssize_t n = read(m_fd, batch, sizeof(batch));
		if (n > 0) {
			const size_t count = (size_t)n / sizeof(input_event);
			// One event at a time, not a bulk insert: a drop can start or end
			// anywhere inside this chunk, and can span chunks.
			for (size_t i = 0; i < count; i++)
				AcceptEvent(batch[i], out);
			if ((size_t)n < sizeof(batch)) break;   // drained
			continue;
		}
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			break;                                   // nothing pending
		if (n < 0 && errno == EINTR)
			continue;
		// ENODEV is what an unplug looks like. Anything else here is also
		// terminal for this fd, so the caller drops it either way.
		return false;
	}
	return true;
}

//------------------------------------------------------------------------------
// The per-event filter behind ReadEvents: passes ordinary events through
// (remembering which keys they leave down) and swallows a SYN_DROPPED packet.
//------------------------------------------------------------------------------
void EvdevDevice::AcceptEvent(const input_event& ev, std::vector<input_event>& out)
{
	// Discarded and never passed on. A second SYN_DROPPED while already
	// discarding (another overflow before we got to the end of the first
	// packet) simply extends the same discard; the one resync at the end covers
	// both.
	if (ev.type == EV_SYN && ev.code == SYN_DROPPED) {
		m_dropping = true;
		return;
	}

	if (m_dropping) {
		// Inside the damaged packet. Everything is swallowed, including its
		// closing SYN_REPORT - that is the packet boundary, and it is what lets
		// the repair below go in as a clean packet of its own. Key events in
		// here are deliberately NOT tracked: they are an unreliable fragment,
		// and the resync sets m_keyDown from the hardware instead.
		if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
			m_dropping = false;
			ResyncAfterDrop(ev, out);
		}
		return;
	}

	// What the caller has now been told is down. Value 2 is auto-repeat: the
	// key is still down, and setting an already-set bit is harmless.
	if (ev.type == EV_KEY && ev.code <= KEY_MAX) {
		const unsigned long mask = 1ul << (ev.code % kBitsPerLong);
		if (ev.value) m_keyDown[ev.code / kBitsPerLong] |= mask;
		else          m_keyDown[ev.code / kBitsPerLong] &= ~mask;
	}
	out.push_back(ev);
}

//------------------------------------------------------------------------------
// Bring the caller's picture of the device up to date after a SYN_DROPPED, by
// appending the events that would have got it there.
//
//   * Keys and buttons: EVIOCGKEY against m_keyDown, DIFFERENCES ONLY. A key
//     that is down now and was down before the drop is untouched - emitting a
//     press for it would look like a fresh edge, and a held coin or start key
//     must not insert a second credit. A key that was down and is now up gets
//     the release that was lost; one that went down during the overflow gets
//     its press.
//   * Absolute axes: every axis the device has, at its current value. Absolute
//     values are idempotent, so re-sending an unchanged one is harmless, and
//     tracking each axis just to skip it would cost more than it saves.
//   * Relative axes: nothing. A delta lost is lost; there is no "current
//     value" to ask for, and replaying one would move the cursor or a spinner.
//
// The batch ends with a SYN_REPORT, standing in for the one AcceptEvent just
// swallowed, so what the caller sees is a complete packet.
//
// If EVIOCGKEY fails (the fd is not a real evdev node, or the device is
// vanishing under us) we cannot know what is held, so the safe answer is to
// release everything we told the caller was down. A phantom release costs a
// repeated press; a phantom hold costs a stuck game.
//------------------------------------------------------------------------------
void EvdevDevice::ResyncAfterDrop(const input_event& tail, std::vector<input_event>& out)
{
	// Stamped with the SYN_REPORT being replaced, so the batch looks like it
	// came from the device at that moment.
	auto emit = [&](uint16_t type, uint16_t code, int32_t value) {
		input_event e = tail;
		e.type  = type;
		e.code  = code;
		e.value = value;
		out.push_back(e);
	};

	int keys = 0;
	int axes = 0;
	int keyErrno = 0;

	unsigned long hw[kKeyWords] = {0};
	if (ioctl(m_fd, EVIOCGKEY(sizeof(hw)), hw) < 0) {
		keyErrno = errno;
		for (size_t w = 0; w < kKeyWords; w++)
			for (size_t b = 0; b < kBitsPerLong; b++)
				if ((m_keyDown[w] >> b) & 1ul) {
					emit(EV_KEY, (uint16_t)(w * kBitsPerLong + b), 0);
					keys++;
				}
		m_keyDown.fill(0);
	} else {
		for (size_t w = 0; w < kKeyWords; w++) {
			const unsigned long diff = hw[w] ^ m_keyDown[w];
			if (!diff) continue;
			for (size_t b = 0; b < kBitsPerLong; b++)
				if ((diff >> b) & 1ul) {
					emit(EV_KEY, (uint16_t)(w * kBitsPerLong + b), (int32_t)((hw[w] >> b) & 1ul));
					keys++;
				}
			m_keyDown[w] = hw[w];
		}

		unsigned long absBits[BitsToLongs(ABS_MAX + 1)] = {0};
		if (ioctl(m_fd, EVIOCGBIT(EV_ABS, sizeof(absBits)), absBits) >= 0) {
			for (int code = 0; code <= ABS_MAX; code++) {
				if (!TestBit(absBits, (size_t)code)) continue;

				// Multitouch is a per-slot protocol: EVIOCGABS gives only the
				// current slot's value, and a bare ABS_MT_* event outside its
				// slot sequence would be applied to the wrong contact. A
				// proper resync needs EVIOCGMTSLOTS per slot. AAE has no touch
				// consumer, and a gamepad's touchpad is a separate node, so
				// these are skipped rather than synthesised wrongly.
				if (code >= ABS_MT_SLOT && code <= ABS_MT_TOOL_Y) continue;

				input_absinfo info {};
				if (!GetAbsInfo(code, &info)) continue;
				emit(EV_ABS, (uint16_t)code, info.value);
				axes++;
			}
		}
	}

	emit(EV_SYN, SYN_REPORT, 0);

	// First few only; see kMaxDropLogs.
	if (++m_synDropCount > kMaxDropLogs) return;
	const char* quiet = (m_synDropCount == kMaxDropLogs)
		? " (further drops on this device are not logged)" : "";
	if (keyErrno)
		LOG_WARN("evdev: SYN_DROPPED on '%s' - cannot read device state (%s), "
		         "released %d held keys/buttons instead%s",
		         m_name.c_str(), strerror(keyErrno), keys, quiet);
	else
		LOG_WARN("evdev: SYN_DROPPED on '%s' - resynced %d keys/buttons, %d axes%s",
		         m_name.c_str(), keys, axes, quiet);
}

//------------------------------------------------------------------------------
bool EvdevDevice::GetAbsInfo(int axisCode, input_absinfo* out) const
{
	if (m_fd < 0 || !out) return false;
	return ioctl(m_fd, EVIOCGABS(axisCode), out) == 0;
}

bool EvdevDevice::SetAbsInfo(int axisCode, const input_absinfo& in) const
{
	if (m_fd < 0 || !m_writable) { errno = EACCES; return false; }
	return ioctl(m_fd, EVIOCSABS(axisCode), &in) == 0;
}

bool EvdevDevice::HasAbsAxis(int axisCode) const
{
	if (m_fd < 0 || axisCode < 0 || axisCode > ABS_MAX) return false;
	unsigned long absBits[BitsToLongs(ABS_MAX + 1)] = {0};
	if (ioctl(m_fd, EVIOCGBIT(EV_ABS, sizeof(absBits)), absBits) < 0) return false;
	return TestBit(absBits, (size_t)axisCode);
}

bool EvdevDevice::HasKeyCode(int keyCode) const
{
	if (m_fd < 0 || keyCode < 0 || keyCode > KEY_MAX) return false;
	unsigned long keyBits[BitsToLongs(KEY_MAX + 1)] = {0};
	if (ioctl(m_fd, EVIOCGBIT(EV_KEY, sizeof(keyBits)), keyBits) < 0) return false;
	return TestBit(keyBits, (size_t)keyCode);
}

//------------------------------------------------------------------------------
bool EvdevDevice::FillPadDbCaps(PadDbCaps* out) const
{
	*out = PadDbCaps();
	if (m_fd < 0) return false;

	out->bus     = m_busType;
	out->vendor  = m_vendorId;
	out->product = m_productId;
	out->version = m_version;
	snprintf(out->name, sizeof(out->name), "%s", m_name.c_str());

	unsigned long keyBits[BitsToLongs(KEY_MAX + 1)] = {0};
	unsigned long absBits[BitsToLongs(ABS_MAX + 1)] = {0};
	if (ioctl(m_fd, EVIOCGBIT(EV_KEY, sizeof(keyBits)), keyBits) >= 0)
		for (int k = 0; k <= KEY_MAX && k < PADDB_NUM_KEYS; k++)
			out->hasKey[k] = TestBit(keyBits, (size_t)k);
	if (ioctl(m_fd, EVIOCGBIT(EV_ABS, sizeof(absBits)), absBits) >= 0)
		for (int a = 0; a <= ABS_MAX && a < PADDB_NUM_ABS; a++)
			out->hasAbs[a] = TestBit(absBits, (size_t)a);

	for (int a = PADDB_ABS_HAT0X; a <= PADDB_ABS_HAT3Y; a++) {
		if (!out->hasAbs[a]) continue;
		input_absinfo info {};
		if (!GetAbsInfo(a, &info)) { out->hasAbs[a] = false; continue; }
		PadDbCaps::HatAbs& h = out->hat[a - PADDB_ABS_HAT0X];
		h.min = info.minimum;
		h.max = info.maximum;
		h.fuzz = info.fuzz;
		h.flat = info.flat;
		h.resolution = info.resolution;
	}
	return true;
}

//------------------------------------------------------------------------------
// Rumble.
//
// The evdev model is upload-then-play, not set-magnitude: an ff_effect is
// uploaded with EVIOCSFF and started by writing an EV_FF event naming its id.
// Re-uploading with the SAME id (rather than allocating a new one) replaces
// the effect in place; allocating a fresh id per call exhausts the device's
// effect slots - ff_effects_max is often 4 - after a few seconds of play.
//------------------------------------------------------------------------------
bool EvdevDevice::SetRumble(float strong, float weak)
{
	if (!SupportsRumble()) return false;

	strong = std::max(0.0f, std::min(1.0f, strong));
	weak   = std::max(0.0f, std::min(1.0f, weak));

	ff_effect effect {};
	effect.type = FF_RUMBLE;
	effect.id   = (int16_t)m_ffEffectId;    // -1 asks the driver to allocate
	effect.u.rumble.strong_magnitude = (uint16_t)(strong * 65535.0f);
	effect.u.rumble.weak_magnitude   = (uint16_t)(weak   * 65535.0f);
	effect.replay.length = 0;               // 0 = until explicitly stopped
	effect.replay.delay  = 0;

	if (ioctl(m_fd, EVIOCSFF, &effect) < 0) {
		LOG_WARN("evdev: EVIOCSFF on '%s' failed: %s", m_name.c_str(), strerror(errno));
		return false;
	}
	m_ffEffectId = effect.id;

	input_event play {};
	play.type  = EV_FF;
	play.code  = (uint16_t)m_ffEffectId;
	play.value = 1;
	if (write(m_fd, &play, sizeof(play)) != (ssize_t)sizeof(play)) {
		LOG_WARN("evdev: starting rumble on '%s' failed: %s",
		         m_name.c_str(), strerror(errno));
		return false;
	}
	return true;
}

void EvdevDevice::StopRumble()
{
	if (m_fd < 0 || m_ffEffectId < 0) return;

	input_event stop {};
	stop.type  = EV_FF;
	stop.code  = (uint16_t)m_ffEffectId;
	stop.value = 0;
	// The result is checked rather than cast to void: write() is declared
	// warn_unused_result, and a (void) cast does not silence that in GCC. A
	// failure here is worth a line in the log - it means a motor may still be
	// running - but it must not stop us releasing the effect slot below.
	if (write(m_fd, &stop, sizeof(stop)) != (ssize_t)sizeof(stop))
		LOG_WARN("evdev: stopping rumble on '%s' failed: %s",
		         m_name.c_str(), strerror(errno));

	// Release the slot as well - a process that exits without erasing leaves
	// the effect uploaded until the device is closed, and a device shared with
	// another running client then has one fewer slot.
	(void)ioctl(m_fd, EVIOCRMFF, m_ffEffectId);
	m_ffEffectId = -1;
}

//------------------------------------------------------------------------------
// AAE's LED mask (bit0 Num, bit1 Caps, bit2 Scroll) against the kernel's codes.
// Spelled out rather than relying on LED_NUML/CAPSL/SCROLLL happening to be
// 0, 1 and 2 - they are, but nothing guarantees it and the bug would be silent.
//------------------------------------------------------------------------------
namespace {
const struct { int bit; uint16_t code; } kLedMap[] = {
	{ 1 << 0, LED_NUML    },
	{ 1 << 1, LED_CAPSL   },
	{ 1 << 2, LED_SCROLLL },
};
} // namespace

//------------------------------------------------------------------------------
// Write all three indicators in one go.
//
// Every indicator is written on every call, including the ones that are off:
// it is the only way to turn one back OFF, and something else may have changed
// any of them since the last call - these devices are not grabbed, so libinput
// drives the same LEDs.
//
// Writes that do not change anything cost nothing observable. The kernel drops
// an EV_LED write whose value already matches the current state (see
// input_handle_event), so re-asserting an unchanged mask produces no event and
// wakes no other client.
//------------------------------------------------------------------------------
bool EvdevDevice::SetLeds(int mask)
{
	if (!SupportsLeds()) return false;

	input_event evs[std::size(kLedMap) + 1] {};
	size_t n = 0;
	for (const auto& m : kLedMap) {
		evs[n].type  = EV_LED;
		evs[n].code  = m.code;
		evs[n].value = (mask & m.bit) ? 1 : 0;
		n++;
	}
	evs[n].type  = EV_SYN;
	evs[n].code  = SYN_REPORT;
	evs[n].value = 0;
	n++;

	const ssize_t want = (ssize_t)(sizeof(input_event) * n);
	if (write(m_fd, evs, sizeof(input_event) * n) != want) {
		LOG_WARN("evdev: writing LEDs to '%s' failed: %s",
		         m_name.c_str(), strerror(errno));
		return false;
	}
	return true;
}

//------------------------------------------------------------------------------
// Current indicator state as an AAE mask. Used once per run, to snapshot what
// the desktop had set before AAE starts driving the LEDs, so quitting can put
// it back.
//------------------------------------------------------------------------------
int EvdevDevice::GetLeds() const
{
	if (m_fd < 0) return 0;

	unsigned long ledBits[BitsToLongs(LED_MAX + 1)] = {0};
	if (ioctl(m_fd, EVIOCGLED(sizeof(ledBits)), ledBits) < 0) return 0;

	int mask = 0;
	for (const auto& m : kLedMap)
		if (TestBit(ledBits, m.code)) mask |= m.bit;
	return mask;
}

//------------------------------------------------------------------------------
// Enumeration.
//------------------------------------------------------------------------------
std::string EvdevSanitizeIdentity(const std::string& path)
{
	std::string out = path;
	for (char& c : out) {
		const bool ok = (c >= '0' && c <= '9') ||
		                (c >= 'A' && c <= 'Z') ||
		                (c >= 'a' && c <= 'z');
		if (!ok) c = '_';
	}
	return out;
}

bool EvdevNodeDenied(const std::string& devNode)
{
	if (access(devNode.c_str(), R_OK) == 0) return false;
	return errno == EACCES || errno == EPERM;
}

std::vector<EvdevNode> EvdevEnumerateNodes()
{
	std::vector<EvdevNode> nodes;

	// Pass 1: /dev/input/by-id/, which is where stable identity comes from.
	// Entries are symlinks; only the ones pointing at an event node are of
	// any use here - the same device also appears as ...-mouse (a mousedev
	// node, a different and much weaker interface).
	//
	// The directory is created by udev. It is absent on a system without udev
	// running - including WSL, and including devices created through
	// /dev/uinput - so its absence is normal, not an error.
	if (DIR* d = opendir("/dev/input/by-id")) {
		while (dirent* e = readdir(d)) {
			if (e->d_name[0] == '.') continue;

			const std::string linkPath = std::string("/dev/input/by-id/") + e->d_name;
			char target[512] = {0};
			const ssize_t n = readlink(linkPath.c_str(), target, sizeof(target) - 1);
			if (n <= 0) continue;
			target[n] = 0;

			const char* base = strrchr(target, '/');
			base = base ? base + 1 : target;
			if (strncmp(base, "event", 5) != 0) continue;

			nodes.push_back({std::string("/dev/input/") + base, linkPath});
		}
		closedir(d);
	}

	// Pass 2: every event node, adding the ones by-id did not cover. On a
	// udev-less system this is the only pass that finds anything.
	if (DIR* d = opendir("/dev/input")) {
		while (dirent* e = readdir(d)) {
			if (strncmp(e->d_name, "event", 5) != 0) continue;

			const std::string devNode = std::string("/dev/input/") + e->d_name;
			const bool known = std::any_of(nodes.begin(), nodes.end(),
				[&](const EvdevNode& n) { return n.devNode == devNode; });
			if (!known)
				nodes.push_back({devNode, std::string()});
		}
		closedir(d);
	} else {
		// Logged on TRANSITION only. Both evdev_input.cpp and
		// evdev_joystick.cpp rescan for hotplug every ~2 seconds, so an
		// unconditional warning here writes two lines every two seconds for
		// the entire session - on the WSL dev box that is the whole log.
		static int s_lastErrno = 0;
		if (errno != s_lastErrno) {
			s_lastErrno = errno;
			if (errno == ENOENT)
				LOG_WARN("evdev: /dev/input does not exist - no input devices on "
				         "this system (expected under WSL, which has no input "
				         "subsystem)");
			else
				LOG_ERROR("evdev: opendir(/dev/input) failed: %s", strerror(errno));
		}
	}

	// Stable order within a boot: event2 before event10, not lexicographic.
	std::sort(nodes.begin(), nodes.end(), [](const EvdevNode& a, const EvdevNode& b) {
		const int na = atoi(a.devNode.c_str() + sizeof("/dev/input/event") - 1);
		const int nb = atoi(b.devNode.c_str() + sizeof("/dev/input/event") - 1);
		return na < nb;
	});

	return nodes;
}
