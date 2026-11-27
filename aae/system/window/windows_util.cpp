// -----------------------------------------------------------------------------
// windows_util.cpp
//
// Implementation of Win32 window creation, fullscreen handling, and DPI setup
// using a unified WindowConfig structure.
// -----------------------------------------------------------------------------

#include "windows_util.h"
#include "process_result.h"
#include "sys_log.h"
#include "win32/win32_private.h"
#include "utf8conv.h"
// For the UGLY framebuffer clear hacks for temporary vertical vector game artwork
#include "opengl_renderer.h"   // emulator_on_window_resize


// Asks Windows for its real version (RtlGetVersion is not subject to the
// manifest-based lie GetVersionEx tells) and logs the result once. Every
// outcome logs a line, including a version this code does not know.
static WindowsOS DetectOsVersion()
{
	typedef LONG NTSTATUS;
	typedef NTSTATUS(WINAPI* RtlGetVersionPtr)(LPOSVERSIONINFOEXW);

	OSVERSIONINFOEXW osInfo{};
	osInfo.dwOSVersionInfoSize = sizeof(osInfo);

	HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
	auto rtlGetVersion = ntdll
		? reinterpret_cast<RtlGetVersionPtr>(GetProcAddress(ntdll, "RtlGetVersion"))
		: nullptr;
	if (!rtlGetVersion || rtlGetVersion(&osInfo) != 0) {
		LOG_INFO("Windows version: unknown (RtlGetVersion unavailable)");
		return NotFind;
	}

	const unsigned long major = osInfo.dwMajorVersion;
	const unsigned long minor = osInfo.dwMinorVersion;
	const unsigned long build = osInfo.dwBuildNumber;

	WindowsOS os = NotFind;
	const char* name = nullptr;
	if (major == 10 && build >= 22000)      { os = Win11; name = "Windows 11"; }
	else if (major == 10)                   { os = Win10; name = "Windows 10"; }
	else if (major == 6 && minor == 3)      { os = Win8;  name = "Windows 8.1"; }
	else if (major == 6 && minor == 2)      { os = Win8;  name = "Windows 8"; }
	else if (major == 6 && minor == 1)      { os = Win7;  name = "Windows 7"; }

	if (name)
		LOG_INFO("%s (version %lu.%lu, build %lu)", name, major, minor, build);
	else
		LOG_INFO("Windows version: unknown (version %lu.%lu, build %lu)", major, minor, build);
	return os;
}

WindowsOS GetOsVersion()
{
	// The version cannot change while AAE runs: detect and log once.
	static const WindowsOS os = DetectOsVersion();
	return os;
}

static STICKYKEYS g_stickyKeys = { sizeof(STICKYKEYS), 0 };
static TOGGLEKEYS g_toggleKeys = { sizeof(TOGGLEKEYS), 0 };
static FILTERKEYS g_filterKeys = { sizeof(FILTERKEYS), 0 };

// -----------------------------------------------------------------------------
// SaveAndDisableAccessibilityPopups
// Disables StickyKeys, ToggleKeys, and FilterKeys accessibility popups
// by saving the current state and updating system parameters.
// -----------------------------------------------------------------------------
void SaveAndDisableAccessibilityPopups()
{
	// StickyKeys
	SystemParametersInfo(SPI_GETSTICKYKEYS, sizeof(g_stickyKeys), &g_stickyKeys, 0);
	if (g_stickyKeys.dwFlags & SKF_HOTKEYACTIVE) {
		STICKYKEYS sk = g_stickyKeys;
		sk.dwFlags &= ~SKF_HOTKEYACTIVE;
		sk.dwFlags &= ~SKF_CONFIRMHOTKEY;
		SystemParametersInfo(SPI_SETSTICKYKEYS, sizeof(sk), &sk, 0);
	}

	// ToggleKeys
	SystemParametersInfo(SPI_GETTOGGLEKEYS, sizeof(g_toggleKeys), &g_toggleKeys, 0);
	if (g_toggleKeys.dwFlags & TKF_HOTKEYACTIVE) {
		TOGGLEKEYS tk = g_toggleKeys;
		tk.dwFlags &= ~TKF_HOTKEYACTIVE;
		tk.dwFlags &= ~TKF_CONFIRMHOTKEY;
		SystemParametersInfo(SPI_SETTOGGLEKEYS, sizeof(tk), &tk, 0);
	}

	// FilterKeys
	SystemParametersInfo(SPI_GETFILTERKEYS, sizeof(g_filterKeys), &g_filterKeys, 0);
	if (g_filterKeys.dwFlags & FKF_HOTKEYACTIVE) {
		FILTERKEYS fk = g_filterKeys;
		fk.dwFlags &= ~FKF_HOTKEYACTIVE;
		fk.dwFlags &= ~FKF_CONFIRMHOTKEY;
		SystemParametersInfo(SPI_SETFILTERKEYS, sizeof(fk), &fk, 0);
	}
}

