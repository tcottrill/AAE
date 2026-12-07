// -----------------------------------------------------------------------------
// winmain.cpp
//
// Main entry point and window management for the game engine.
// Includes full Win32 Unicode support, DPI awareness, Raw Input handling,
// OpenGL context creation, joystick initialization, INI and command-line
// parsing, and high-speed main loop management.
//
// Features:
// - UTF-8 compatible logging and message dialogs
// - Customizable window configuration via INI and command-line
// - Borderless fullscreen and aspect ratio-locked modes
// - Mouse cursor clipping and hiding support
// - DPI awareness with Windows 10/11 feature handling
// - Safe accessibility feature suppression (StickyKeys, etc.)
// - Modular game entry and exit flow: game_init(), game_run(), game_end()
// - Robust joystick support with fallback logging
// - Clean separation of platform-specific responsibilities
// - Multi-monitor support: starting_monitor / starting_monitor_id config keys and
//   -monitor N / -monitorid <id> cmdline flags (see monitor_select.h)
//
// Notes:
// - Uses CreateConfiguredWindow() and WindowSetup for centralized window creation
// - Requires utf8conv.h, sys_log.h, gl_basics.h, rawinput.h
// - Supports ALT+ENTER toggle to fullscreen
// - Supports resize and aspect enforcement via WM_SIZING/WM_SIZE
// - Saves valid client and window rects for FBO scaling and restoration
// - starting_monitor numbering: 1 = OS primary, 2.. = the other monitors sorted
//   left-to-right then top-to-bottom (NOT EnumDisplayMonitors order, which
//   changes when drivers re-enumerate, e.g. toggling G-Sync). Values <= 0 or
//   out of range fall back to primary.
// - starting_monitor_id (optional string) is the stable per-physical-monitor
//   device id printed in the aae_log.txt monitor list. When that monitor is
//   connected it wins over starting_monitor. -monitorid <id> overrides it on the
//   command line; -monitor N clears any id so an explicit number wins.
//
// -----------------------------------------------------------------------------

#include <windows.h>
#include <string>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include "iniFile.h"
#include "path_helper.h"
#include "sys_log.h"
#include "utf8conv.h"
// AAE uses the AAEKEY_* names; the classic KEY_* macros would collide here.
#define RAWINPUT_NO_LEGACY_KEY_NAMES
#include "rawinput.h"
#include "sys_gl.h"
#include "win32/win32_private.h"
#include "win32/win32_window.h"
#include "aae_emulator.h"
#include "process_result.h"
#include "resource.h"
#include "joystick.h"
#include "sys_timer.h"
#ifndef WIN7BUILD
#include "win10_win11_required_code.h"
#endif
#include "aae_mame_driver.h"  // for global 'done'
#include "windows_util.h"
#include "monitor_select.h"
#include "opengl_renderer.h"
#include "led_service_handler.h"

// Vulkan surface creation for the Win32 window backend (Phase 4a Plan 2).
// Uses the vendored headers; binds the two needed entry points from the
// runtime loader so nothing links vulkan-1.lib (spec sec. 6).
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR 1
#endif
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_win32.h>

// Forward declaration: Win32Window::Create() (below) registers the window
// class with this WndProc, same as wWinMain does; the definition itself
// comes later in this file.
LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);


// -----------------------------------------------------------------------------
// Globals
// -----------------------------------------------------------------------------
HWND g_hWnd = nullptr;

// GL/WGL call sites in this file guard on IsOpenGLInitialized(): renderer=vulkan
// sessions skip context creation (see wWinMain's GL-bring-up gate), and a
// Vulkan->GL fallback creates it later from init_gl(), not here.

// Initialize the audio mixer
const int audioSampleRate = 44100;
const int targetFPS = 60;

// -----------------------------------------------------------------------------
// Deferred fullscreen switch (startup only).
//
// A window that goes straight from hidden to full-screen-covering + topmost
// has never been composed by DWM as an ordinary window. Its first present is
// therefore also DWM's first decision about it - "fullscreen, wants the
// display" - taken at the exact moment another full-screen app may still hold
// scanout, from a process that does not own the foreground. On some drivers
// that hand-off simply never happens and we render invisibly behind the
// incumbent, foreground and z-order both correct and both irrelevant.
//
// So the window is shown NOT-quite-fullscreen first, which DWM has no choice
// but to compose, presents real frames for a couple of iterations, and only
// then switches to true fullscreen. See PreFullscreenBlackout for how that
// pre-state is made invisible to the user.
//
// The delay only has to outlast a present or two; anything longer is just
// visible pre-state. s_realWindowedRect preserves the genuine windowed
// geometry across the switch, because ToggleBorderlessFullscreen captures
// whatever rect it finds as the ALT+ENTER restore target - and the pre-state
// rect must never become that.
// -----------------------------------------------------------------------------
static bool s_pendingFullscreenToggle = false;
static int  s_fullscreenDelayFrames   = 0;
static RECT s_realWindowedRect        = {};
static bool s_haveRealWindowedRect    = false;

static const int kFullscreenDelayFrames = 2;

WindowSetup g_windowSetup;

// Accessors

WindowSetup& GetWindowSetup() {
	return g_windowSetup;
}

// The Win32-only counterpart to g_windowSetup (style/exStyle/disableNC/
// disableRoundedCorners). Kept as a separate singleton so sys_window.h can
// stay platform-neutral; see win32/win32_private.h.
Win32WindowState g_win32WindowState;

Win32WindowState& GetWin32WindowState() {
	return g_win32WindowState;
}

// -----------------------------------------------------------------------------
// Win32Window - the ISystemWindow implementation.
//
// Method bodies here are re-homed free functions that used to live in this
// file (see win32_window.h for why they stay in this translation unit rather
// than a separate win32_window.cpp): ClientWidth/ClientHeight replace the old
// GetClientWidth/GetClientHeight, and RestoreViewport replaces the old
// RestoreWindowViewport(), unchanged logic throughout.
// -----------------------------------------------------------------------------
int Win32Window::ClientWidth() const {
	return g_windowSetup.clientWidth;
}

int Win32Window::ClientHeight() const {
	return g_windowSetup.clientHeight;
}

float Win32Window::DpiScale() const {
	return g_windowSetup.dpiScale;
}

void Win32Window::RestoreViewport()
{
	// No-op under Vulkan: there is no GL context/viewport to restore, and
	// WM_SIZE fires long before a renderer-agnostic resize hook exists here.
	if (IsOpenGLInitialized())
		glViewport(0, 0, g_windowSetup.clientWidth, g_windowSetup.clientHeight);
}

// When starting in fullscreen, we still need a valid windowed-mode target
// (style/exstyle/rect) for restoring on ALT+ENTER.
static WindowSetup g_windowedFallbackSetup;
// Win32-only counterpart to g_windowedFallbackSetup, for the same reason
// g_win32WindowState pairs with g_windowSetup: the live window's style and
// this fallback's style are two independent values that must not alias the
// same singleton.
static Win32WindowState g_windowedFallbackWin32State;

// -----------------------------------------------------------------------------
// Monitor helpers
// -----------------------------------------------------------------------------

// -----------------------------------------------------------------------------
// Win32_GetNearestMonitorRect
// Returns the monitor rect for the monitor nearest to the given window.
// Used at runtime when toggling fullscreen so we stay on the same monitor.
// -----------------------------------------------------------------------------
static RECT Win32_GetNearestMonitorRect(HWND hwnd)
{
	if (!hwnd) return RECT{ 0,0,0,0 };
	return monsel::FromWindow(hwnd).monitorRect;
}

// -----------------------------------------------------------------------------
// Win32_GetPrimaryMonitorRect
// Returns the RECT of the OS primary monitor (MONITORINFOF_PRIMARY).
// -----------------------------------------------------------------------------
static RECT Win32_GetPrimaryMonitorRect()
{
	return monsel::Primary().monitorRect;
}

// -----------------------------------------------------------------------------
// Win32_GetStartingMonitorRect
// Resolves the monitor to start on from cfg.startingMonitorId (stable device
// id, wins when that monitor is connected) and cfg.startingMonitor (number:
// 1 = primary, 2.. = the others sorted left-to-right then top-to-bottom).
// Never fails: falls back to the primary monitor. Logs the choice and why.
// Enumeration ORDER is deliberately not used - it changes after driver
// re-enumeration (e.g. toggling G-Sync). See shared monitor_select module.
// -----------------------------------------------------------------------------
static RECT Win32_GetStartingMonitorRect(const WindowSetup& cfg)
{
	std::string reason;
	monsel::MonitorDesc m = monsel::Select(cfg.startingMonitor, cfg.startingMonitorId, &reason);
	LOG_INFO("Starting monitor %d selected: (%ld,%ld)-(%ld,%ld) name=\"%s\" id=%s (%s)",
		m.number,
		m.monitorRect.left, m.monitorRect.top, m.monitorRect.right, m.monitorRect.bottom,
		m.friendlyName.c_str(), m.deviceId.c_str(), reason.c_str());
	return m.monitorRect;
}

// -----------------------------------------------------------------------------
// Win32_GetWorkAreaForMonitorRect
// Given a monitor rect (from GetMonitorInfo.rcMonitor), returns the work area
// (monitor rect minus taskbar) for that monitor.
// Falls back to the monitor rect itself if the query fails.
// This is used by windowed-mode setup functions to avoid placing the window
// under the taskbar on the target monitor.
// -----------------------------------------------------------------------------
static RECT Win32_GetWorkAreaForMonitorRect(const RECT& monitorRect)
{
	// Find the monitor handle for the center point of the given rect
	POINT center = {
		monitorRect.left + (monitorRect.right  - monitorRect.left) / 2,
		monitorRect.top  + (monitorRect.bottom - monitorRect.top)  / 2
	};
	HMONITOR hMon = MonitorFromPoint(center, MONITOR_DEFAULTTONEAREST);
	MONITORINFO mi = { sizeof(mi) };
	if (hMon && GetMonitorInfo(hMon, &mi))
		return mi.rcWork;
	// Fallback: use the full monitor rect
	return monitorRect;
}