// -----------------------------------------------------------------------------
// RestoreAccessibilityPopups
// Restores StickyKeys, ToggleKeys, and FilterKeys settings
// to their original state using previously saved values.
// -----------------------------------------------------------------------------
void RestoreAccessibilityPopups()
{
	SystemParametersInfo(SPI_SETSTICKYKEYS, sizeof(g_stickyKeys), &g_stickyKeys, 0);
	SystemParametersInfo(SPI_SETTOGGLEKEYS, sizeof(g_toggleKeys), &g_toggleKeys, 0);
	SystemParametersInfo(SPI_SETFILTERKEYS, sizeof(g_filterKeys), &g_filterKeys, 0);
}

// -----------------------------------------------------------------------------
// osMessage
// Displays a formatted message box using a UTF-8 format string and ID.
// ID values (e.g., IDOK or IDCANCEL) determine the icon type.
// UTF-8 errors are caught and fallback to ANSI message box.
// -----------------------------------------------------------------------------
void osMessage(int ID, const char* fmt, ...)
{
	int mType = MB_ICONERROR;
	char text[256] = {};
	va_list ap;
	if (!fmt) return;
	va_start(ap, fmt);
	vsnprintf(text, sizeof(text), fmt, ap);
	va_end(ap);

	switch (ID)
	{
	case IDCANCEL: mType = MB_ICONERROR; break;
	case IDOK:     mType = MB_ICONASTERISK; break;
	}

	try {
		std::wstring wideText = win32::Utf8ToUtf16(text);
		std::wstring title = L"Message";

		MessageBoxW(win_get_window(), wideText.c_str(), title.c_str(), MB_OK | mType);
	}
	catch (const win32::Utf8ConversionException& e) {
		std::string fallback = std::string("Encoding Error: ") + e.what();
		MessageBoxA(win_get_window(), fallback.c_str(), "Message", MB_OK | MB_ICONERROR);
	}
}

//========================================================================
// Popup a Windows Error Message, Allegro Style
//========================================================================
void allegro_message(const char* title, const char* message)
{
	// A launching frontend reads stderr and cannot dismiss a modal box:
	// log the notice and hand it to the process-result transport instead.
	if (procres_frontend_mode())
	{
		LOG_ERROR("%s: %s", title ? title : "MESSAGE", message ? message : "");
		procres_message(title ? title : "MESSAGE", message ? message : "");
		return;
	}

	try {
		std::wstring wideTitle = win32::Utf8ToUtf16(title ? title : "Message");
		std::wstring wideMessage = win32::Utf8ToUtf16(message ? message : "");

		// Use MB_TOPMOST to force the box to the top of the Z-order
		MessageBoxW(GetForegroundWindow(), wideMessage.c_str(), wideTitle.c_str(),
			MB_ICONEXCLAMATION | MB_OK | MB_TOPMOST);
	}
	catch (const win32::Utf8ConversionException& e) {
		// Fallback: Show ANSI error message
		std::string fallback = std::string("UTF-8 conversion error: ") + e.what();
		MessageBoxA(GetForegroundWindow(), fallback.c_str(), "Encoding Error",
			MB_OK | MB_ICONERROR | MB_TOPMOST);
	}
}

RECT GetOpenGLScreenRect(HWND hwnd)
{
	RECT client{};
	if (!GetClientRect(hwnd, &client)) {
		LOG_ERROR("GetClientRect failed in GetOpenGLScreenRect");
		return RECT{ 0, 0, 0, 0 };
	}

	POINT topLeft = { client.left, client.top };
	POINT bottomRight = { client.right, client.bottom };

	ClientToScreen(hwnd, &topLeft);
	ClientToScreen(hwnd, &bottomRight);

	RECT glRect;
	glRect.left = topLeft.x;
	glRect.top = topLeft.y;
	glRect.right = bottomRight.x;
	glRect.bottom = bottomRight.y;

	LOG_INFO("OpenGL drawable rect: (%d,%d)-(%d,%d)", glRect.left, glRect.top, glRect.right, glRect.bottom);
	return glRect;
}