// -----------------------------------------------------------------------------
// Helper: Update Window Title with Mouse State
// -----------------------------------------------------------------------------
void UpdateWindowTitle()
{
	if (!g_hWnd) return;

	std::wstring title = L"AAE Emulator";

	// Only append the suffix if the feature is enabled
	if (g_windowSetup.cursorClipEnabled) {
		title += L" - Mouse Captured (F9 to release)";
	}

	SetWindowTextW(g_hWnd, title.c_str());
}

// -----------------------------------------------------------------------------
// Centralized Cursor State Logic
// Adapted from WindowCode.cpp + Framework integration
// -----------------------------------------------------------------------------
void UpdateCursorState()
{
	// 1. Update the window title to reflect the current mode
	UpdateWindowTitle();

	// 2. Manage input pausing based on focus and minimize state
	bool isActive = g_windowSetup.isFocused && !g_windowSetup.isMinimized;
	RawInput_SetPaused(!isActive);

	// 3. Check Global Override first
	// If the user passed -noclip or set ini[window] cursor_clip=0
	if (!g_windowSetup.cursorClipEnabled) {
		ClipCursor(nullptr);
		while (ShowCursor(TRUE) < 0);
		return;
	}

	// 4. Determine Desired State
	// We capture if: We have Focus AND we are not Minimized.
	bool shouldCapture = isActive;

	// 5. Brute Force Visibility
	// Windows uses a counter for ShowCursor. Loop until we hit the state we want.
	if (shouldCapture) {
		while (ShowCursor(FALSE) >= 0); // Hide
	}
	else {
		while (ShowCursor(TRUE) < 0);   // Show
	}

	// 6. Handle Clipping (The "Trap")
	if (shouldCapture && g_hWnd) {
		RECT rect;
		GetClientRect(g_hWnd, &rect);

		// Convert Client (0,0) to Screen Coordinates for ClipCursor
		POINT tl = { rect.left, rect.top };
		POINT br = { rect.right, rect.bottom };
		ClientToScreen(g_hWnd, &tl);
		ClientToScreen(g_hWnd, &br);

		RECT clipRect = { tl.x, tl.y, br.x, br.y };
		ClipCursor(&clipRect);
	}
	else {
		ClipCursor(nullptr);
	}
}

// -----------------------------------------------------------------------------
// Win32Window - cursor control.
//
// EnableCursorClip/ForceCursorClipUpdate/SetMousePos/GetMousePos are the same
// bodies as the old framework.h free functions of the same name (SetMousePos/
// GetMousePos adapted from an HWND parameter to the interface's g_hWnd/out-
// param signatures). ClipAndHideCursor/UnclipAndShowCursor were already
// explicitly deprecated aliases for EnableCursorClip(true/false) with zero
// callers anywhere in the tree - deleted rather than ported, since
// ISystemWindow has no equivalent slot for them.
// -----------------------------------------------------------------------------

void Win32Window::EnableCursorClip(bool enable)
{
	g_windowSetup.cursorClipEnabled = enable;
	UpdateCursorState();
}

void Win32Window::ForceCursorClipUpdate()
{
	UpdateCursorState();
}

// No prior standalone body existed for this one - cursor visibility used to
// be an inline side effect of UpdateCursorState's capture logic. Reuses the
// same ShowCursor-counter idiom used there.
void Win32Window::SetCursorVisible(bool visible)
{
	if (visible) { while (ShowCursor(TRUE)  < 0); }
	else         { while (ShowCursor(FALSE) >= 0); }
}

// -----------------------------------------------------------------------------
// SetMousePos
// Sets the mouse cursor position relative to the client area of the live window.
// Converts to screen coordinates before applying.
// -----------------------------------------------------------------------------
void Win32Window::SetMousePos(int x, int y)
{
	POINT pos = { x, y };
	ClientToScreen(g_hWnd, &pos);
	SetCursorPos(pos.x, pos.y);
}

// -----------------------------------------------------------------------------
// GetMousePos
// Returns the current mouse cursor position relative to the client area
// of the live window. If conversion fails, returns {0,0}.
// -----------------------------------------------------------------------------
void Win32Window::GetMousePos(int* x, int* y) const
{
	POINT p{};
	if (GetCursorPos(&p))
		ScreenToClient(g_hWnd, &p);
	if (x) *x = p.x;
	if (y) *y = p.y;
}

void GetWindowFrameSize(DWORD style, DWORD exStyle, int& frameW, int& frameH)
{
	RECT tmp = { 0, 0, 100, 100 }; // dummy client rect
	if (!AdjustWindowRectEx(&tmp, style, FALSE, exStyle)) {
		frameW = frameH = 0;
		return;
	}
	frameW = (tmp.right - tmp.left) - 100;
	frameH = (tmp.bottom - tmp.top) - 100;
}

// -----------------------------------------------------------------------------
// GetBorderlessFullscreenSetup
// Builds a WindowSetup for borderless fullscreen on the specified monitor.
// targetMonitor: the screen rect of the desired monitor, from
//   Win32_GetStartingMonitorRect() or Win32_GetPrimaryMonitorRect().
// At startup, the target is chosen from config.starting_monitor. At runtime
// when the user presses ALT+ENTER, Win32_GetNearestMonitorRect(hwnd) is used
// instead so we stay on whichever monitor the window is currently on.
// -----------------------------------------------------------------------------
WindowSetup GetBorderlessFullscreenSetup(const RECT& targetMonitor, Win32WindowState& win32Out)
{
	WindowSetup ws;
	win32Out.style   = WS_POPUP;
	win32Out.exStyle = WS_EX_APPWINDOW | WS_EX_TOPMOST;

	// Use the caller-supplied monitor rect
	ws.rect = FromWin32Rect(targetMonitor);

	ws.borderlessFullscreen = true;
	return ws;
}

// -----------------------------------------------------------------------------
// GetClassicWindowSetup
// Builds a WindowSetup for a plain overlapped window, centered on the
// specified monitor's work area (the area excluding the taskbar).
// targetMonitor: the monitor rect to center on.
// -----------------------------------------------------------------------------
WindowSetup GetClassicWindowSetup(int width, int height, bool center, const RECT& targetMonitor, Win32WindowState& win32Out)
{
	WindowSetup ws;
	win32Out.style   = WS_OVERLAPPEDWINDOW | WS_CLIPSIBLINGS | WS_CLIPCHILDREN;
	win32Out.exStyle = WS_EX_APPWINDOW | WS_EX_TOPMOST;

	RECT wr = { 0, 0, width, height };
	AdjustWindowRect(&wr, win32Out.style, FALSE);

	int windowW = wr.right  - wr.left;
	int windowH = wr.bottom - wr.top;

	int x = CW_USEDEFAULT;
	int y = CW_USEDEFAULT;

	if (center) {
		// Get the work area for the target monitor so we avoid the taskbar
		RECT workArea = Win32_GetWorkAreaForMonitorRect(targetMonitor);

		int screenW = workArea.right  - workArea.left;
		int screenH = workArea.bottom - workArea.top;

		x = workArea.left + (screenW - windowW) / 2;
		y = workArea.top  + (screenH - windowH) / 2;
	}

	ws.rect.left   = x;
	ws.rect.top    = y;
	ws.rect.right  = x + windowW;
	ws.rect.bottom = y + windowH;

	ws.windowWidth  = width;
	ws.windowHeight = height;

	// Force override the aspect ratio to the one we are using at window creation time
	ws.aspectRatio = static_cast<float>(width) / static_cast<float>(height);
	LOG_INFO("Classic Window Aspect at start, %f", ws.aspectRatio);
	ws.resizable = true;
	return ws;
}

// -----------------------------------------------------------------------------
// GetCenteredAspectWindowSetup
// Builds a WindowSetup that fills the target monitor's work area while
// maintaining the given aspect ratio.
// targetMonitor: the monitor rect to size and center the window against.
// -----------------------------------------------------------------------------
WindowSetup GetCenteredAspectWindowSetup(float aspectRatio, bool disableNC, const RECT& targetMonitor, Win32WindowState& win32Out)
{
	WindowSetup ws;
	win32Out.style   = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX;
	win32Out.exStyle = WS_EX_APPWINDOW | WS_EX_TOPMOST;

	// Get the work area for the target monitor (excludes taskbar on that monitor)
	RECT workArea = Win32_GetWorkAreaForMonitorRect(targetMonitor);

	int screenW = workArea.right  - workArea.left;
	int screenH = workArea.bottom - workArea.top;

	// Optional correction for Win11 visual padding
	if (GetOsVersion() == Win11 && !disableNC) {
		workArea.left   -= 7;
		workArea.right  += 14;
		workArea.bottom += 7;
		screenW = workArea.right  - workArea.left;
		screenH = workArea.bottom - workArea.top;
	}

	// Compute window frame size for style
	int frameW = 0, frameH = 0;
	GetWindowFrameSize(win32Out.style, win32Out.exStyle, frameW, frameH);

	// Determine maximum client height we can use
	int maxClientH = screenH - frameH;
	int clientH    = maxClientH;
	int clientW    = static_cast<int>(roundf(clientH * aspectRatio));

	// If too wide, clamp width and recompute height
	if (clientW + frameW > screenW) {
		clientW = screenW - frameW;
		clientH = static_cast<int>(roundf(clientW / aspectRatio));
	}

	// Final full window dimensions
	int windowW = clientW + frameW;
	int windowH = clientH + frameH;

	// Center the full window on the target monitor's work area
	int x = workArea.left + (screenW - windowW) / 2;
	int y = workArea.top  + (screenH - windowH) / 2;

	ws.rect.left   = x;
	ws.rect.top    = y;
	ws.rect.right  = x + windowW;
	ws.rect.bottom = y + windowH;

	ws.windowWidth  = clientW;
	ws.windowHeight = clientH;
	ws.aspectRatio  = aspectRatio;
	win32Out.disableNC = disableNC;

	return ws;
}

// -----------------------------------------------------------------------------
// LoadWindowIniConfig
// Reads window and monitor settings from aae.ini into the given WindowSetup.
// This runs early (before emulator_init), so it reads starting_monitor
// directly from INI rather than relying on the main config system.
// -----------------------------------------------------------------------------
void LoadWindowIniConfig(WindowSetup& config, Win32WindowState& win32Config)
{
	// Always point at the real aae.ini in the exe/root folder.
	std::string iniPath = getpathM(0, "aae.ini");
	SetIniFile(iniPath.c_str());

	// -----------------------------
	// 1) Prefer [window] if present
	// -----------------------------
	const int win_fullscreen = get_config_int("window", "fullscreen", -1);

	// Legacy keys saved by the menu/config system
	const int main_windowed = get_config_int("main", "windowed", -1);

	// THE windowed-size setting, and the only one. [window] width/height used
	// to shadow it, which meant the menu's RESOLUTION item could never win -
	// that pair is no longer read. 0 (or absent) = AUTO: the startup code
	// computes the largest aspect-fit window instead.
	const int main_screenw  = get_config_int("main", "screenw", 0);
	const int main_screenh  = get_config_int("main", "screenh", 0);

	// Fullscreen/windowed selection:
	// - If [window].fullscreen exists, use it.
	// - Else fall back to [main].windowed (existing saved value).
	if (win_fullscreen != -1) {
		config.useFullscreen = (win_fullscreen != 0);
	}
	else if (main_windowed != -1) {
		config.useFullscreen = (main_windowed == 0); // windowed=1 => fullscreen=false
	}
	else {
		config.useFullscreen = false; // safe default
	}

	config.centerWindow   = get_config_int("window", "center", 1) != 0;
	config.useAspectRatio = get_config_int("window", "use_aspect", 0) != 0;
	config.aspectOverrideActive = config.useAspectRatio;
	win32Config.disableNC = get_config_int("window", "disable_nc", 0) != 0;

	// Width/Height: an explicit size needs BOTH values positive; anything else
	// is AUTO. Carrying 0 through windowWidth/Height here is safe because
	// GenerateFinalWindowSetup resolves it to real pixels before the values
	// reach window creation or the renderer.
	if (main_screenw > 0 && main_screenh > 0) {
		config.windowWidth  = main_screenw;
		config.windowHeight = main_screenh;
	} else {
		config.windowWidth  = 0;   // AUTO
		config.windowHeight = 0;
	}

	win32Config.disableRoundedCorners = get_config_bool("window", "disable_rounded_corners", false);
	config.dpiAware              = get_config_bool("window", "dpi_aware", true);
	config.cursorClipEnabled     = get_config_bool("window", "cursor_clip", true);

	// Aspect ratio string stays in [window] for now (fallback default is fine)
	std::string aspect = get_config_string("window", "aspect_ratio", "4:3");
	int ax = 0, ay = 0;
	if (sscanf_s(aspect.c_str(), "%d:%d", &ax, &ay) != 2 || ax == 0 || ay == 0) {
		LOG_INFO("Invalid aspect ratio: %s - defaulting to 4:3", aspect.c_str());
		ax = 4; ay = 3;
	}
	config.aspectRatio = (float)ax / (float)ay;

	// -----------------------------
	// Monitor selection
	// -----------------------------
	// Read from [main] starting_monitor (1-based, 1 = primary).
	// This is loaded here directly because window setup runs before emulator_init.
	// The value is also stored in config.starting_monitor by setup_config() later,
	// but we need it now for window placement.
	config.startingMonitor = get_config_int("main", "starting_monitor", 1);
	if (config.startingMonitor <= 0)
		config.startingMonitor = 1;

	// Optional stable device id ([main] starting_monitor_id). When that monitor
	// is connected it wins over the number. Copy it from the monitor list below.
	{
		std::string monId = get_config_string("main", "starting_monitor_id", "");
		strncpy_s(config.startingMonitorId, sizeof(config.startingMonitorId), monId.c_str(), _TRUNCATE);
	}

	// Log every monitor once so the user can copy a device id into the ini.
	{
		std::string list = monsel::DescribeAll();
		size_t pos = 0;
		while (pos < list.size())
		{
			size_t nl = list.find('\n', pos);
			if (nl == std::string::npos) nl = list.size();
			LOG_INFO("Monitor list: %s", list.substr(pos, nl - pos).c_str());
			pos = nl + 1;
		}
	}

	LOG_INFO("Window config from %s: useFullscreen=%d window=%dx%d monitor=%d",
		iniPath.c_str(),
		config.useFullscreen ? 1 : 0,
		config.windowWidth, config.windowHeight,
		config.startingMonitor);
}

// -----------------------------------------------------------------------------
// ParseCommandLineArgs
// Applies command-line overrides to the given WindowSetup.
// -monitor N   sets the starting monitor number (1 = primary; overrides INI and clears any id)
// -monitorid <id>  sets the stable starting monitor device id (overrides INI)
// All other flags work as before.
// -----------------------------------------------------------------------------
void ParseCommandLineArgs(WindowSetup& config, Win32WindowState& win32Config)
{
	int argc = 0;
	LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
	if (!argv) return;

	for (int i = 1; i < argc; ++i)
	{
		std::wstring arg = argv[i];
		if      (arg == L"-fullscreen")    config.useFullscreen  = true;
		else if (arg == L"-windowed")      config.useFullscreen  = false;
		// Documented alternate forms (AAE Command Line Options.txt). They used to
		// be parsed only by gameparse() into a variable nothing read, so they
		// never had any effect; this is the one place the mode is decided.
		else if (arg == L"-window")        config.useFullscreen  = false;
		else if (arg == L"-nowindow")      config.useFullscreen  = true;
		else if (arg == L"-nocenter")      config.centerWindow   = false;
		else if (arg == L"-aspectwindow")  config.useAspectRatio = true;
		else if (arg == L"-disableNC")     win32Config.disableNC = true;
		else if (arg == L"-noclip")        config.cursorClipEnabled = false;
		else if (arg == L"-clip")          config.cursorClipEnabled = true;
		else if (arg == L"-aspect" && i + 1 < argc) {
			std::wstring wide = argv[++i];
			std::string val = utf8conv::WideToUtf8(wide);
			int ax = 0, ay = 0;
			if (sscanf_s(val.c_str(), "%d:%d", &ax, &ay) == 2 && ax > 0 && ay > 0)
			{
				config.aspectRatio = (float)ax / (float)ay;
				config.aspectOverrideActive = true;
				config.useAspectRatio = true;
			}
		}
		else if (arg == L"-width"  && i + 1 < argc)
			config.windowWidth  = _wtoi(argv[++i]);
		else if (arg == L"-height" && i + 1 < argc)
			config.windowHeight = _wtoi(argv[++i]);
		else if (arg == L"-monitor" && i + 1 < argc) {
			// 1-based monitor index; 0 or negative treated as 1 (primary)
			int mon = _wtoi(argv[++i]);
			if (mon <= 0) mon = 1;
			config.startingMonitor = mon;
			// An explicit number on the command line wins over the ini device id.
			config.startingMonitorId[0] = '\0';
			LOG_INFO("Command-line override: starting_monitor = %d (starting_monitor_id cleared)", config.startingMonitor);
		}
		else if (arg == L"-monitorid" && i + 1 < argc) {
			std::string id = utf8conv::WideToUtf8(std::wstring(argv[++i]));
			strncpy_s(config.startingMonitorId, sizeof(config.startingMonitorId), id.c_str(), _TRUNCATE);
			LOG_INFO("Command-line override: starting_monitor_id = %s", config.startingMonitorId);
		}
	}

	LocalFree(argv);
}

// -----------------------------------------------------------------------------
// EarlyRendererIsVulkan
// The GL context must be skipped BEFORE config.renderer is populated (that
// happens later, inside run_game's setup_config). Read the same two sources
// the dispatch reads - [main] renderer in aae.ini, then a -renderer cmdline
// override - so the window layer and the dispatch always agree.
// -----------------------------------------------------------------------------
static bool EarlyRendererIsVulkan(void)
{
	// Default "vulkan" (Phase 4b) - must match config.cpp's default exactly,
	// or the window layer and the dispatch would disagree about which API the
	// window was created for.
	bool vulkan = true;
	const char* r = get_config_string("main", "renderer", "vulkan");
	if (r && strcmp(r, "opengl") == 0)
		vulkan = false;

	// Cmdline override, same precedence as the dispatch.
	int argc = 0;
	LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
	if (argv)
	{
		for (int i = 1; i < argc - 1; ++i)
		{
			if (_wcsicmp(argv[i], L"-renderer") == 0)
			{
				if (_wcsicmp(argv[i + 1], L"vulkan") == 0)      vulkan = true;
				else if (_wcsicmp(argv[i + 1], L"opengl") == 0) vulkan = false;
			}
		}
		LocalFree(argv);
	}
	return vulkan;
}