// -----------------------------------------------------------------------------
// WindowUtil_UpdateAspect
// Resize and re-center the window to match the given game aspect ratio.
// Computes both client dimensions from scratch using the monitor work area
// so that both landscape (aspect > 1) and portrait (aspect < 1) games are
// sized correctly. Maximizes the larger axis within the work area, then
// derives the other axis from the aspect ratio.
// In borderless fullscreen mode, only the stored aspect ratio is updated
// (the viewport letterboxing handles the rest).
// -----------------------------------------------------------------------------
void WindowUtil_UpdateAspect(float gameAspect)
{
	if (gameAspect <= 0.0f) return;

	auto& ws = GetWindowSetup();
	ws.aspectRatio = gameAspect;

	if (ws.borderlessFullscreen)
	{
		emulator_on_window_resize(ws.clientWidth, ws.clientHeight);
		return;
	}

	// Explicit resolution ([main] screenw/screenh > 0): the user chose this
	// window size, so KEEP it - re-fit the viewport (letterbox) and stop.
	// The unconditional SetWindowPos below is what stomped an explicit size
	// back to the monitor aspect-fit on every game launch, and each stomp
	// fired WM_SIZE + a second resize call = two Vulkan swapchain recreates
	// per launch for a window that never needed to change. Same treatment as
	// the borderless path above, and the same behavior Linux always has.
	if (ws.explicitWindowSize)
	{
		emulator_on_window_resize(ws.clientWidth, ws.clientHeight);
		return;
	}

	HWND hwnd = win_get_window();

	// Compute frame overhead (difference between window rect and client rect)
	int frameW = 0, frameH = 0;
	RECT tmp = { 0, 0, 100, 100 };
	AdjustWindowRectEx(&tmp, GetWin32WindowState().style, FALSE, GetWin32WindowState().exStyle);
	frameW = (tmp.right - tmp.left) - 100;
	frameH = (tmp.bottom - tmp.top) - 100;

	// Get the work area of the monitor the window is currently on
	MONITORINFO mi = { sizeof(MONITORINFO) };
	GetMonitorInfo(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi);
	RECT workArea = mi.rcWork;
	int monW = workArea.right - workArea.left;
	int monH = workArea.bottom - workArea.top;

	// Maximum client area available on this monitor
	int maxClientW = monW - frameW;
	int maxClientH = monH - frameH;

	int clientW, clientH;

	if (gameAspect >= 1.0f)
	{
		// Landscape or square: maximize height, derive width from aspect
		clientH = maxClientH;
		clientW = (int)(clientH * gameAspect);

		// If too wide, clamp width and recompute height
		if (clientW > maxClientW)
		{
			clientW = maxClientW;
			clientH = (int)(clientW / gameAspect);
		}
	}
	else
	{
		// Portrait: maximize height, derive width from aspect
		// (portrait windows are tall and narrow, so height is the
		// constraining dimension in most cases)
		clientH = maxClientH;
		clientW = (int)(clientH * gameAspect);

		// If somehow too wide (very unlikely for portrait), clamp
		if (clientW > maxClientW)
		{
			clientW = maxClientW;
			clientH = (int)(clientW / gameAspect);
		}
	}

	// Compute full window size and center on work area
	int winW = clientW + frameW;
	int winH = clientH + frameH;
	int posX = workArea.left + (monW - winW) / 2;
	int posY = workArea.top + (monH - winH) / 2;

	SetWindowPos(hwnd, nullptr, posX, posY, winW, winH,
		SWP_NOZORDER | SWP_NOACTIVATE);

	// Update stored client dimensions from actual result
	RECT rc;
	GetClientRect(hwnd, &rc);
	ws.clientWidth = rc.right - rc.left;
	ws.clientHeight = rc.bottom - rc.top;

	// Re-fit screen_rect explicitly, exactly as the borderlessFullscreen path
	// above already does.
	//
	// This must NOT be left to the WM_SIZE that SetWindowPos usually raises.
	// screen_rect is built once, inside init_gl's init_one guard, so a game
	// switch never rebuilds it - emulator_on_window_resize is the only thing
	// that re-fits it for the new game's aspect. And WM_SIZE does not fire
	// when the computed size equals the current one, which is exactly what
	// happens launching a game FROM THE GUI at the same aspect: the window
	// does not move, no WM_SIZE arrives, and the game renders with the GUI's
	// fit. Launching the same game directly looked fine because init_gl built
	// screen_rect from that game's values in the first place.
	emulator_on_window_resize(ws.clientWidth, ws.clientHeight);

	// Save the new windowed rect for ALT+ENTER restore
	RECT windowedRect{};
	GetWindowRect(hwnd, &windowedRect);
	ws.windowedRect = FromWin32Rect(windowedRect);

	LOG_INFO("WindowUtil_UpdateAspect: aspect=%.3f client=%dx%d window=%dx%d",
		gameAspect, ws.clientWidth, ws.clientHeight, winW, winH);
}