// -----------------------------------------------------------------------------
// GenerateFinalWindowSetup
// Resolves the final window position, style, and size by:
//   1. Reading INI config
//   2. Resolving the target monitor rect from config.startingMonitorId /
//      config.startingMonitor
//   3. Computing windowed fallback on the same monitor (for ALT+ENTER restore)
//   4. Applying command-line overrides
//   5. Returning the appropriate WindowSetup for the chosen mode
//
// forceWindowed: when true, always returns a windowed setup regardless of
//   config.useFullscreen. Used at startup so we have a valid windowed rect
//   before toggling to fullscreen (see wWinMain).
// -----------------------------------------------------------------------------
WindowSetup GenerateFinalWindowSetup(bool forceWindowed = false)
{
	WindowSetup config;
	Win32WindowState win32Config;
	LoadWindowIniConfig(config, win32Config);

	// Resolve which monitor to target based on the index read from INI.
	// Command-line will be applied next and may override startingMonitor,
	// so we re-resolve after ParseCommandLineArgs if needed.
	// For the windowed fallback we must compute this before ParseCommandLineArgs
	// because the fallback is needed for ALT+ENTER restore.
	RECT targetMonitor = Win32_GetStartingMonitorRect(config);

	// Always compute a windowed-mode fallback so ALT+ENTER restore works even
	// when the app starts in fullscreen. Place the fallback on the same monitor.
	// g_windowedFallbackWin32State captures the fallback's style/exStyle/disableNC
	// independently of the live g_win32WindowState computed below.
	//
	// AUTO (screenw/screenh = 0) falls back to the aspect-fit window, same as
	// the live dispatch below. Only an explicit size goes through Classic.
	if (config.useAspectRatio ||
	    config.windowWidth <= 0 || config.windowHeight <= 0)
		g_windowedFallbackSetup = GetCenteredAspectWindowSetup(config.aspectRatio, win32Config.disableNC, targetMonitor, g_windowedFallbackWin32State);
	else
		g_windowedFallbackSetup = GetClassicWindowSetup(config.windowWidth, config.windowHeight, config.centerWindow, targetMonitor, g_windowedFallbackWin32State);

	// Now apply command-line overrides (these may change startingMonitor)
	ParseCommandLineArgs(config, win32Config);

	// If -monitor was passed on the command line, re-resolve the target monitor
	// so the actual window is placed on the overridden monitor.
	// We check by comparing: if startingMonitor changed, recompute.
	// (LoadWindowIniConfig and ParseCommandLineArgs both write to config.startingMonitor)
	targetMonitor = Win32_GetStartingMonitorRect(config);

	// EnableDPIAwareness() moved to the top of wWinMain: it must run before the
	// first monitor query, and only succeeds once per process.

	WindowSetup finalSetup;
	finalSetup.aspectRatio = config.aspectRatio;

	// AUTO vs explicit, decided AFTER the command line so -width/-height can
	// override an ini AUTO. This replaces the 4/5/2026 hack that forced every
	// windowed startup through the aspect-fit path and made screenw/screenh
	// (and the menu's RESOLUTION item) decorative.
	const bool autoSize = (config.windowWidth <= 0 || config.windowHeight <= 0);

	// Resolve the AUTO sentinel into real pixels RIGHT HERE - zero must never
	// survive past this function. The windowed fallback above already computed
	// the aspect-fit client size, which is exactly what AUTO means.
	if (autoSize) {
		config.windowWidth  = g_windowedFallbackSetup.windowWidth;
		config.windowHeight = g_windowedFallbackSetup.windowHeight;
		LOG_INFO("Window size AUTO: resolved to %dx%d",
		         config.windowWidth, config.windowHeight);
	}

	// Apply correct window setup based on (possibly forced) mode.
	// GetWin32WindowState() is written directly here since finalSetup becomes
	// the live g_windowSetup (see wWinMain), so its Win32 half is the live
	// g_win32WindowState singleton.
	if (!forceWindowed && config.useFullscreen) {
		finalSetup = GetBorderlessFullscreenSetup(targetMonitor, GetWin32WindowState());
	}
	else if (config.useAspectRatio || autoSize) {
		finalSetup = GetCenteredAspectWindowSetup(config.aspectRatio, win32Config.disableNC, targetMonitor, GetWin32WindowState());
	}
	else {
		// Explicit resolution: honored literally, centered, never inflated to
		// fill the monitor.
		finalSetup = GetClassicWindowSetup(config.windowWidth, config.windowHeight, config.centerWindow, targetMonitor, GetWin32WindowState());
	}
	// Copy override flags back into final setup
	finalSetup.useFullscreen   = config.useFullscreen;
	finalSetup.useAspectRatio  = config.useAspectRatio;
	finalSetup.aspectOverrideActive = config.aspectOverrideActive;
	finalSetup.centerWindow    = config.centerWindow;
	finalSetup.explicitWindowSize = !autoSize;
	finalSetup.windowWidth     = config.windowWidth;
	finalSetup.windowHeight    = config.windowHeight;
	finalSetup.dpiAware        = config.dpiAware;
	finalSetup.cursorClipEnabled = config.cursorClipEnabled;
	finalSetup.startingMonitor = config.startingMonitor;
	strncpy_s(finalSetup.startingMonitorId, sizeof(finalSetup.startingMonitorId), config.startingMonitorId, _TRUNCATE);
	GetWin32WindowState().disableNC = win32Config.disableNC;
	GetWin32WindowState().disableRoundedCorners = win32Config.disableRoundedCorners;

	return finalSetup;
}

// -----------------------------------------------------------------------------
// CreateConfiguredWindow
// Creates a Win32 window using position and style from the given WindowSetup.
// Also applies Win11-specific visual tweaks and reads the initial DPI scale.
// -----------------------------------------------------------------------------
HWND CreateConfiguredWindow(HINSTANCE hInstance, const wchar_t* className, const wchar_t* title, WindowSetup& config)
{
	// This is always called with the live g_windowSetup, so its Win32 half is
	// the live g_win32WindowState singleton.
	Win32WindowState& win32 = GetWin32WindowState();

	int w = config.rect.right  - config.rect.left;
	int h = config.rect.bottom - config.rect.top;

	// Belt-and-suspenders: a zero/negative size here means the AUTO sentinel
	// (screenw/screenh = 0) leaked past GenerateFinalWindowSetup, or the rect
	// was never filled. A degenerate window "succeeds" and then everything
	// downstream renders into nothing - fail loudly and recover instead.
	if (w <= 0 || h <= 0) {
		LOG_ERROR("CreateConfiguredWindow: degenerate size %dx%d - falling back to 1024x768", w, h);
		w = 1024;
		h = 768;
		config.rect.right  = config.rect.left + w;
		config.rect.bottom = config.rect.top  + h;
	}

	HWND hwnd = CreateWindowExW(
		win32.exStyle,
		className,
		title,
		win32.style,
		config.rect.left,
		config.rect.top,
		w,
		h,
		nullptr, nullptr, hInstance, nullptr
	);

	if (!hwnd)
	{
		LOG_ERROR("CreateWindowExW failed (%lu)", GetLastError());
		procres_fatal(AAE_EXIT_DEVICE, "AAE: window creation failed (error %lu)", GetLastError());
		if (!procres_frontend_mode())
			MessageBoxW(nullptr, L"Failed to create window", title, MB_OK | MB_ICONERROR);
		return nullptr;
	}

#ifndef WIN7BUILD
	if (GetOsVersion() == Win11)
	{
		if (win32.disableNC == 0)
		{
			if (win32.disableRoundedCorners) {
				DisableRoundedCorners(hwnd);
			}
		}
		else DisableNCRendering(hwnd);
	}
#endif

	// Check for DPI Scaling.
#ifndef WIN7BUILD
	g_windowSetup.dpiScale = GetDPIScaleForWindow(hwnd);
	LOG_INFO("Final DPI scale factor: %.2f", g_windowSetup.dpiScale);
#else
	g_windowSetup.dpiScale = 1.0f;
	LOG_INFO("DPI scale defaulted to 1.0 (WIN7BUILD)");
#endif

	RECT client{};
	if (GetClientRect(hwnd, &client)) {
		config.clientWidth  = client.right  - client.left;
		config.clientHeight = client.bottom - client.top;
	}

	return hwnd;
}

// -----------------------------------------------------------------------------
// Win32Window::Create / Destroy / PumpEvents / Presentation
//
// wWinMain (below) still registers its own window class and calls
// CreateConfiguredWindow directly - its startup sequencing (icon load,
// staying hidden until the first black frame is presented, DPI awareness)
// is more involved than a single entry point. These methods are the
// equivalent path for a future caller that goes through the interface
// instead: same class name/title, same CreateConfiguredWindow, registering
// the class lazily if needed. Not currently called by anything in this file.
// -----------------------------------------------------------------------------
bool Win32Window::Create(const WindowSetup& setup)
{
	static bool s_classRegistered = false;
	const wchar_t* kClassName = L"OpenGLWindowClass";
	HINSTANCE hInstance = GetModuleHandleW(nullptr);

	if (!s_classRegistered)
	{
		WNDCLASSW wc = {};
		wc.lpfnWndProc   = WndProc;
		wc.hInstance     = hInstance;
		wc.lpszClassName = kClassName;
		wc.hCursor       = LoadCursor(nullptr, IDC_ARROW);
		wc.style         = CS_HREDRAW | CS_VREDRAW;
		wc.hbrBackground = reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
		RegisterClassW(&wc);
		s_classRegistered = true;
	}

	g_windowSetup = setup;
	g_hWnd = CreateConfiguredWindow(hInstance, kClassName, L"AAE Emulator", g_windowSetup);
	return g_hWnd != nullptr;
}

void Win32Window::Destroy()
{
	if (g_hWnd)
	{
		DestroyWindow(g_hWnd);
		g_hWnd = nullptr;
	}
}

bool Win32Window::PumpEvents()
{
	MSG msg;
	while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE))
	{
		if (msg.message == WM_QUIT)
			return false;

		TranslateMessage(&msg);
		DispatchMessage(&msg);
	}
	return true;
}

IPresentSurface* Win32Window::Presentation()
{
	return &m_presentSurface;
}

// -----------------------------------------------------------------------------
// Win32PresentSurface
// CreateVkSurface() creates the real VkSurfaceKHR for this window (Phase 4a
// Plan 2): it loads vulkan-1.dll at runtime, resolves vkGetInstanceProcAddr,
// and calls vkCreateWin32SurfaceKHR against g_hWnd. No vulkan-1.lib link
// (spec sec. 6) -- sys_vk.cpp's own loader bootstrap does the same for every
// other Vulkan entry point.
// -----------------------------------------------------------------------------
void Win32PresentSurface::SwapBuffers()
{
	glchain_swap_buffers();
}

void Win32PresentSurface::GetDrawableSize(int* w, int* h) const
{
	if (w) *w = g_windowSetup.clientWidth;
	if (h) *h = g_windowSetup.clientHeight;
}

const char* const* Win32PresentSurface::RequiredVkInstanceExtensions(uint32_t* count) const
{
	static const char* kExtensions[] = { "VK_KHR_surface", "VK_KHR_win32_surface" };
	if (count) *count = 2;
	return kExtensions;
}

#ifndef WIN7BUILD
#include <dxgi1_6.h>
#pragma comment(lib, "dxgi.lib")
#endif

// Reports whether the monitor under the window has HDR on. The DXGI output is
// chosen ONLY by matching its HMONITOR to the window's monitor (never by
// enumeration index, which can reshuffle). Any failure returns false.
bool Win32PresentSurface::QueryDisplayHdr(DisplayHdrInfo* out) const
{
#ifdef WIN7BUILD
	(void)out;
	return false;
#else
	if (!out || !g_hWnd) return false;
	HMONITOR mon = MonitorFromWindow(g_hWnd, MONITOR_DEFAULTTONEAREST);
	if (!mon) return false;

	IDXGIFactory1* factory = nullptr;
	if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory)) || !factory)
		return false;

	bool found = false;
	for (UINT ai = 0; !found; ++ai)
	{
		IDXGIAdapter1* adapter = nullptr;
		if (factory->EnumAdapters1(ai, &adapter) == DXGI_ERROR_NOT_FOUND || !adapter)
			break;
		for (UINT oi = 0; !found; ++oi)
		{
			IDXGIOutput* output = nullptr;
			if (adapter->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND || !output)
				break;
			IDXGIOutput6* output6 = nullptr;
			if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6), (void**)&output6)) && output6)
			{
				DXGI_OUTPUT_DESC1 desc{};
				if (SUCCEEDED(output6->GetDesc1(&desc)) && desc.Monitor == mon)
				{
					out->known = true;
					out->hdrEnabled = (desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
					out->maxNits = desc.MaxLuminance;
					found = true;
				}
				output6->Release();
			}
			output->Release();
		}
		adapter->Release();
	}
	factory->Release();
	return found;
#endif
}

bool Win32PresentSurface::CreateVkSurface(void* instance, void* outSurface)
{
	if (!instance || !outSurface || !g_hWnd)
	{
		LOG_ERROR("Win32PresentSurface::CreateVkSurface: bad args or no window");
		return false;
	}

	HMODULE loader = LoadLibraryA("vulkan-1.dll");
	if (!loader)
	{
		LOG_ERROR("Win32PresentSurface::CreateVkSurface: vulkan-1.dll not found");
		return false;
	}

	PFN_vkGetInstanceProcAddr gipa =
		(PFN_vkGetInstanceProcAddr)GetProcAddress(loader, "vkGetInstanceProcAddr");
	PFN_vkCreateWin32SurfaceKHR createWin32Surface = gipa
		? (PFN_vkCreateWin32SurfaceKHR)gipa((VkInstance)instance, "vkCreateWin32SurfaceKHR")
		: nullptr;

	bool ok = false;
	if (createWin32Surface)
	{
		VkWin32SurfaceCreateInfoKHR sci{ VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR };
		sci.hinstance = GetModuleHandleW(nullptr);
		sci.hwnd = g_hWnd;

		VkResult r = createWin32Surface((VkInstance)instance, &sci, nullptr, (VkSurfaceKHR*)outSurface);
		ok = (r == VK_SUCCESS);
		if (!ok)
			LOG_ERROR("Win32PresentSurface::CreateVkSurface: vkCreateWin32SurfaceKHR failed (VkResult=%d)", (int)r);
	}
	else
	{
		LOG_ERROR("Win32PresentSurface::CreateVkSurface: vkCreateWin32SurfaceKHR not available");
	}

	FreeLibrary(loader);  // refcounted; sys_vk holds its own reference for the session
	return ok;
}

// -----------------------------------------------------------------------------
// GetSystemWindow
// The active window - never null after startup (see sys_window.h).
// -----------------------------------------------------------------------------
ISystemWindow& GetSystemWindow()
{
	static Win32Window instance;
	return instance;
}

// -----------------------------------------------------------------------------
// Win32Window::ToggleBorderlessFullscreen
// Switches between borderless fullscreen and windowed mode.
// When going fullscreen at runtime (ALT+ENTER), uses the monitor nearest to the
// current window position rather than config.startingMonitor, so we stay on
// whichever monitor the window currently lives on.
// When restoring to windowed, uses the saved windowedRect (or fallback).
// -----------------------------------------------------------------------------
void Win32Window::ToggleBorderlessFullscreen()
{
	LOG_INFO("Calling ToggleBorderlessFullscreen");
	HWND hwnd = g_hWnd;
	WindowSetup& config = g_windowSetup;
	// Both call sites (WndProc's WM_SYSKEYDOWN and menu.cpp) act on
	// g_windowSetup, so its Win32 half is the live g_win32WindowState singleton.
	Win32WindowState& win32 = GetWin32WindowState();
	if (!config.borderlessFullscreen)
	{
		// Backup current window rect for restoration
		RECT wr{};
		GetWindowRect(hwnd, &wr);
		config.windowedRect = FromWin32Rect(wr);

		SetWindowLong(hwnd, GWL_STYLE,   WS_POPUP);
		SetWindowLong(hwnd, GWL_EXSTYLE, WS_EX_APPWINDOW | WS_EX_TOPMOST);
		win32.style   = WS_POPUP;
		win32.exStyle = WS_EX_APPWINDOW | WS_EX_TOPMOST;

		// MULTI-MONITOR SAFE: at runtime we fullscreen on the monitor the window
		// is currently on, not necessarily the starting_monitor.
		RECT screen = Win32_GetNearestMonitorRect(hwnd);
		if ((screen.right <= screen.left) || (screen.bottom <= screen.top)) {
			// Fallback if monitor query fails.
			screen = Win32_GetPrimaryMonitorRect();
		}

		SetWindowPos(hwnd, HWND_TOPMOST,
			screen.left, screen.top,
			screen.right  - screen.left,
			screen.bottom - screen.top,
			SWP_FRAMECHANGED | SWP_SHOWWINDOW);

		config.borderlessFullscreen = true;
	}
	else
	{
		// Restore to windowed mode. If we never captured a valid windowed rect
		// (e.g., the app started in fullscreen), fall back to the computed
		// windowed setup from config/ini.
		RECT wr = ToWin32Rect(config.windowedRect);
		int w = wr.right  - wr.left;
		int h = wr.bottom - wr.top;
		if (w <= 0 || h <= 0) {
			wr = ToWin32Rect(g_windowedFallbackSetup.rect);
			w  = wr.right  - wr.left;
			h  = wr.bottom - wr.top;
		}

		DWORD restoreStyle   = g_windowedFallbackWin32State.style;
		DWORD restoreExStyle = g_windowedFallbackWin32State.exStyle;
		SetWindowLong(hwnd, GWL_STYLE,   restoreStyle);
		SetWindowLong(hwnd, GWL_EXSTYLE, restoreExStyle);
		win32.style   = restoreStyle;
		win32.exStyle = restoreExStyle;

		LOG_INFO("Restoring to windowed size in ToggleScreenSize: %d x %d", w, h);
		SetWindowPos(hwnd, HWND_TOPMOST,
			wr.left, wr.top,
			w, h,
			SWP_FRAMECHANGED | SWP_SHOWWINDOW);

		config.borderlessFullscreen = false;
	}

	RECT client{};
	if (GetClientRect(hwnd, &client)) {
		config.clientWidth  = client.right  - client.left;
		config.clientHeight = client.bottom - client.top;
		ViewOrtho(config.clientWidth, config.clientHeight);
		UpdateCursorState();
	}

	// Windowed restore: the saved rect can predate the running game's aspect.
	// Starting fullscreen captures the pre-game window, and when the game then
	// loads WindowUtil_UpdateAspect only re-fits the viewport while fullscreen,
	// so a vertical game's first ALT+ENTER restored a landscape window. A
	// windowed window is always at the game aspect (WM_SIZING enforces it), so
	// a mismatch here can only be that stale rect: re-fit it. An explicit
	// [main] screenw/screenh size is the user's and is kept as is.
	if (!config.borderlessFullscreen && !config.explicitWindowSize &&
		config.clientHeight > 0 && config.aspectRatio > 0.0f)
	{
		const float have = (float)config.clientWidth / (float)config.clientHeight;
		const float diff = (have > config.aspectRatio) ? have - config.aspectRatio : config.aspectRatio - have;
		if (diff > 0.01f * config.aspectRatio)
		{
			LOG_INFO("Restored windowed client aspect %.3f != game aspect %.3f (stale pre-game rect) - re-fitting",
				have, config.aspectRatio);
			WindowUtil_UpdateAspect(config.aspectRatio);
		}
	}
	LOG_INFO("Now in %s mode %d", config.borderlessFullscreen ? "borderless fullscreen" : "windowed", config.borderlessFullscreen);
	LOG_INFO("Setting Client size: %d x %d", config.clientWidth, config.clientHeight);
	LOG_INFO("End Calling ToggleBorderlessFullscreen");
}

LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	switch (msg)
	{
	case WM_CREATE:
		return 0;

	case WM_CLOSE:
		done = 1;
		PostQuitMessage(0);
		return 0;

	case WM_DESTROY:
		PostQuitMessage(0);  // still let Windows post WM_QUIT
		return 0;

	case WM_SIZE:
	{
		int width  = LOWORD(lParam);
		int height = HIWORD(lParam);

		g_windowSetup.clientWidth  = width;
		g_windowSetup.clientHeight = height;

		g_windowSetup.isMinimized = (wParam == SIZE_MINIMIZED);

		if (!g_windowSetup.isMinimized) {
			GetSystemWindow().RestoreViewport();
			ViewOrtho(width, height);
			emulator_on_window_resize(width, height);
#ifndef WIN7BUILD
			g_windowSetup.dpiScale = GetDPIScaleForWindow(hWnd);
#else
			g_windowSetup.dpiScale = 1.0f;
#endif
		}

		// Update cursor trap when window size or minimized state changes
		UpdateCursorState();
		return 0;
	}

	case WM_SYSCOMMAND:
		if ((wParam & 0xFFF0) == SC_KEYMENU) {
			// Suppress Alt key system menu to prevent game pause
			return 0;
		}
		break;

	case WM_SIZING:
	{
		WindowSetup* config = &g_windowSetup;
		if (!config || !config->resizable)
			return TRUE;

		RECT* rect = reinterpret_cast<RECT*>(lParam);
		int frameW = 0, frameH = 0;

		// Measure window frame size
		RECT tmp = { 0, 0, 100, 100 };
		AdjustWindowRectEx(&tmp, GetWin32WindowState().style, FALSE, GetWin32WindowState().exStyle);
		frameW = (tmp.right - tmp.left) - 100;
		frameH = (tmp.bottom - tmp.top) - 100;

		// Compute current client size
		int fullW   = rect->right  - rect->left;
		int fullH   = rect->bottom - rect->top;
		int clientW = fullW - frameW;
		int clientH = fullH - frameH;

		// Maintain client aspect
		clientW = std::max(clientW, config->minWindowWidth);
		clientH = static_cast<int>(roundf(clientW / config->aspectRatio));

		// Expand to total window size again
		fullW = clientW + frameW;
		fullH = clientH + frameH;

		rect->right  = rect->left + fullW;
		rect->bottom = rect->top  + fullH;
		return TRUE;
	}

	case WM_GETMINMAXINFO:
	{
		auto* minmax = reinterpret_cast<MINMAXINFO*>(lParam);
		minmax->ptMinTrackSize.x = 320;
		minmax->ptMinTrackSize.y = 240;
		return 0;
	}

	case WM_SYSKEYDOWN:
		if (wParam == VK_RETURN && (GetKeyState(VK_MENU) & 0x8000)) {
			GetSystemWindow().ToggleBorderlessFullscreen();
			return 0;
		}
		break;

	case WM_ERASEBKGND:
		// Prevent flickering behind OpenGL surface
		return 1;

		// --- MOUSE & FOCUS LOGIC START ---

	case WM_LBUTTONDOWN:
	case WM_RBUTTONDOWN:
		// If user clicks the window, ensure we have focus and trap the mouse immediately.
		if (!g_windowSetup.isFocused) {
			SetFocus(hWnd);
			g_windowSetup.isFocused = true;
		}

		// If they explicitly clicked inside the game view, auto-resume mouse capture
		// just in case they had previously disabled it with F9.
		if (!g_windowSetup.cursorClipEnabled) {
			g_windowSetup.cursorClipEnabled = true;
		}

		UpdateCursorState();
		return 0;

	// F9 is NOT handled here. The mouse-capture toggle lives in msg_loop()
	// (aae_emulator.cpp) so that Linux, whose keyboard comes from evdev and
	// never passes through this message pump, gets the same hotkey.

	case WM_KILLFOCUS:
	case WM_SETFOCUS:
		g_windowSetup.isFocused = (msg == WM_SETFOCUS);
		UpdateCursorState();
		return 0;

	case WM_ACTIVATEAPP:
		g_windowSetup.isFocused = (wParam != 0);
		UpdateCursorState();
		return 0;

		// --- MOUSE & FOCUS LOGIC END ---

	case SC_KEYMENU:
	case SC_SCREENSAVE:
	case SC_MONITORPOWER:
		return 0;

	case WM_INPUT:
		return RawInput_ProcessInput(hWnd, wParam, lParam);

	case WM_DISPLAYCHANGE:
	{
		// Monitors were added/removed/re-arranged or a mode changed. Keep the
		// window on screen. Skipped while the deferred startup fullscreen switch
		// is pending: that path sizes the window itself.
		if (s_pendingFullscreenToggle)
			break;

		RECT cur{};
		if (!GetWindowRect(hWnd, &cur))
			break;

		if (g_windowSetup.borderlessFullscreen)
		{
			const RECT r = monsel::FromWindow(hWnd).monitorRect;
			if (r.left != cur.left || r.top != cur.top ||
			    r.right != cur.right || r.bottom != cur.bottom)
			{
				LOG_INFO("WM_DISPLAYCHANGE: re-fitting borderless fullscreen to (%ld,%ld)-(%ld,%ld)",
					r.left, r.top, r.right, r.bottom);
				// WM_SIZE updates the client size / viewport.
				SetWindowPos(hWnd, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top,
					SWP_NOZORDER | SWP_NOACTIVATE);
			}
		}
		else if (!monsel::IsRectVisible(cur))
		{
			const RECT r = monsel::CenterInWorkArea(cur.right - cur.left, cur.bottom - cur.top, monsel::Primary());
			LOG_INFO("WM_DISPLAYCHANGE: window no longer visible, moving to primary monitor at (%ld,%ld)",
				r.left, r.top);
			SetWindowPos(hWnd, nullptr, r.left, r.top, 0, 0,
				SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
		}
		break;
	}

	case WM_DEVICECHANGE:
		// Joystick hotplug: flag a rescan (performed on the next
		// poll_joystick). Fires for any device-tree change; the handler
		// is cheap and idempotent, so no filtering is needed here.
		joystick_device_change();
		break;
	}

	return DefWindowProc(hWnd, msg, wParam, lParam);
}

HWND win_get_window() {
	return g_hWnd;
}

// -----------------------------------------------------------------------------
// BuildUTF8Args
// Converts global command line arguments from wide (__wargv) to UTF-8.
// This lets the rest of the emulator code use standard char** argv.
// -----------------------------------------------------------------------------
void BuildUTF8Args(int& argc_out, char**& argv_out)
{
	extern int __argc;
	extern wchar_t** __wargv;

	static std::vector<std::string> utf8Args;
	static std::vector<char*> argPointers;
	utf8Args.clear();
	argPointers.clear();

	utf8Args.reserve(__argc);
	argPointers.reserve(__argc + 1);

	for (int i = 0; i < __argc; ++i) {
		utf8Args.push_back(utf8conv::WideToUtf8(__wargv[i]));
	}

	for (auto& s : utf8Args) {
		argPointers.push_back(&s[0]);
	}
	argPointers.push_back(nullptr);

	argc_out = __argc;
	argv_out = argPointers.data();
}

// -----------------------------------------------------------------------------
// Win32_RaiseToTopmostForeground
// Puts the window at the TOP of the topmost band and gives it the foreground.
//
// Every WindowSetup already creates the window with WS_EX_TOPMOST, but that
// only places it IN the topmost band - it does not make it the frontmost
// member of that band, and it does not activate it. Launching from a front-end
// that is itself topmost therefore left AAE behind the launcher: two topmost
// windows, and the front-end was the active one.
//
// Two things are needed, and neither is implied by ShowWindow():
//
//   1. An explicit HWND_TOPMOST insert. This asks for the top slot of the
//      topmost band rather than merely membership of it.
//
//   2. Foreground activation through an input-queue attach. Windows refuses
//      SetForegroundWindow() from a process that does not already own the
//      foreground - exactly our case when a launcher started us and kept
//      focus. Attaching to the foreground window's input queue for the
//      duration of the call lifts that restriction; it is the documented
//      workaround. Everything is undone immediately afterwards.
//
// ShowWindow's nCmdShow cannot be relied on here either: it comes from the
// launching process's STARTUPINFO, and a front-end passing SW_SHOWNOACTIVATE
// would suppress activation on its own.
// -----------------------------------------------------------------------------
static bool Win32_RaiseToTopmostForeground(HWND hwnd)
{
	if (!hwnd) return false;

	SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
		SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);

	const HWND  fg      = GetForegroundWindow();
	const DWORD fgTid   = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
	const DWORD selfTid = GetCurrentThreadId();
	const bool  attach  = (fgTid != 0 && fgTid != selfTid);

	if (attach)
		AttachThreadInput(fgTid, selfTid, TRUE);

	BringWindowToTop(hwnd);
	SetForegroundWindow(hwnd);
	SetActiveWindow(hwnd);
	SetFocus(hwnd);

	if (attach)
		AttachThreadInput(fgTid, selfTid, FALSE);

	return GetForegroundWindow() == hwnd;
}

// Logs who owns the foreground after the raise, so a failure on a machine we
// cannot see can be diagnosed from aae_log.txt alone - the log names the
// window class and title of whatever won.
static void Win32_LogForegroundOwner(const char* verdict)
{
	HWND fg = GetForegroundWindow();
	char title[128] = "?";
	char cls[64]    = "?";
	if (fg)
	{
		GetWindowTextA(fg, title, sizeof(title));
		GetClassNameA(fg, cls, sizeof(cls));
	}
	LOG_INFO("topmost raise: %s (foreground hwnd=%p class=\"%s\" title=\"%s\")",
		verdict, (void*)fg, cls, title);
}

// -----------------------------------------------------------------------------
// Description
// Entry point for Win32 application with full Unicode, INI, and DPI handling
// -----------------------------------------------------------------------------
int WINAPI wWinMain(_In_ HINSTANCE hInstance,
	_In_opt_ HINSTANCE hPrevInstance,
	_In_ LPWSTR lpCmdLine,
	_In_ int nCmdShow
)
{
	// Frontend mode is decided before anything can fail or show a dialog:
	// -frontend, or an explicit game on the command line (how current
	// frontends launch us). The UTF-8 argv is built once, here, and reused
	// for emulator_init below.
	int argc = 0;
	char** argv = nullptr;
	BuildUTF8Args(argc, argv);
	procres_set_frontend_mode(aae_cmdline_has(argc, argv, "-frontend") ||
	                          aae_find_game_arg(argc, argv) >= 0);

	std::wstring temppath = getpathU(0, 0);

	// Initialize Logging and Directory EARLY so initialization doesn't fail
	LogOpen("aae_log.txt");

	if (!SetCurrentDirectory(temppath.c_str())) {
		LOG_ERROR("SetCurrentDirectory failed (%lu)", GetLastError());
	}

	// The shared ini library has no logging of its own; send its errors to the log.
	ini_set_log_callback([](const char* message) { LOG_ERROR("%s", message); });

#ifndef WIN7BUILD
	// DPI awareness must be on BEFORE the first monitor query (monsel::), or the
	// monitor rects are DPI-virtualised and -monitor N lands on the wrong display.
	// Same ini file and key as LoadWindowIniConfig uses for config.dpiAware.
	SetIniFile(getpathM(0, "aae.ini").c_str());
	if (get_config_bool("window", "dpi_aware", true)) {
		EnableDPIAwareness(); // from win10_win11_required_code
	}
#endif

	const wchar_t CLASS_NAME[] = L"OpenGLWindowClass";

	HICON hIcon = static_cast<HICON>(LoadImage(
		hInstance,
		MAKEINTRESOURCE(IDI_ICON1),
		IMAGE_ICON,
		0, 0,
		LR_DEFAULTSIZE | LR_SHARED
	));

	WNDCLASSW wc = {};
	wc.lpfnWndProc   = WndProc;
	wc.hInstance     = hInstance;
	wc.lpszClassName = CLASS_NAME;
	wc.hCursor       = LoadCursor(nullptr, IDC_ARROW);
	wc.hIcon         = LoadIcon(wc.hInstance, MAKEINTRESOURCE(IDI_ICON1));
	wc.style         = CS_HREDRAW | CS_VREDRAW;
	// Black background so any GDI erase (e.g. during a resize before a GL frame
	// lands) paints black, never white.
	wc.hbrBackground = reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
	RegisterClassW(&wc);

	// -------------------------------------------------------------------------
	// Step 1: Load config + cmdline into a temporary structure.
	// LoadWindowIniConfig reads starting_monitor from [main] starting_monitor.
	// ParseCommandLineArgs may override it with -monitor N.
	// -------------------------------------------------------------------------
	WindowSetup temp;
	Win32WindowState tempWin32;
	LoadWindowIniConfig(temp, tempWin32);
	ParseCommandLineArgs(temp, tempWin32);
	bool requestedFullscreen = temp.useFullscreen;

	// -------------------------------------------------------------------------
	// Step 2: Force windowed mode setup to ensure valid rect for restore.
	// GenerateFinalWindowSetup(true) builds the windowed rect on the correct
	// monitor (from starting_monitor / -monitor) and saves g_windowedFallbackSetup.
	// -------------------------------------------------------------------------
	g_windowSetup = GenerateFinalWindowSetup(/* forceWindowed = */ true);

	// -------------------------------------------------------------------------
	// Step 3: Create window and show it
	// -------------------------------------------------------------------------
	g_hWnd = CreateConfiguredWindow(hInstance, CLASS_NAME, L"AAE Emulator", g_windowSetup);

	// Guarded teardown shared by the early failure exits and the normal exit:
	// only what was actually brought up is undone, in reverse order.
	bool did_access = false, did_led = false, did_joystick = false;
	bool did_rawinput = false, did_timer = false, did_emulator = false;
	auto shutdown_all = [&]() {
		if (did_emulator) emulator_end();
		if (did_led) osd_led_service_stop();
		if (did_joystick && !did_emulator) remove_joystick();   // normal exit never did
		if (did_access) RestoreAccessibilityPopups();
		if (did_timer) TimerShutdown();
		if (IsOpenGLInitialized()) DeleteGLContext();
		if (did_rawinput) RawInput_Shutdown();
		if (!did_emulator && g_hWnd) { DestroyWindow(g_hWnd); g_hWnd = nullptr; }
		LogClose();   // procres_finish does not log, so it may run after this
	};

	if (!g_hWnd)
	{
		procres_fatal(AAE_EXIT_DEVICE, "AAE: window creation failed");
		shutdown_all();
		return procres_finish();
	}

	SendMessage(g_hWnd, WM_SETICON, ICON_SMALL, (LPARAM)hIcon);
	SendMessage(g_hWnd, WM_SETICON, ICON_BIG,   (LPARAM)hIcon);

	// NOTE: the window is created hidden here on purpose. We do not ShowWindow()
	// until after the OpenGL context exists and we have presented one black
	// frame (see below), so the first pixels the user ever sees are black
	// instead of an uninitialized white client area.

	SaveAndDisableAccessibilityPopups();
	did_access = true;

	// Register Raw Input devices (keyboard + mouse). The shared rawinput
	// library has no logging or paths of its own: send its status lines to the
	// log and tell it where usb.ids is (optional file next to aae.ini).
	RawInput_SetLogCallback([](const char* message) { LOG_INFO("%s", message); });
	RawInput_SetUsbIdsPath(utf8conv::WideToUtf8(getpathU(nullptr, "usb.ids")).c_str());
	if (FAILED(RawInput_Initialize(g_hWnd))) {
		LOG_ERROR("Failed to initialize Raw Input");
		procres_fatal(AAE_EXIT_DEVICE, "AAE: input initialization failed (Raw Input could not be registered)");
		shutdown_all();
		return procres_finish();
	}
	did_rawinput = true;

	// Start keyboard LED service (pushes LED states to all KeyboardClass
	// devices). Gated by [main] led_service in aae.ini: arcade keyboard
	// encoders (Ultimarc I-PAC et al.) enumerate as keyboard-class devices,
	// and IOCTL_KEYBOARD_SET_INDICATORS aimed at one can wedge the machine's
	// keyboard input path system-wide - observed as err=31 on the IOCTL, a
	// dead ALT-TAB, and only CTRL-ALT-DEL recovering. Set led_service=0 on
	// cabinet installs with an encoder. Gating the start call is sufficient:
	// without the service thread there is no enumeration, no cached handles,
	// and osd_set_leds() only stores a mask it never applies.
	did_led = true;   // osd_led_service_stop is safe whether or not it was started
	if (get_config_int("main", "led_service", 1) != 0)
		osd_led_service_start();
	else
		LOG_INFO("LED service disabled via aae.ini [main] led_service=0");

	// [input] joystick_ignore (DirectInput devices; see joystick.h). Must be set
	// before install_joystick() enumerates.
	{
		// std::string overload (string literals would pick the char* one, which
		// the caller must delete[]).
		const std::string ignore = get_config_string(
			std::string("input"), std::string("joystick_ignore"), std::string());
		joystick_set_ignore_list(ignore.c_str());

		// Extra SDL gamepad mappings for DirectInput pads: the
		// SDL_GAMECONTROLLERCONFIG variable, and an optional gamecontrollerdb.txt
		// next to aae.ini / the exe (same lookup as the Linux entry point).
		// Optional; capped at 4 MB.
		std::string userDb;
		{
			std::ifstream f(getpathM(nullptr, "gamecontrollerdb.txt"), std::ios::binary);
			if (f) {
				constexpr std::streamsize kMaxDb = 4 * 1024 * 1024;
				userDb.resize((size_t)kMaxDb);
				f.read(&userDb[0], kMaxDb);
				userDb.resize((size_t)f.gcount());
			}
		}
#pragma warning(push)
#pragma warning(disable : 4996)   // getenv: a read-only lookup, as in path_helper.cpp
		const char* envConfig = std::getenv("SDL_GAMECONTROLLERCONFIG");
#pragma warning(pop)
		joystick_set_mapping_sources(envConfig, userDb.empty() ? nullptr : userDb.c_str());
	}

	if (!install_joystick()) {
		LOG_INFO("Win32 joystick system initialized");
	}
	else {
		LOG_ERROR("No joysticks detected or initialization failed");
	}
	did_joystick = true;

	const bool wantVulkan = EarlyRendererIsVulkan();

	if (!wantVulkan)
	{
		// useCoreProfile = true: request a forward-compatible OpenGL core context.
		// The whole render path is now core-clean (no fixed-function matrix/state,
		// no client arrays, core FBO calls, all #version 330 core shaders).
		if (!InitOpenGLContext(false, false, true)) {
			LOG_ERROR("Failed to initialize OpenGL");
			// InitOpenGLContext normally recorded the specific cause already.
			procres_fatal(AAE_EXIT_DEVICE, "AAE: OpenGL initialization failed");
			shutdown_all();
			return procres_finish();
		}

		// Present one black frame into the front buffer *before* the window is
		// ever visible, so the first thing the user sees is black, not white.
		// Our WM_ERASEBKGND handler returns 1, so GDI never repaints over this.
		glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		glchain_swap_buffers();
	}
	else
	{
		LOG_INFO("Renderer=vulkan: skipping OpenGL context creation (window layer)");
		// Keep the first-visible-pixels-are-black invariant without GL: paint
		// the hidden window's client area once with GDI.
		RECT rc{};
		GetClientRect(g_hWnd, &rc);
		HDC dc = GetDC(g_hWnd);
		if (dc)
		{
			FillRect(dc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
			ReleaseDC(g_hWnd, dc);
		}
	}

	// NOTE: the window is deliberately still HIDDEN here. It is shown once,
	// after Step 6 has applied the fullscreen toggle - see the comment there.
	// (A second glClear/GLSwapBuffers + ShowWindow pair used to sit here; it
	// was a leftover duplicate of the black-frame present a few lines above,
	// and it ran GL calls unconditionally, including in Vulkan mode where no
	// GL context exists.)

	// -------------------------------------------------------------------------
	// Step 4: Save a valid windowedRect for fullscreen restore.
	// This is the actual Window RECT before any fullscreen toggle.
	// -------------------------------------------------------------------------
	RECT wr{};
	if (GetWindowRect(g_hWnd, &wr)) {
		g_windowSetup.windowedRect = FromWin32Rect(wr);
		LOG_INFO("Saved windowedRect before fullscreen: (%d,%d)-(%d,%d)",
			wr.left, wr.top, wr.right, wr.bottom);
	}
	else {
		LOG_ERROR("Failed to get windowedRect before fullscreen");
	}

	// Save a Fullscreen Window RECT so we can use it later.
	// Note: this captures the primary monitor; ToggleBorderlessFullscreen uses
	// Win32_GetNearestMonitorRect at runtime for correct multi-monitor behavior.
	g_windowSetup.screenRect.left   = 0;
	g_windowSetup.screenRect.top    = 0;
	g_windowSetup.screenRect.right  = GetSystemMetrics(SM_CXSCREEN);
	g_windowSetup.screenRect.bottom = GetSystemMetrics(SM_CYSCREEN);

	// -------------------------------------------------------------------------
	// Step 5: Capture client size and apply projection
	// -------------------------------------------------------------------------
	RECT client{};
	if (GetClientRect(g_hWnd, &client)) {
		g_windowSetup.clientWidth  = client.right  - client.left;
		g_windowSetup.clientHeight = client.bottom - client.top;

		LOG_INFO("Windowed Client size: %d x %d", g_windowSetup.clientWidth, g_windowSetup.clientHeight);
	}
	else {
		g_windowSetup.clientWidth = g_windowSetup.clientHeight = 0;
		LOG_ERROR("GetClientRect failed.");
	}
	ViewOrtho(g_windowSetup.clientWidth, g_windowSetup.clientHeight);

	// -------------------------------------------------------------------------
	// Step 6: Now toggle to fullscreen if originally requested
	// -------------------------------------------------------------------------
	//g_windowSetup.borderlessFullscreen = false;
//	if (requestedFullscreen) GetSystemWindow().ToggleBorderlessFullscreen();

	// -------------------------------------------------------------------------
	// PreFullscreenBlackout
	//
	// Steps 4/5 above have already captured the REAL windowed rect and client
	// size from the properly-styled window, so the ALT+ENTER restore path is
	// safe from here on. Now put the still-HIDDEN window into the state it
	// will first be shown in:
	//
	//   - WS_POPUP, no WS_EX_TOPMOST. Borderless, so there is no caption or
	//     frame to flash white - that light DWM frame is exactly what was
	//     visible for the whole delay when the pre-state kept its border.
	//   - Positioned over the target monitor at FULL WIDTH x (HEIGHT - 1).
	//     One pixel short is the entire trick: it is visually indistinguishable
	//     from fullscreen, so the user never sees the desktop, but it is not
	//     an exact screen-sized window, so DWM must composite it rather than
	//     considering it for a direct scanout hand-off. That is what gets the
	//     window composed before the real switch.
	//   - Cleared to black and presented at the new size, so the first visible
	//     pixels are black rather than an unsized or stale buffer.
	//
	// ToggleBorderlessFullscreen then only has to grow it by that one pixel
	// and add topmost, which is invisible.
	// -------------------------------------------------------------------------
	if (requestedFullscreen) {
		if (GetWindowRect(g_hWnd, &s_realWindowedRect))
			s_haveRealWindowedRect = true;

		RECT mon = Win32_GetNearestMonitorRect(g_hWnd);
		if ((mon.right <= mon.left) || (mon.bottom <= mon.top))
			mon = Win32_GetPrimaryMonitorRect();

		const int monW = mon.right - mon.left;
		const int monH = mon.bottom - mon.top;

		SetWindowLong(g_hWnd, GWL_STYLE, WS_POPUP);
		SetWindowLong(g_hWnd, GWL_EXSTYLE, WS_EX_APPWINDOW);
		g_win32WindowState.style   = WS_POPUP;
		g_win32WindowState.exStyle = WS_EX_APPWINDOW;

		SetWindowPos(g_hWnd, HWND_NOTOPMOST,
			mon.left, mon.top,
			monW, (monH > 1) ? (monH - 1) : monH,
			SWP_FRAMECHANGED | SWP_NOACTIVATE);

		// Re-present black at the pre-state size (the earlier black frame was
		// presented at the old windowed size and no longer matches).
		RECT pre{};
		if (GetClientRect(g_hWnd, &pre)) {
			g_windowSetup.clientWidth  = pre.right  - pre.left;
			g_windowSetup.clientHeight = pre.bottom - pre.top;
			ViewOrtho(g_windowSetup.clientWidth, g_windowSetup.clientHeight);
		}
		if (IsOpenGLInitialized()) {
			glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
			glClear(GL_COLOR_BUFFER_BIT);
			glchain_swap_buffers();
		}

		s_pendingFullscreenToggle = true;
		s_fullscreenDelayFrames   = kFullscreenDelayFrames;

		LOG_INFO("Pre-fullscreen blackout: %dx%d at (%d,%d), switching in %d frames",
			monW, (monH > 1) ? (monH - 1) : monH, mon.left, mon.top,
			kFullscreenDelayFrames);
	}

	// -------------------------------------------------------------------------
	// Step 6b: NOW show the window - the first time it is ever visible.
	//
	// The window is created windowed on purpose (GenerateFinalWindowSetup is
	// called with forceWindowed=true) so Steps 4/5 can capture a valid
	// windowedRect and client size for the fullscreen restore path.
	//
	// It is never SHOWN in that bordered windowed state. When fullscreen was
	// requested, Step 6 has already restyled the still-hidden window to the
	// borderless, black, screen-covering pre-state, so the first frame the
	// user ever sees is black and frameless either way - no caption, no light
	// DWM border, no desktop. The real fullscreen switch follows a couple of
	// frames later and is visually a one-pixel change.
	//
	// GetWindowRect/GetClientRect/SetWindowLong/SetWindowPos all work on a
	// hidden window, so Steps 4-6 are unaffected by the window being hidden.
	// -------------------------------------------------------------------------
	ShowWindow(g_hWnd, nCmdShow);
	UpdateWindow(g_hWnd);

	// Claim the top of the topmost band and the foreground. Without this a
	// front-end that is itself topmost stays in front of us - see the comment
	// on the helper. The outcome is logged so a failure on a remote machine
	// can be read straight out of aae_log.txt.
	Win32_LogForegroundOwner(Win32_RaiseToTopmostForeground(g_hWnd)
		? "initial raise - foreground acquired"
		: "initial raise REFUSED by the OS");

	if (wantVulkan)
	{
		// A GDI paint on a hidden window does not survive the show, and under
		// Vulkan no swapchain image has been presented yet, so fill the client
		// area black now that it is visible - otherwise the first visible
		// pixels are an uninitialised (white) client area.
		RECT rc{};
		GetClientRect(g_hWnd, &rc);
		HDC dc = GetDC(g_hWnd);
		if (dc)
		{
			FillRect(dc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
			ReleaseDC(g_hWnd, dc);
		}
	}

	// Assume focus because we just showed the window.
	g_windowSetup.isFocused = true;

	// Now that all subsystems (Window, RawInput, OpenGL) are ready,
	// enforce the cursor trap/hide logic.
	//
	// ALWAYS capture at startup - deliberately NOT the ini/cmdline value.
	// Honouring cursor_clip=0 here meant a stale ini entry started every session
	// with a visible, unconfined pointer, which reads as broken mouse support.
	// Capture-by-default is the product decision (2026-07-29); F9 releases and a
	// click recaptures, so an escape hatch at startup buys nothing.
	GetSystemWindow().EnableCursorClip(true);

	// This sets the High Performance timer.
	TimerInit();
	did_timer = true;

	// Init Emulator Here (argv was built at the top of this function).
	did_emulator = true;
	emulator_init(argc, argv);

	// -------------------------------------------------------------------------
	// Step 7: Main high-speed game loop
	// -------------------------------------------------------------------------
	MSG msg = {};
	while (!done)
	{
		while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE))
		{
			if (msg.message == WM_QUIT)
			{
				done = 1;
				goto exit_main;
			}

			TranslateMessage(&msg);
			DispatchMessage(&msg);
		}
		
		poll_joystick();
		emulator_run();

		// Deferred fullscreen switch: the window has now presented a frame or
		// two from the composed pre-state, so DWM will hand over the display
		// properly. See the notes on s_pendingFullscreenToggle.
		if (s_pendingFullscreenToggle)
		{
			if (--s_fullscreenDelayFrames <= 0)
			{
				s_pendingFullscreenToggle = false;

				GetSystemWindow().ToggleBorderlessFullscreen();

				// ToggleBorderlessFullscreen captured the PRE-STATE rect as
				// the ALT+ENTER restore target. Put the genuine windowed
				// geometry back, or the first ALT+ENTER would "restore" to a
				// borderless screen-sized window instead of a real one.
				if (s_haveRealWindowedRect)
				{
					g_windowSetup.windowedRect = FromWin32Rect(s_realWindowedRect);
					g_windowedFallbackSetup.rect = g_windowSetup.windowedRect;
				}

				Win32_LogForegroundOwner(Win32_RaiseToTopmostForeground(g_hWnd)
					? "deferred fullscreen - foreground acquired"
					: "deferred fullscreen - foreground REFUSED by the OS");
			}
		}


		// If a game requested a switch (ESC-to-GUI or future GUI selection), do it here.
		if (emulator_apply_pending_switch()) {
			// A new game (or GUI) was started. Keep running.
			continue;
		}

		// If the game ended and no switch is pending, this means quit emulator.
		if (done)
		{
			break;
		}
	}

exit_main:
	// Shutdown Emulator, LED service, accessibility, timer, GL, raw input, log.
	shutdown_all();
	// The process result, never WM_QUIT's wParam: a recorded fatal must not be
	// masked, and a normal quit is 0.
	return procres_finish();
}
