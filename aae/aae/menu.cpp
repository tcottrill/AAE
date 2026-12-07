#include "menu.h"
#include "controller_help.h"
#include "setup_wizard.h"
#include "joy_row_text.h"
#include "sys_window.h"
#include "aae_mame_driver.h"
#include "opengl_renderer.h"
#include "vector_fonts.h"
#include "gl_texturing.h"
#include "inptport.h"
#include "analog_map.h"       // AnalogControlCfg / AnalogResolved (STICK MODE, STICK AXIS)
#include "analog_cfg_block.h" // ANALOG_CFG_MAX_CENTRE_SPEED (CENTRE SPEED row)
#include "dial_turns.h"       // dial_original_counts_per_turn (SPINNER 1:1 row)
#include "deftypes.h"
#include "osdepend.h"
#include "os_input.h"
#include "config.h"
#include "aae_video_vk/hdr_math.h"
#include <memory>
#include "aae_video_vk/vulkan_renderer.h"   // vkchain_hdr_status (no Vulkan types)
#include "sys_str.h"   // aae_stricmp
#include "colordefs.h"
#include "mixer.h"
#include "mame_layout.h"      // Layout_ComputeGameAspect (GAME ASPECT menu item)
#ifdef _WIN32
#include "windows_util.h"   // Win32 dialog/monitor helpers
#else
// Linux halves, defined in system/window/linux/linux_main.cpp.
void WindowUtil_UpdateAspect(float gameAspect);
void allegro_message(const char* title, const char* message);
#endif     // WindowUtil_UpdateAspect
#include "sys_log.h"
#include "sys_input.h"        // RawInput_GetMouseCount/Name (multi-mouse menu)
#include "joystick.h"         // joystick_device_count/get_display_name (INPUT DEVICES)
#include "joy_codes.h"        // OSD_JOY_CODE_LAST, joy_code_decode (binding capture)
#include "input_settings.h"   // DEVICES / device page: store, resolve, edit helpers
#include "cal_capture.h"      // device page CALIBRATE state machine
#include "device_class.h"     // joy_class_label, joy_classify
#include "vector_draw.h"      // beam_set_live_redraw (paused picture follows beam settings)
#include "gui/frontend_core.h"   // fe::Style names (FRONTEND STYLE row)

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>
#include <string>
#include <functional>

#include <algorithm>
#include <chrono>             // capture timeout (MenuNowMs)

// Regression guard: this file must never see OpenGL headers. If this fires,
// a render header re-leaked aae_gl.h — fix the header, not this guard.
#ifdef AAE_GL_H_
#error "OpenGL headers leaked into a non-render translation unit"
#endif

void AAE_ApplyAudioVolumesFromConfig(int force);
void setup_ambient(int style);
void init_raster_overlay();
// setup_video_config() is declared in config.h (included above).

// Pull in emulator_is_gui_active() so SaveConfigIfRequired and GetTitleText
// can detect when the menu is being used from the GUI frontend instead of
// during gameplay. In GUI mode all saves go to aae.ini (path 0).
#include "aae_emulator.h"

// ----------------------------------------------------------------------
// Artwork Availability Flag Definitions
// ----------------------------------------------------------------------
// Defaults to 0 (unavailable). Your texture/artwork loading code should
// set these after it attempts to load each art resource.
// See menu.h for full usage instructions.

int g_artworkAvailable = 0;
int g_overlayAvailable = 0;
int g_bezelAvailable   = 0;
int g_artcropAvailable = 0;  // automatically follows g_bezelAvailable in practice

// ----------------------------------------------------------------------
// Internal Configuration, Enums, and Data
// ----------------------------------------------------------------------

namespace {

    enum class MenuID : int {
        None = 0,
        Root = 100,
        Controls = 640,        // CONTROLS: bindings by FOR (menu and system / all games / the game) and SHOW (pad / keyboard)
        AnalogControl = 641,   // one analog control of the running game (opened from CONTROLS, FOR = the game)
        InputDevices = 650,
        StickSettings = 660,   // save group of the per-type stick values (aae.ini [input]); no page of its own
        Devices = 680,
        DevicePage = 681,      // a joystick's screen (FOR switch)
        MousePage = 683,
        Calibrate = 684,       // the CALIBRATE capture's own screen (opened from a device page)
        SpinnerLearn = 685,    // the COUNTS PER TURN learn's own screen (opened from the mouse page)
        TypeDefaults = 686,    // DEFAULTS: GAMEPADS / ARCADE STICKS / ANALOG STICKS (opened from DEVICES)
        DipSwitch = 700,
        Video = 800,
        Audio = 900,
        MonoMonitor = 1000,
        ColorMonitor = 1050,
        VectorMonitor = 1100
    };

    // Constants for Layout
    constexpr float MENU_X          = 225.0f;
    constexpr float MENU_LINE_HEIGHT = 28.0f;
    constexpr int   VISIBLE_ITEMS   = 16;
    constexpr float VALUE_X_OFFSET  = 350.0f;
    // Maximum width of the value column. Values longer than this (long HID
    // device names) marquee-scroll within the field instead of being
    // truncated, so every page keeps the standard left margin. Sized so
    // MENU_X + VALUE_X_OFFSET + VALUE_W_MAX + ARROW_EXTRA + PAD_RIGHT stays
    // inside the 1024-unit overlay.
    constexpr float VALUE_W_MAX     = 370.0f;

    // Visual Styling Constants
    constexpr float TITLE_Y      = 650.0f;
    constexpr float TITLE_GAP    = 20.0f;
    constexpr float FOOTER_GAP   = 25.0f;
    constexpr float POLL_GAP     = 14.0f;
    constexpr float PAD_TOP      = 25.0f;
    constexpr float PAD_BOTTOM   = 25.0f;
    constexpr float PAD_LEFT     = 30.0f;
    constexpr float PAD_RIGHT    = 30.0f;

    constexpr float FONT_SCALE   = 2.0f;
    constexpr float FOOTER_SCALE = 1.6f;
    constexpr float CHAR_PITCH   = 9.5f * FONT_SCALE;
    constexpr float FOOTER_PITCH = 9.5f * FOOTER_SCALE;

    // Extra width allowance for selected < and > arrows + padding
    constexpr float ARROW_EXTRA  = 2.0f * (9.5f * 2.0f) + 10.0f;

    // Gray color used for disabled (unavailable) menu items.
    // Defined here so it can be tuned without hunting through Draw().
    constexpr unsigned int RGB_DISABLED = MAKE_RGBA(100, 100, 100, 255);

    // Key Names Array (256 entries, 12 across)
    const char* key_names[256] = {
        "NULL","LBUTTON","RBUTTON","CANCEL","MBUTTON","XBUTTON1","XBUTTON2","UNDEF","BACKSPACE","TAB","LF","VT",
        "CLEAR","ENTER","UNDEF","UNDEF","SHIFT","CONTROL","MENU","PAUSE","CAPSLOCK","KANA","IME_ON","JUNJA",
        "CANCEL","KANJI","IME_OFF","ESC","CONVERT","NONCONVERT","ACCEPT","MODECHANGE","SPACE","PGUP","PGDN","END",
        "HOME","LEFT","UP","RIGHT","DOWN","SELECT","PRINT","EXECUTE","PRNTSCRN","INSERT","DEL","HELP",
        "0","1","2","3","4","5","6","7","8","9","UNDEF","UNDEF",
        "UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","A","B","C","D","E","F","G",
        "H","I","J","K","L","M","N","O","P","Q","R","S",
        "T","U","V","W","X","Y","Z","LWIN","RWIN","APPS","UNDEF","SLEEP",
        "NUMPAD0","NUMPAD1","NUMPAD2","NUMPAD3","NUMPAD4","NUMPAD5","NUMPAD6","NUMPAD7","NUMPAD8","NUMPAD9","MULTIPLY","ADD",
        "SEPARATOR","SUBTRACT","DECIMAL","DIVIDE","F1","F2","F3","F4","F5","F6","F7","F8",
        "F9","F10","F11","F12","F13","F14","F15","F16","F17","F18","F19","F20",
        "F21","F22","F23","F24","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF",
        "NUMLOCK","SCROLL","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF",
        "UNDEF","UNDEF","UNDEF","UNDEF","LSHIFT","RSHIFT","LCONTROL","RCONTROL","LMENU","RMENU","BROWSER_BACK","BROWSER_FORWARD",
        "BROWSER_REFRESH","BROWSER_STOP","BROWSER_SEARCH","BROWSER_FAVORITES","BROWSER_HOME","VOLUME_MUTE","VOLUME_DOWN","VOLUME_UP","MEDIA_NEXT","MEDIA_PREV","MEDIA_STOP","MEDIA_PLAY_PAUSE",
        "LAUNCH_MAIL","LAUNCH_MEDIA_SELECT","LAUNCH_APP1","LAUNCH_APP2","UNDEF","SEMICOLON","EQUALS","OEM_COMMA","MINUS","PERIOD","SLASH","OEM_3",
        "UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF",
        "UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","LBRACKET","BACKSLASH","RBRACKET",
        "APOSTROPHE","OEM_8","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF","UNDEF",
        "UNDEF","UNDEF","UNDEF","NONE"
    };

    // Safe helper to get key name string from a virtual key code.
    std::string GetKeyName(int keycode) {
        if (keycode >= 0 && keycode < 256) {
            return std::string(key_names[keycode]);
        }
        return "UNKNOWN";
    }

} // end anonymous namespace

// ----------------------------------------------------------------------
// MenuItem Abstraction
// ----------------------------------------------------------------------

struct MenuItem {
    std::string label;

    // Returns the string to display on the right side (value column).
    std::function<std::string()> getValueDisplay;

    // Called when Left (-1) or Right (+1) is pressed.
    std::function<void(int dir)> onAdjust;

    // Called when Enter is pressed.
    std::function<void()> onActivate;

    // Predicates that control whether directional arrows are drawn.
    std::function<bool()> hasLeft;
    std::function<bool()> hasRight;

    // If true, this item opens a submenu or fires a command (renders differently).
    bool isLink = false;

    // If true, this item cannot be adjusted. It is rendered in a dimmed color
    // and no arrows are drawn. Use this for artwork options that did not load.
    bool isDisabled = false;

    // Optional LIVE disabled predicate, re-evaluated every draw/input. Use
    // when the disabled state depends on another setting the user can change
    // without leaving the menu (e.g. COLOR MONITOR SETUP greys out while a
    // RASTER EFFECT texture is selected). Overrides isDisabled when set.
    std::function<bool()> isDisabledFn;

    // Effective disabled state: live predicate if present, else the baked flag.
    bool disabled() const { return isDisabledFn ? isDisabledFn() : isDisabled; }

    // Optional short reason shown after the value when the item is disabled
    // (e.g. "NOT LOADED"). Keep it short -- it has to fit in the value column.
    std::string disabledReason;
    // Optional live replacement for disabledReason (info rows whose text
    // changes while the menu is open, e.g. the Sound menu's ACTIVE row).
    std::function<std::string()> disabledReasonFn;
    std::string reasonText() const { return disabledReasonFn ? disabledReasonFn() : disabledReason; }
    // Optional hint line shown while the item is disabled and selected (default "NOT AVAILABLE").
    std::string disabledHint;

    // ------------------------------------------------------------------
    // Tabbed-menu additions
    // ------------------------------------------------------------------

    // Which SaveConfigIfRequired branch writes this setting. Set by
    // MenuManager::TagItems, not by the builders. A change marks the group
    // dirty and it is saved when the tab, page or menu is left.
    MenuID saveGroup = MenuID::None;

    // Whether the setting is stored for this game or for all games; drawn as
    // a small tag at the right of the row.
    enum class Scope { None, Game, Global };
    Scope scope = Scope::None;

    // Numeric rows: position in the range, 0..1. When set the value is drawn
    // as a line gauge with the number beside it.
    std::function<float()> getFraction;

    // Two-state and option rows: the first button steps to the next value,
    // wrapping. onCycle does it directly when set; otherwise the menu walks
    // onAdjust (see MenuManager::CycleItem).
    bool cycles = false;
    std::function<void()> onCycle;

    // A link that runs a command (RETURN TO GAME, EXIT GAME) rather than
    // opening a page. Only changes the hint and drops the ">>" mark.
    bool isAction = false;

    // A plain item (not a Link) that opens another page but also shows a value
    // (the device and mouse rows on DEVICES). Drawn with the same ">>" marker
    // at the right edge as a link, after its value.
    bool opensPage = false;

    // Optional: the row is drawn highlighted while this returns true (a DEVICES row while its
    // controller is being pressed, so one pad among several can be found). Called once per
    // draw of the row.
    std::function<bool()> isLit;

    // Optional: the row's label flashes while this returns true (a DEVICES row while its
    // controller is being rumbled).
    std::function<bool()> isFlashing;

    // A live display row (-- LIVE --, headings, locked rows): the cursor may stop on it so the list
    // scrolls, but it has no hint and ignores left/right and the buttons.
    bool readOnly = false;

    // A value-column row whose label may use the whole width while its value is empty (the one
    // instruction line of the calibration and spinner learn screens: a long sentence that would
    // otherwise marquee-scroll under the cursor).
    bool wideIfNoValue = false;

    // Footer hint for rows that need their own wording (STICK AXIS). Empty =
    // derived from the row kind.
    std::string footerHint;

    // Key / button binding rows. The first button opens a three-way choice
    // instead of acting at once.
    // A picture setting (beam, CRT) that is tuned by eye. Changing it folds
    // the menu down to a strip along the bottom edge so the game is in view.
    // Set by MenuManager::TagItems.
    bool liveTune = false;

    // A picture setting that cannot be judged on a frozen picture: phosphor
    // trail needs movement, and monitor gain is applied as the game draws
    // each line. While the strip is on one of these a paused game is let run,
    // and paused again when the strip moves off it. Set by TagItems.
    bool needsMotion = false;

    bool isBinding = false;
    std::function<void()> onRebind;
    std::function<void()> onClear;
    std::function<void()> onRestore;

    // ------------------------------------------------------------------
    // Factory: Integer with optional string label list
    // ------------------------------------------------------------------
    static MenuItem Integer(const std::string& name, int* target, int min, int max,
        const std::vector<std::string>& labels = {})
    {
        MenuItem item;
        item.label = name;
        item.getValueDisplay = [target, labels]() {
            if (!labels.empty()) {
                int idx = *target;
                if (idx < 0) idx = 0;
                if (idx >= (int)labels.size()) idx = (int)labels.size() - 1;
                return labels[idx];
            }
            return std::to_string(*target);
        };
        item.onAdjust = [target, min, max](int dir) {
            int newVal = *target + dir;
            if (newVal > max) newVal = max;
            if (newVal < min) newVal = min;
            *target = newVal;
        };
        item.onActivate = []() {};
        item.hasLeft  = [target, min]() { return *target > min; };
        item.hasRight = [target, max]() { return *target < max; };
        if (labels.empty()) {
            // A plain number: show it as a gauge.
            if (max > min)
                item.getFraction = [target, min, max]() {
                    return (float)(*target - min) / (float)(max - min);
                };
        }
        else {
            // Named values: the first button steps through them, wrapping.
            item.cycles = true;
            item.onCycle = [target, min, max]() {
                *target = (*target >= max) ? min : (*target + 1);
            };
        }
        return item;
    }

    // ------------------------------------------------------------------
    // Factory: Float value with step size and format string
    // ------------------------------------------------------------------
    static MenuItem Float(const std::string& name, float* target, float step,
        float min, float max, const char* fmt = "%2.1f")
    {
        MenuItem item;
        item.label = name;
        item.getValueDisplay = [target, fmt]() {
            char buf[32];
            snprintf(buf, 32, fmt, *target);
            return std::string(buf);
        };
        item.onAdjust = [target, step, min, max](int dir) {
            float newVal = *target + (dir * step);
            if (newVal > max) newVal = max;
            if (newVal < min) newVal = min;
            *target = newVal;
        };
        item.onActivate = []() {};
        item.hasLeft  = [target, min]() { return *target > min; };
        item.hasRight = [target, max]() { return *target < max; };
        if (max > min)
            item.getFraction = [target, min, max]() { return (*target - min) / (max - min); };
        return item;
    }

    // ------------------------------------------------------------------
    // Factory: Boolean (int 0/1) shown as NO/YES
    // ------------------------------------------------------------------
    static MenuItem Bool(const std::string& name, int* target) {
        return Integer(name, target, 0, 1, { "NO", "YES" });
    }

    // ------------------------------------------------------------------
    // Factory: Boolean that is conditionally disabled when art is absent.
    // availableFlag  - pointer to the g_xxxAvailable flag from menu.h.
    //                  When *availableFlag == 0 the item is disabled.
    // unavailText    - short string shown in value column when disabled.
    // ------------------------------------------------------------------
    static MenuItem BoolWithAvailability(const std::string& name, int* target,
        const int* availableFlag,
        const std::string& unavailText = "NOT LOADED")
    {
        // Build a normal Bool item first, then decorate it.
        MenuItem item = Bool(name, target);

        // Capture the flag pointer so we can query it at draw/adjust time.
        // We do NOT use a lambda that re-evaluates the flag in getValueDisplay
        // because the disabled state is applied at the top level in Draw().
        // Instead we store the flag and the reason, and BuildVideoMenu will
        // call this at item-build time to bake in the current state.
        if (*availableFlag == 0) {
            item.isDisabled     = true;
            item.disabledReason = unavailText;
        }

        return item;
    }

    // ------------------------------------------------------------------
    // Factory: String cycling through a list of options
    // ------------------------------------------------------------------
    static MenuItem String(const std::string& name, std::string* target,
        const std::vector<std::string>& options,
        std::function<void(const std::string&)> onChange = nullptr)
    {
        MenuItem item;
        item.label = name;
        item.getValueDisplay = [target]() { return *target; };

        item.onAdjust = [target, options, onChange](int dir) {
            if (options.empty()) return;
            int idx = 0;
            for (int i = 0; i < (int)options.size(); ++i) {
                if (options[i] == *target) { idx = i; break; }
            }
            idx += dir;
            if (idx < 0) idx = 0;
            if (idx >= (int)options.size()) idx = (int)options.size() - 1;
            *target = options[idx];
            if (onChange) onChange(*target);
        };

        item.onActivate = []() {};

        // The first button steps to the next option, wrapping. Done as one
        // move so onChange (which may load a texture or resize the window)
        // runs once, not once per option on the way round.
        item.cycles = true;
        item.onCycle = [target, options, onChange]() {
            if (options.empty()) return;
            int idx = -1;
            for (int i = 0; i < (int)options.size(); ++i) {
                if (options[i] == *target) { idx = i; break; }
            }
            idx = (idx + 1) % (int)options.size();
            *target = options[idx];
            if (onChange) onChange(*target);
        };

        item.hasLeft = [target, options]() {
            if (options.empty()) return false;
            for (int i = 0; i < (int)options.size(); ++i) {
                if (options[i] == *target) return i > 0;
            }
            return false;
        };

        item.hasRight = [target, options]() {
            if (options.empty()) return false;
            for (int i = 0; i < (int)options.size(); ++i) {
                if (options[i] == *target) return i < (int)options.size() - 1;
            }
            return false;
        };

        return item;
    }

    // ------------------------------------------------------------------
    // Factory: Link / Command (opens submenu or fires action)
    // ------------------------------------------------------------------
    static MenuItem Link(const std::string& name, std::function<void()> action) {
        MenuItem item;
        item.label = name;
        item.isLink = true;
        item.getValueDisplay = []() { return ""; };
        item.onAdjust    = [](int) {};
        item.onActivate  = action;
        item.hasLeft     = []() { return false; };
        item.hasRight    = []() { return false; };
        return item;
    }

    // ------------------------------------------------------------------
    // Factory: Permanently disabled placeholder item.
    //
    // Use this for settings that exist in the config struct and are saved/
    // loaded correctly, but whose runtime effect is not yet implemented.
    // The item is grayed out and always shows "DISABLED" in the value
    // column. No arrows are drawn and no adjustment is possible.
    // Swap back to Integer/Bool factories once the feature is wired up.
    // ------------------------------------------------------------------
    static MenuItem Disabled(const std::string& name)
    {
        MenuItem item;
        item.label = name;
        item.isDisabled = true;
        item.disabledReason = "DISABLED";
        item.getValueDisplay = []() { return std::string("DISABLED"); };
        item.onAdjust = [](int) {};
        item.onActivate = []() {};
        item.hasLeft = []() { return false; };
        item.hasRight = []() { return false; };
        return item;
    }
};  


// ----------------------------------------------------------------------
// MenuManager (Singleton)
// ----------------------------------------------------------------------

class MenuManager {
public:
    static MenuManager& Instance() {
        static MenuManager instance;
        return instance;
    }

    // Public interface matching the legacy free-function calls
    int  GetStatus() const  { return m_showMenu; }
    void SetStatus(int on);
    // 100 (MenuID::Root) at tab level, the page's id inside a sub-page. The
    // caller in msg_loop only asks "> 100?" to choose between "go back one
    // level" and "close the menu".
    int  GetLevel() const {
        // The live tuning strip counts as a level even on a tab, so that
        // "back" folds it away instead of closing the menu.
        if (m_page == MenuID::None)
            return static_cast<int>(MenuID::Root) + (m_strip ? 1 : 0);
        return static_cast<int>(m_page);
    }
    bool StripActive() const { return m_showMenu && m_strip; }
    void SetLevelTop();
    void NavigateBack();

    void Draw();

    void Navigate(int dir); // Up/Down
    void Adjust(int dir);   // Left/Right
    void Select();          // Enter / first button
    void ChangeTab(int dir); // shoulder buttons, or Left/Right on the tab bar

    bool IsPolling() const  { return m_isPolling; }
    bool MousePageOpen() const { return m_page == MenuID::MousePage; }
    void PollInput();
    // Per frame while the menu is open: rebuilds or leaves a DEVICES screen when a device is plugged in
    // or removed, or its FOR switch or the ADVANCED switch changed.
    void CheckStickTestDevices();

private:
    MenuManager() = default;

    // The tabs across the top. Game is left out in the GUI frontend.
    enum class Tab : int { Quick = 0, Video, Monitor, Sound, Input, Game, Count };

    // State
    int    m_showMenu      = 0;
    std::vector<Tab> m_tabs;            // tabs shown this session, in order
    int    m_tabIndex      = 0;         // index into m_tabs
    bool   m_focusTabs     = false;     // cursor is on the tab bar, not in the list
    MenuID m_page          = MenuID::None;   // open sub-page; None at tab level
    int    m_tabCursor[static_cast<int>(Tab::Count)] = {};   // remembered row per tab
    std::vector<MenuItem> m_items;
    int    m_selectedIndex = 0;
    int    m_scrollOffset  = 0;

    // Settings groups changed since the last save (see MarkDirty).
    std::vector<MenuID> m_dirty;

    // Key/joy polling state for input assignment screens
    bool   m_isPolling      = false;
    bool   m_pollingIsJoy   = false;
    // Joystick capture only accepts a button once every pad button has been
    // seen released since the capture began. The pad's A press that selects
    // the row is still held on the frame polling starts (select runs in
    // msg_loop, PollInput later the same frame in do_the_menu), so without
    // this the row would bind to A instantly.
    bool   m_pollArmed      = false;
    std::function<void(int code)> m_inputAssignmentHandler;
    // A capture cancels itself after POLL_TIMEOUT_MS, so a user with no
    // keyboard (no ESC) is never stuck in one.
    bool   m_wasPolling     = false;
    double m_pollStartMs    = 0.0;

    // STICK AXIS "move the axis" capture. It rides on m_isPolling (so the pad
    // menu shortcuts and the stick are masked while it runs) but has its own
    // state and its own PollAxisCapture. Cleared in StopModes.
    bool   m_capAxis        = false;
    bool   m_capSettling    = false;     // bound; waiting for the stick to come back
    double m_capSettleMs    = 0.0;
    bool   m_capAdStick     = false;     // analog stick control: stick axes only, no triggers
    bool   m_capBackArmed   = false;     // pad B seen released since the capture began
    int    m_capPort        = -1;
    bool   m_capHave[MAX_JOYSTICKS] = {};
    float  m_capRaw[MAX_JOYSTICKS][MAX_JOYSTICK_STICKS][MAX_JOYSTICK_AXIS] = {};
    float  m_capTrig[MAX_JOYSTICKS][2] = {};
    std::string m_capNote;               // footer message after a refused capture
    double m_capNoteUntilMs = 0.0;
    void StartAxisCapture(int port, bool adStick);
    void PollAxisCapture();
    void EndAxisCapture();

    // CALIBRATE capture, on its own page (MenuID::Calibrate). Like the axis capture it rides on
    // m_isPolling / m_pollingIsJoy (pad shortcuts, the stick and the tabs are masked while it runs)
    // and has its own Start/Poll/End. The learning itself is the CalCapture state machine. The
    // page exists only while the capture runs; every way off it goes through StopModes (flags and
    // capture state cleared) or EndCalCapture (which does the same through TransitionTo).
    bool        m_calActive     = false;
    CalCapture  m_cal;
    int         m_calJoy        = -1;
    std::string m_calId;                 // the device the capture started on (slot reuse check)
    double      m_calLastMs     = 0.0;   // for the per-frame dt
    // Release-first arming, one per way of pressing: button 0 (finish), button 1 (cancel), the menu
    // select key (finish) and the menu pad's B (cancel). Each is armed once its input has been seen up.
    bool        m_calArmedA     = false;
    bool        m_calArmedB     = false;
    bool        m_calArmedSel   = false;
    bool        m_calBackArmed  = false;
    bool        m_calPrevA      = false;
    bool        m_calPrevB      = false;
    bool        m_calPrevSel    = false;
    double      m_calEarlyUntilMs = 0.0; // MOVE THE STICK FIRST is shown until this time
    // Result rows shown first on the device page the capture returns to (m_calKeepStatus lets that
    // one deliberate rebuild keep them; see EndCalCapture).
    std::string m_calStatus;
    int         m_calOfferDz    = 0;     // suggested dead zone percent; 0 = no offer row
    int         m_calOfferRow   = -1;
    bool        m_calKeepStatus = false;
    void StartCalCapture(int j);
    void PollCalCapture();
    void EndCalCapture(bool showResult);
    void ApplyCalResult(int j);
    std::string CalInstruction() const;
    int  FindRowByLabel(const char* label) const;

    // Mouse page COUNTS PER TURN learn (SPINNER 1:1), on its own page (MenuID::SpinnerLearn): turn
    // the spinner one full turn, confirm with the mouse's left button or the select key. Rides on
    // m_isPolling like the capture above; it reads that mouse's counts itself each frame
    // (read-and-reset is fine inside the menu).
    bool        m_learnActive     = false;
    std::string m_learnPath;             // the mouse the learn started on
    std::string m_learnName;
    int         m_learnSum        = 0;   // signed net X counts so far
    bool        m_learnArmed      = false;   // the left button seen released since the start
    bool        m_learnSelArmed   = false;   // the select key seen released since the start
    bool        m_learnBackArmed  = false;   // menu pad B seen released since the start
    bool        m_learnPrevSel    = false;
    bool        m_learnPrevBtn    = false;
    double      m_learnEarlyUntilMs = 0.0;   // TURN THE SPINNER FIRST is shown until this time
    std::string m_learnStatus;           // LEARNED n, shown first on the mouse page it returns to
    bool        m_learnKeepStatus = false;
    void StartMouseLearn(const std::string& path, const std::string& name);
    void PollMouseLearn();
    void EndMouseLearn(bool showResult);
    std::string LearnInstruction() const;

    // REBIND / CLEAR / RESTORE DEFAULT box for the selected binding row.
    bool   m_choiceOpen     = false;
    int    m_choiceIndex    = 0;

    // Live tuning strip: the menu folded down to the one picture setting
    // being adjusted. Folds back out on select, back, or STRIP_IDLE_MS
    // without input.
    bool   m_strip          = false;
    double m_stripStampMs   = 0.0;
    // The strip let a paused game run (see MenuItem::needsMotion) and owes
    // it a pause when it moves on.
    bool   m_autoUnpaused   = false;

    // Menu Builders
    void BuildTabList();
    void RebuildCurrentMenu();
    void BuildQuickTab();
    void BuildMonitorTab();
    void BuildInputTab();
    void BuildGameTab();
    void BuildVideoMenu();
    void BuildVectorMonitorMenu();
    void BuildMonoMonitorMenu();
    void BuildColorMonitorMenu();
    void BuildSoundMenu();
    void BuildDipSwitchMenu();
    void BuildAnalogControlMenu();
    int  m_analogEntry = -1;                 // the analog control's primary entry number in Machine->input_ports
    int  m_analogPort = -1;                  // its input_analog[] ordinal (analog_control_cfg index)
    int  m_controlsReturnRow = 0;            // CONTROLS row the control's screen was opened from
    void ReturnToControls();                 // leave a control's screen for CONTROLS, cursor on its row
    void BuildInputDevicesMenu();
    void BuildTypeDefaultsMenu();
    void AddStickTestRows(int joyIndex);     // one device's live rows (the -- LIVE -- section of its screen)
    void BuildDevicesMenu();
    void BuildDevicePageMenu();
    void BuildMousePageMenu();
    void BuildCalibrateMenu();
    void BuildSpinnerLearnMenu();
    unsigned long long m_stickTestSig = 0;   // devices the DEVICES screens were built for
    unsigned long long m_mouseSig = 0;       // mice (and the ADVANCED switch) the DEVICES / mouse pages were built for
    std::string m_mousePagePath;             // device path of the mouse the mouse page shows; "" = none
    int m_mouseLiveX = 0, m_mouseLiveY = 0;  // that mouse's counts in the last frame (MOVEMENT row); read only while its page is open
    int  m_devicePageStartRow = -1;          // row the cursor lands on when the device page opens; -1 = first
    int  m_devicePageJoy = -1;             // joy index the device page shows; -1 = none
    bool m_deviceForGame = false;          // the FOR switch of the joystick screen: false = ALL GAMES, true = the running game
    bool m_deviceBuiltForGame = false;     // the position the rows on screen were built for (a mismatch rebuilds)
    void AddTwoPressRow(const char* label, const std::string& hint, MenuID group, std::function<void()> act);
    JoyClass m_defaultsClass = JoyClass::Gamepad;  // type the DEFAULTS screen was opened for
    // CONTROLS: FOR and SHOW at the top, the binding list they select, RESET THESE CONTROLS last.
    void BuildControlsMenu();
    MenuItem MakeGlobalBindingRow(struct ipd* in, bool isJoystick, const std::string& hint);
    MenuItem MakeLocalBindingRow(InputPort* in, bool isJoystick, const std::string& label, const std::string& hint);
    int  m_controlsFor = 1;                  // FOR: 0 MENU AND SYSTEM, 1 ALL GAMES, 2 the running game
    bool m_controlsKeyboard = false;         // SHOW: false = PAD BUTTONS, true = KEYBOARD (kept for the session)
    int  m_controlsBuiltFor = -1;            // the positions the rows on screen were built for (a mismatch rebuilds)
    bool m_controlsBuiltKeyboard = false;
    std::vector<MenuItem> BuildItemsFor(MenuID src);
    void PushPicked(const std::vector<MenuItem>& src, const char* label);
    void TagItems(size_t first, MenuID group);
    void AddResetRow(MenuID group, const char* label);

    // Helpers
    Tab  CurrentTab() const;
    const char* TabName(Tab t) const;
    void TransitionTo(MenuID newId);
    void StopModes();
    void LeavePage();
    void MarkDirty(MenuID group);
    void FlushDirty();
    void AfterChange(const MenuItem& it);
    void CycleItem(const MenuItem& it);
    void SaveConfigIfRequired(MenuID fromId);
    // Kept as a no-op: item lambdas written for the old auto-sized box still
    // call it. The new frame has a fixed size.
    void RecalculateLayout() {}

    std::string GetTitleText() const;
    std::string FooterHint() const;
    void DrawRows();
    void DrawChoice();
    void DrawStrip();
    void UpdateAutoPause();
    void EnterStrip();
    void StripStep(int dir);
};

// ----------------------------------------------------------------------
// MenuManager Implementation
// ----------------------------------------------------------------------

namespace {

    double MenuNowMs() {
        using namespace std::chrono;
        return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
    }

    // What the running game draws on. 0 in the GUI frontend's own driver is
    // possible, which is why callers also ask emulator_is_gui_active().
    int MenuVideoAttr() {
        return (Machine && Machine->drv) ? Machine->drv->video_attributes : 0;
    }

    // Which save branch writes a setting decides whether it is stored for
    // this game or for all games; this mirrors SaveConfigIfRequired. From the
    // GUI frontend everything is a global default.
    MenuItem::Scope ScopeFor(MenuID group, const std::string& label) {
        if (group == MenuID::None) return MenuItem::Scope::None;
        if (label == "HDR STATUS" || label == "ACTIVE" || label == "HDR RESET TO DEFAULTS")
            return MenuItem::Scope::None;
        if (emulator_is_gui_active() || group == MenuID::InputDevices)
            return MenuItem::Scope::Global;
        if (group == MenuID::Video) {
            static const char* const kGlobal[] = {
                "FULLSCREEN", "RENDERER", "VSYNC", "RESOLUTION", "PRIORITY", "KB LEDS",
                "FRONTEND STYLE", "FRONTEND FILTER", "HIDE CLONES" };
            for (const char* g : kGlobal)
                if (label == g) return MenuItem::Scope::Global;
            return MenuItem::Scope::Game;
        }
        if (group == MenuID::Audio) {
            if (label == "AUDIO FILTER" || label == "OUTPUT MODE")
                return MenuItem::Scope::Global;
            return MenuItem::Scope::Game;
        }
        return MenuItem::Scope::Game;
    }

    constexpr double POLL_TIMEOUT_MS = 5000.0;
    // CALIBRATE needs time to let go and then move to every stop; it still
    // gives up by itself so a user with no keyboard is never stuck in it.
    constexpr double CAL_TIMEOUT_MS = 90000.0;
    // How long "MOVE THE STICK FIRST" / "TURN THE SPINNER FIRST" stays up after a refused finish.
    constexpr double CAL_EARLY_MS = 1500.0;
    // How long the live tuning strip stays up with no input.
    constexpr double STRIP_IDLE_MS = 4000.0;

} // end anonymous namespace

void MenuManager::BuildTabList() {
    m_tabs.clear();
    m_tabs.push_back(Tab::Quick);
    m_tabs.push_back(Tab::Video);
    m_tabs.push_back(Tab::Monitor);
    m_tabs.push_back(Tab::Sound);
    m_tabs.push_back(Tab::Input);
    // DIP switches, reset and exit belong to a running game.
    if (!emulator_is_gui_active())
        m_tabs.push_back(Tab::Game);
    if (m_tabIndex < 0 || m_tabIndex >= (int)m_tabs.size())
        m_tabIndex = 0;
}

MenuManager::Tab MenuManager::CurrentTab() const {
    if (m_tabs.empty()) return Tab::Quick;
    return m_tabs[std::clamp(m_tabIndex, 0, (int)m_tabs.size() - 1)];
}

const char* MenuManager::TabName(Tab t) const {
    switch (t) {
    case Tab::Quick:   return "QUICK";
    case Tab::Video:   return "VIDEO";
    case Tab::Monitor:
        // Named for what it holds: the beam settings for a vector game (and
        // in the frontend, where they are the defaults), the CRT settings
        // for a raster game.
        return (emulator_is_gui_active() || (MenuVideoAttr() & VIDEO_TYPE_VECTOR) ||
                MenuVideoAttr() == 0) ? "VECTOR" : "MONITOR";
    case Tab::Sound:   return "SOUND";
    case Tab::Input:   return "INPUT";
    case Tab::Game:    return "GAME";
    default:           return "";
    }
}

// Cancel a pending key/button capture and close the binding choice box.
void MenuManager::StopModes() {
    m_isPolling = false;
    m_capAxis = false;
    m_capSettling = false;
    m_calActive = false;       // closing the menu or changing page writes nothing
    m_learnActive = false;
    m_learnStatus.clear();
    m_calStatus.clear();
    m_calOfferDz = 0;
    m_inputAssignmentHandler = nullptr;
    m_choiceOpen = false;
    m_strip = false;
    UpdateAutoPause();   // the strip is gone: give back a pause it lifted
}

// Phosphor trail and monitor gain only show on a moving picture. While the
// strip is on one of them, a paused game is let run; the pause is put back
// the moment the strip moves to another setting, folds away, or the menu
// closes. A game that was not paused is left alone throughout.
void MenuManager::UpdateAutoPause() {
    const bool want = m_showMenu && m_strip &&
        m_selectedIndex >= 0 && m_selectedIndex < (int)m_items.size() &&
        m_items[m_selectedIndex].needsMotion;

    if (want && paused && !m_autoUnpaused) {
        emulator_set_paused(0);
        m_autoUnpaused = true;
    }
    else if (!want && m_autoUnpaused) {
        emulator_set_paused(1);
        m_autoUnpaused = false;
    }
}

void MenuManager::EnterStrip() {
    m_strip = true;
    m_stripStampMs = MenuNowMs();
}

// In the strip, up/down step to the neighbouring picture setting without
// bringing the full menu back, so glow, trail, width and gain can be tuned
// in one pass.
void MenuManager::StripStep(int dir) {
    const int count = (int)m_items.size();
    if (count == 0) return;
    const int step = (dir < 0) ? -1 : 1;
    int i = m_selectedIndex;
    for (int n = 0; n < count; ++n) {
        i = ((i + step) % count + count) % count;
        if (m_items[i].liveTune && !m_items[i].disabled()) {
            m_selectedIndex = i;
            break;
        }
    }
    m_stripStampMs = MenuNowMs();
}

// A setting in `group` was changed: remember to write that group out. Saving
// only what was touched matters now that the menu opens on QUICK -- writing
// every group on every visit would pin each game's ini to the current values
// just for opening the menu.
void MenuManager::MarkDirty(MenuID group) {
    if (group == MenuID::None) return;
    if (std::find(m_dirty.begin(), m_dirty.end(), group) == m_dirty.end())
        m_dirty.push_back(group);
}

void MenuManager::FlushDirty() {
    // Copy first: a save routine must not be able to grow the list under us.
    const std::vector<MenuID> groups = m_dirty;
    m_dirty.clear();
    for (MenuID g : groups)
        SaveConfigIfRequired(g);
}

// The binding, DIP switch and analog pages edit the input port tables in
// place, with no per-row hook, so they are written whenever the page is left.
void MenuManager::LeavePage() {
    switch (m_page) {
    case MenuID::DipSwitch:  case MenuID::AnalogControl:
    case MenuID::Controls:
        SaveConfigIfRequired(m_page);
        break;
    case MenuID::DevicePage: case MenuID::MousePage:
        SaveConfigIfRequired(m_page);   // writes input_devices.ini if an edit left it dirty
        break;
    case MenuID::Devices:
        // Only the file; 4-WAY GATE is written through the dirty group (MarkDirty).
        input_settings_save();
        break;
    default:
        break;
    }
}

void MenuManager::SetStatus(int on) {
    if (m_showMenu != on) {
        if (on) {
            // Opening: always start on QUICK, with the cursor on the tab bar
            // and not on a row. QUICK's first row is the volume, and with the
            // cursor there a left or right meant for the tabs changed the
            // volume every time the menu was opened. Down enters the list.
            BuildTabList();
            m_tabIndex = 0;
            for (int& c : m_tabCursor) c = 0;
            m_page = MenuID::None;
            m_focusTabs = true;
            m_selectedIndex = 0;
            m_scrollOffset = 0;
            m_dirty.clear();
            StopModes();
            RebuildCurrentMenu();
        }
        else {
            // Closing: write whatever was changed.
            SetLevelTop();
        }
    }
    m_showMenu = on;
    // While the menu is open a paused vector game is redrawn every frame
    // from its retained beams, so beam settings show on the paused picture.
    beam_set_live_redraw(on != 0);
}

// Back to tab level, saving anything pending. Called on its own by msg_loop
// just before it closes the menu.
void MenuManager::SetLevelTop() {
    StopModes();
    if (m_page != MenuID::None) {
        LeavePage();
        m_page = MenuID::None;
        m_selectedIndex = m_tabCursor[static_cast<int>(CurrentTab())];
        m_scrollOffset = 0;
    }
    FlushDirty();
    m_focusTabs = false;
    RebuildCurrentMenu();
}

// Go back ONE level. Used by ESC / the second button while the menu is open
// and inside a sub-page (msg_loop closes the menu itself at tab level). A
// binding choice box counts as a level: back closes it and stays on the page.
void MenuManager::NavigateBack() {
    if (m_choiceOpen) {
        m_choiceOpen = false;
        return;
    }
    if (m_strip) {
        m_strip = false;     // fold the strip back out to the full menu
        return;
    }
    StopModes();
    if (m_page == MenuID::AnalogControl) {
        ReturnToControls();     // one level up is CONTROLS, not the tab
        return;
    }
    if (m_page != MenuID::None) {
        LeavePage();
        FlushDirty();
        m_page = MenuID::None;
        // Land on the row that opened the page.
        m_selectedIndex = m_tabCursor[static_cast<int>(CurrentTab())];
        m_scrollOffset = 0;
        RebuildCurrentMenu();
    }
}

// Open a sub-page.
void MenuManager::TransitionTo(MenuID newId) {
    StopModes();
    FlushDirty();
    if (m_page == MenuID::None)
        m_tabCursor[static_cast<int>(CurrentTab())] = m_selectedIndex;
    else
        LeavePage();
    m_page = newId;
    m_selectedIndex = 0;
    m_scrollOffset  = 0;
    m_focusTabs     = false;
    m_devicePageStartRow = -1;
    RebuildCurrentMenu();
    // The device page opens on its DEAD ZONE row (set by its builder); other pages on the first row.
    if (newId == MenuID::DevicePage && m_devicePageStartRow > 0 &&
        m_devicePageStartRow < (int)m_items.size())
        m_selectedIndex = m_devicePageStartRow;
}

// From an analog control's screen back to CONTROLS (TransitionTo saves what was edited), with the
// cursor on the control's row.
void MenuManager::ReturnToControls() {
    const int row = m_controlsReturnRow;
    TransitionTo(MenuID::Controls);
    if (!m_items.empty())
        m_selectedIndex = std::clamp(row, 0, (int)m_items.size() - 1);
}

// Step to the next or previous tab, wrapping. Tab level only.
void MenuManager::ChangeTab(int dir) {
    if (m_isPolling || m_choiceOpen || m_strip || m_page != MenuID::None || m_tabs.empty())
        return;
    FlushDirty();
    m_tabCursor[static_cast<int>(CurrentTab())] = m_selectedIndex;
    const int n = (int)m_tabs.size();
    m_tabIndex = ((m_tabIndex + (dir < 0 ? -1 : 1)) % n + n) % n;
    m_selectedIndex = m_tabCursor[static_cast<int>(CurrentTab())];
    m_scrollOffset = 0;
    RebuildCurrentMenu();
}

static JoyClass AutoClassOf(int j);   // defined with the device screen helpers below
static std::string RunningGameName();
static InputPort* FindAnalogEntry(int entry, int* portOut);

// "JOY n  <display name>": the CALIBRATE screen title.
static std::string DeviceLabel(int j) {
    const char* nm = joystick_get_display_name(j);
    return "JOY " + std::to_string(j + 1) + "  " + (nm ? nm : "?");
}

// "MOUSE n  <name>" for mouse index i (n is 1-based, like the PLAYERS rows).
static std::string MouseLabel(int i) {
    const char* nm = RawInput_GetMouseName(i);
    return "MOUSE " + std::to_string(i + 1) + "  " + (nm ? nm : "?");
}

// Title shown in place of the tab bar while a sub-page is open.
std::string MenuManager::GetTitleText() const {
    switch (m_page) {
    case MenuID::MonoMonitor:   return "MONO MONITOR (B/W RASTER)";
    case MenuID::ColorMonitor:  return "COLOR MONITOR (SHADOW MASK)";
    case MenuID::VectorMonitor: return "VECTOR MONITOR";
    case MenuID::Controls:      return "CONTROLS";
    case MenuID::AnalogControl: {
        // "<GAME>  <control name>", kept to what fits beside the panel edge.
        int port = -1;
        const InputPort* in = FindAnalogEntry(m_analogEntry, &port);
        std::string ctl = in ? input_port_name(in) : "CONTROL";
        for (char& ch : ctl) ch = (char)std::toupper((unsigned char)ch);
        std::string game = RunningGameName();
        const size_t room = 44 - 2 - ctl.size();
        if (game.size() > room) game.resize(room);
        return game.empty() ? ctl : game + "  " + ctl;
    }
    case MenuID::InputDevices:  return "PLAYERS";
    case MenuID::Devices:       return "DEVICES";
    case MenuID::TypeDefaults:
        return m_defaultsClass == JoyClass::Gamepad ? "DEFAULTS: GAMEPADS"
             : m_defaultsClass == JoyClass::Arcade  ? "DEFAULTS: ARCADE STICKS"
                                                    : "DEFAULTS: ANALOG STICKS";
    case MenuID::DevicePage: {
        // The display name and the device's type, kept to what fits beside the panel edge.
        const int j = m_devicePageJoy;
        if (!(j >= 0 && j < MAX_JOYSTICKS && j < num_joysticks && joystick_is_connected(j)))
            return "DEVICE";
        const ResolveOut* r = input_settings_device(j);
        const std::string type = joy_class_label(r ? r->shape.cls : AutoClassOf(j));
        const char* nm = joystick_get_display_name(j);
        std::string name = nm ? nm : "?";
        const size_t room = 44 - 2 - type.size();
        if (name.size() > room) name.resize(room);
        return name + "  " + type;
    }
    case MenuID::MousePage: {
        const int mi = m_mousePagePath.empty() ? -1 : RawInput_FindMouseByPath(m_mousePagePath.c_str());
        if (mi < 0) return "MOUSE";
        const char* nm = RawInput_GetMouseName(mi);
        std::string name = nm ? nm : "?";
        if (name.size() > 44 - 7) name.resize(44 - 7);
        return name + "  MOUSE";
    }
    case MenuID::Calibrate: {
        std::string t = (m_calJoy >= 0 && m_calJoy < MAX_JOYSTICKS &&
                         m_calJoy < num_joysticks && joystick_is_connected(m_calJoy))
            ? "CALIBRATE  " + DeviceLabel(m_calJoy) : std::string("CALIBRATE");
        if (t.size() > 44) t.resize(44);
        return t;
    }
    case MenuID::SpinnerLearn: {
        const int mi = m_learnPath.empty() ? -1 : RawInput_FindMouseByPath(m_learnPath.c_str());
        std::string t = mi >= 0 ? "LEARN  " + MouseLabel(mi) : std::string("LEARN");
        if (t.size() > 44) t.resize(44);
        return t;
    }
    case MenuID::DipSwitch:     return "DIP SWITCHES";
    default:                    return "";
    }
}

void MenuManager::SaveConfigIfRequired(MenuID fromId) {
    // When the menu is used from the GUI frontend (no game running), treat all
    // saves as global -- write everything to aae.ini (path 0). This prevents
    // settings from accidentally going to gui.ini and also makes the intent
    // clear: editing video/audio from the GUI sets the global defaults.
    const bool inGui = emulator_is_gui_active();

    if (fromId == MenuID::Video) {
        // Global display options always go to aae.ini (path 0).
        // Window mode saves from the LIVE state (covers ALT+ENTER changes
        // made outside the menu) and always globally -- never per-game.
        my_set_config_int("window", "fullscreen",
            GetWindowSetup().borderlessFullscreen ? 1 : 0, 0);
        my_set_config_string("main", "game_aspect",
            config.game_aspect ? config.game_aspect : "AUTO", inGui ? 0 : gamenum);
        // Renderer is a machine-level choice and always global (path 0).
        // The PENDING value is what gets written - the live one never changes
        // mid-session (see BuildVideoMenu's RENDERER item).
        my_set_config_string("main", "renderer",
            (config.renderer_pending == RENDERER_VULKAN) ? "vulkan" : "opengl", 0);
        // DVG engine: per game, and only written when changed so that merely
        // visiting the menu doesn't pin every game to the current global.
        // Once written for this game, keep writing: switching back to the
        // live value must overwrite the change saved on an earlier exit.
        static int s_dvgSavedGame = -1;
        if (!inGui && config.dvg_engine_selectable &&
            (config.dvg_engine_pending != config.dvg_engine || s_dvgSavedGame == gamenum)) {
            my_set_config_string("main", "dvg_engine",
                (config.dvg_engine_pending == DVG_ENGINE_VECSIM) ? "vecsim" : "mame", gamenum);
            s_dvgSavedGame = gamenum;
        }
        // DISPLAY SYNC: per game, same only-when-changed rule as DVG ENGINE.
        static int s_syncSavedGame = -1;
        if (!inGui && config.display_sync_selectable &&
            (config.display_sync_pending != config.display_sync || s_syncSavedGame == gamenum)) {
            my_set_config_string("main", "display_sync",
                (config.display_sync_pending == DISPLAY_SYNC_BOARD) ? "board" : "lock60", gamenum);
            s_syncSavedGame = gamenum;
        }
        my_set_config_int("main", "screenw",     config.screenw,   0);
        my_set_config_int("main", "screenh",     config.screenh,   0);
        my_set_config_int("main", "gamma",       config.gamma,     0);
        my_set_config_int("main", "bright",      config.bright,    0);
        my_set_config_int("main", "contrast",    config.contrast,  0);
        my_set_config_int("main", "force_vsync", config.forcesync, 0);
        my_set_config_int("main", "widescreen",  config.widescreen,0);
        my_set_config_int("main", "priority",    config.priority,  0);
        my_set_config_int("main", "kbleds",      config.kbleds,    0);
        // Frontend style: a machine-level choice, always global.
        my_set_config_string("main", "gui_style", fe::style_to_string(config.gui_style), 0);
        // Which games the frontend lists: also machine-level, always global.
        my_set_config_string("main", "gui_filter", fe::set_to_string(config.gui_filter), 0);
        my_set_config_int("main", "gui_hide_clones", config.gui_hide_clones, 0);

        // Game-specific visual overrides.
        // In GUI mode these also go to aae.ini (path 0) so they become the
        // new global defaults rather than being silently written to gui.ini.
        const int vidPath = inGui ? 0 : gamenum;
        my_set_config_int("main", "artwork",     config.artwork,  vidPath);
        my_set_config_int("main", "overlay",     config.overlay,  vidPath);
        my_set_config_int("main", "bezel",       config.bezel,    vidPath);
        my_set_config_int("main", "artcrop",     config.artcrop,  vidPath);
        // HDR items exist only under the Vulkan renderer; saving them
        // otherwise would pin every game's ini for no reason.
        if (config.renderer == RENDERER_VULKAN) {
            my_set_config_string("main", "hdr",
                (config.hdr == hdr::kModeOff) ? "off" : (config.hdr == hdr::kModeOn) ? "on" : "auto",
                vidPath);
            my_set_config_float("main", "hdr_paper_white", config.hdr_paper_white, vidPath);
            my_set_config_float("main", "hdr_beam_peak",   config.hdr_beam_peak,   vidPath);
            my_set_config_float("main", "hdr_shot_boost",  config.hdr_shot_boost,  vidPath);
            my_set_config_float("main", "hdr_beam_curve",  config.hdr_beam_curve,  vidPath);
        }
    }
    else if (fromId == MenuID::InputDevices) {
        // Device-to-player assignments are machine-level settings: always
        // global (aae.ini [input]). The device path is the stable identity;
        // the index is a same-session convenience/fallback.
        for (int p = 0; p < 4; p++) {
            const std::string mbase = "mouse_player" + std::to_string(p + 1);
            my_set_config_int("input", mbase.c_str(), config.mouse_player[p], 0);
            my_set_config_string("input", (mbase + "_path").c_str(),
                config.mouse_player_path[p], 0);

            const std::string kbase = "kbd_player" + std::to_string(p + 1);
            my_set_config_int("input", kbase.c_str(), config.kbd_player[p], 0);
            my_set_config_string("input", (kbase + "_path").c_str(),
                config.kbd_player_path[p], 0);

            const std::string jbase = "joy_player" + std::to_string(p + 1);
            my_set_config_int("input", jbase.c_str(), config.joy_player[p], 0);
            my_set_config_string("input", (jbase + "_id").c_str(),
                config.joy_player_id[p], 0);
        }
        // Cabinet controls (Start 1 as shift): machine-level, always global.
        my_set_config_string("input", "cabinet_controls",
            cabinet_controls_to_string(config.cabinet_controls), 0);
    }
    else if (fromId == MenuID::StickSettings) {
        // Stick shaping: machine-level, always global (aae.ini [input]).
        my_set_config_int("input", "stick_deadzone_pad",      config.stick_deadzone_pad, 0);
        my_set_config_int("input", "stick_saturation_pad",    config.stick_saturation_pad, 0);
        my_set_config_int("input", "stick_threshold_pad",     config.stick_threshold_pad, 0);
        my_set_config_int("input", "stick_deadzone_arcade",   config.stick_deadzone_arcade, 0);
        my_set_config_int("input", "stick_saturation_arcade", config.stick_saturation_arcade, 0);
        my_set_config_int("input", "stick_threshold_arcade",  config.stick_threshold_arcade, 0);
        my_set_config_int("input", "stick_deadzone_analog",   config.stick_deadzone_analog, 0);
        my_set_config_int("input", "stick_saturation_analog", config.stick_saturation_analog, 0);
        my_set_config_int("input", "stick_threshold_analog",  config.stick_threshold_analog, 0);
        my_set_config_int("input", "stick_hysteresis",        config.stick_hysteresis, 0);
        my_set_config_int("input", "trigger_threshold",       config.trigger_threshold, 0);
        my_set_config_int("input", "stick_hysteresis_pad",    config.stick_hysteresis_pad, 0);
        my_set_config_int("input", "stick_hysteresis_arcade", config.stick_hysteresis_arcade, 0);
        my_set_config_int("input", "stick_hysteresis_analog", config.stick_hysteresis_analog, 0);
        my_set_config_int("input", "trigger_threshold_pad",   config.trigger_threshold_pad, 0);
        my_set_config_int("input", "input_advanced",          config.input_advanced, 0);
        my_set_config_int("input", "stick_4way_gate",         config.stick_4way_gate, 0);
        config_log_stick_settings();   // once per visit, only if changed
    }
    else if (fromId == MenuID::Devices || fromId == MenuID::DevicePage || fromId == MenuID::MousePage) {
        // Per-device settings live in input_devices.ini (a no-op when nothing changed);
        // the ADVANCED switch (on the INPUT tab, saved through this group) and 4-WAY GATE live in
        // aae.ini [input] like the rest of the stick keys.
        input_settings_save();
        if (fromId == MenuID::Devices) {
            my_set_config_int("input", "input_advanced", config.input_advanced, 0);
            my_set_config_int("input", "stick_4way_gate", config.stick_4way_gate, 0);
        }
    }
    else if (fromId == MenuID::Controls || fromId == MenuID::AnalogControl ||
             fromId == MenuID::DipSwitch) {
        // Bindings, DIP switches and analog settings all live in the input
        // port tables and are written by one routine (default.cfg plus the
        // game's own cfg). It used to run only when the game exited, so a
        // cabinet switched off at the wall lost every change made here.
        save_input_port_settings();
    }
    else if (fromId == MenuID::VectorMonitor) {
        // Vector monitor / beam settings. Same persistence rules as the old
        // Video-menu placement: per-game overrides during gameplay, global
        // defaults (aae.ini) when adjusted from the GUI frontend.
        const int vidPath = inGui ? 0 : gamenum;
        my_set_config_int("main", "vectortrail", config.vectrail, vidPath);
        my_set_config_int("main", "vectorglow",  config.vecglow,  vidPath);
        my_set_config_int  ("main", "glow_filter",  config.glow_filter,  vidPath);
        my_set_config_float("main", "glow2_gain",   config.glow2_gain,   vidPath);
        my_set_config_float("main", "glow2_spread", config.glow2_spread, vidPath);
        my_set_config_float("main", "glow2_tail",   config.glow2_tail,   vidPath);
        my_set_config_float("main", "glow2_core",   config.glow2_core,   vidPath);
        my_set_config_int("main", "m_line",     config.m_line,   vidPath);
        my_set_config_int("main", "m_point",     config.m_point,  vidPath);
        my_set_config_int("main", "gain",        config.gain,     vidPath);
        my_set_config_float("main", "line_smoothing",  config.line_smoothing,  vidPath);
        my_set_config_float("main", "corner_strength", config.corner_strength, vidPath);
        my_set_config_int  ("main", "shots_textured",  config.shots_textured,  vidPath);
        my_set_config_int("main", "drawzero", config.drawzero, 0);
    }
    else if (fromId == MenuID::MonoMonitor) {
        // Same persistence rules as the Video menu: adjusted from the GUI
        // frontend these save as global defaults (aae.ini [monitormono]);
        // adjusted during gameplay they save to the game's own ini as
        // per-game overrides (setup_config reads them back per game).
        const int monoPath = inGui ? 0 : gamenum;
        my_set_config_int  ("monitormono", "mono_enable",          config.mono_enable,          monoPath);
        my_set_config_float("monitormono", "mono_blur_h",          config.mono_blur_h,          monoPath);
        my_set_config_float("monitormono", "mono_blur_v",          config.mono_blur_v,          monoPath);
        my_set_config_float("monitormono", "mono_halation",        config.mono_halation,        monoPath);
        my_set_config_float("monitormono", "mono_halation_radius", config.mono_halation_radius, monoPath);
        my_set_config_float("monitormono", "mono_scanline",        config.mono_scanline,        monoPath);
        my_set_config_float("monitormono", "mono_contrast",        config.mono_contrast,        monoPath);
        my_set_config_float("monitormono", "mono_brightness",      config.mono_brightness,      monoPath);
        my_set_config_int  ("monitormono", "mono_tint",            config.mono_tint,            monoPath);
    }
    else if (fromId == MenuID::ColorMonitor) {
        // Same persistence rules as the Video menu: global from the GUI
        // frontend, per-game override ini during gameplay.
        const int colPath = inGui ? 0 : gamenum;
        my_set_config_string("main", "raster_effect",
            config.raster_effect ? config.raster_effect : "NONE", colPath);
        my_set_config_int  ("monitorcolor", "color_enable",          config.color_enable,          colPath);
        my_set_config_float("monitorcolor", "color_blur_h",          config.color_blur_h,          colPath);
        my_set_config_float("monitorcolor", "color_blur_v",          config.color_blur_v,          colPath);
        my_set_config_float("monitorcolor", "color_converge",        config.color_converge,        colPath);
        my_set_config_float("monitorcolor", "color_halation",        config.color_halation,        colPath);
        my_set_config_float("monitorcolor", "color_halation_radius", config.color_halation_radius, colPath);
        my_set_config_float("monitorcolor", "color_scanline",        config.color_scanline,        colPath);
        my_set_config_float("monitorcolor", "color_contrast",        config.color_contrast,        colPath);
        my_set_config_float("monitorcolor", "color_brightness",      config.color_brightness,      colPath);
        my_set_config_float("monitorcolor", "color_saturation",      config.color_saturation,      colPath);
        my_set_config_int  ("monitorcolor", "color_mask_type",       config.color_mask_type,       colPath);
        my_set_config_float("monitorcolor", "color_mask_strength",   config.color_mask_strength,   colPath);
        my_set_config_float("monitorcolor", "color_mask_scale",      config.color_mask_scale,      colPath);
    }
    else if (fromId == MenuID::Audio) {
        // In GUI mode audio saves go to aae.ini (path 0) as global defaults.
        // During gameplay they go to the per-game ini as overrides.
        const int audPath = inGui ? 0 : gamenum;

        // Volumes stored as real 0..255 byte values.
        my_set_config_int("main", "mainvol",  config.mainvol,  audPath);
        my_set_config_int("main", "pokeyvol", config.pokeyvol, audPath);
        my_set_config_int("main", "samplevol", config.samplevol, audPath);
        my_set_config_int("main", "noisevol", config.noisevol, audPath);
        my_set_config_int("main", "hvnoise",  config.hvnoise,  audPath);
        my_set_config_int("main", "psnoise",  config.psnoise,  audPath);
        my_set_config_int("main", "pshiss",   config.pshiss,   audPath);

        // Device setting: always the global aae.ini, even during gameplay.
        static const char* const kAudioOutputNames[4] = { "auto", "soundbar", "surround", "stereo" };
        my_set_config_string("main", "audio_output",
            kAudioOutputNames[(config.audio_output >= 0 && config.audio_output <= 3) ? config.audio_output : 0], 0);
        static const char* const kAudioFilterNames[3] = { "off", "light", "warm" };
        my_set_config_string("main", "audio_filter",
            kAudioFilterNames[(config.audio_filter >= 0 && config.audio_filter <= 2) ? config.audio_filter : 1], 0);
    }
}

// ----------------------------------------------------------------------
// Menu Builders
// ----------------------------------------------------------------------

// Stamp the rows from `first` on with the settings group that saves them,
// and from that the THIS GAME / ALL GAMES tag. Rows already stamped (picked
// from another group for the QUICK tab) are left alone.
void MenuManager::TagItems(size_t first, MenuID group) {
    for (size_t i = first; i < m_items.size(); ++i) {
        MenuItem& it = m_items[i];
        if (it.isLink || it.saveGroup != MenuID::None) continue;
        it.saveGroup = group;
        it.scope = ScopeFor(group, it.label);
        // Adjustable picture settings get the live tuning strip.
        it.liveTune = (group == MenuID::VectorMonitor || group == MenuID::MonoMonitor ||
                       group == MenuID::ColorMonitor) &&
                      (it.getFraction || it.cycles);
        it.needsMotion = (group == MenuID::VectorMonitor) &&
                         (it.label == "PHOSPHOR TRAIL" || it.label == "MONITOR GAIN");
    }
}

// Build one of the settings lists into a vector of its own, without
// disturbing the list on screen. QUICK picks its rows out of these, so a
// setting is defined once and behaves the same wherever it is shown.
std::vector<MenuItem> MenuManager::BuildItemsFor(MenuID src) {
    std::vector<MenuItem> built;
    built.swap(m_items);            // m_items is now empty; built holds the screen's list
    switch (src) {
    case MenuID::Video:         BuildVideoMenu();         break;
    case MenuID::Audio:         BuildSoundMenu();         break;
    case MenuID::VectorMonitor: BuildVectorMonitorMenu(); break;
    case MenuID::MonoMonitor:   BuildMonoMonitorMenu();   break;
    case MenuID::ColorMonitor:  BuildColorMonitorMenu();  break;
    default: break;
    }
    TagItems(0, src);
    built.swap(m_items);            // screen's list back in place; built holds the new one
    return built;
}

void MenuManager::PushPicked(const std::vector<MenuItem>& src, const char* label) {
    for (const MenuItem& it : src) {
        if (it.label == label) {
            m_items.push_back(it);
            return;
        }
    }
}

// A two-press row that puts one group of picture settings (beam, mono CRT or
// color CRT) back to the built-in defaults -- the values a fresh install
// starts with, not what aae.ini holds. The first press arms it; moving the
// cursor away, or left/right, disarms it. Add it AFTER TagItems so it carries
// no THIS GAME / ALL GAMES tag of its own.
void MenuManager::AddResetRow(MenuID group, const char* label) {
    auto armed = std::make_shared<bool>(false);
    const int rowIndex = (int)m_items.size();

    MenuItem rs;
    rs.label = label;
    rs.isAction = true;
    rs.getValueDisplay = [this, armed, rowIndex]() {
        if (m_selectedIndex != rowIndex) *armed = false;
        return std::string(*armed ? "PRESS AGAIN" : "");
    };
    rs.hasLeft  = []() { return false; };
    rs.hasRight = []() { return false; };
    rs.onAdjust = [armed](int) { *armed = false; };
    rs.onActivate = [this, armed, group]() {
        if (!*armed) { *armed = true; return; }
        *armed = false;

        config_reset_picture_defaults(
            (group == MenuID::MonoMonitor)  ? CONFIG_PICTURE_MONO  :
            (group == MenuID::ColorMonitor) ? CONFIG_PICTURE_COLOR :
                                              CONFIG_PICTURE_VECTOR);
        // The screen effect may have gone from a texture to the shader or
        // back: load or drop the texture now.
        if (group == MenuID::ColorMonitor) init_raster_overlay();

        MarkDirty(group);
        // Rebuild so every row re-reads its value (SCREEN EFFECT keeps a copy).
        RebuildCurrentMenu();
    };
    m_items.push_back(rs);
}

// ---- Per-type stick values (aae.ini [input] stick_*_pad / _arcade / _analog, trigger_threshold_pad) ----
// The values every device of a type uses unless it has its own settings. One implementation of each
// row: the DEFAULTS screens edit them, and so does the ALL GAMES position of a joystick's screen when
// the device has no stable id to save against.
enum TypeField { TF_DEADZONE, TF_SATURATION, TF_THRESHOLD, TF_HYSTERESIS, TF_TRIGGER };

// nullptr for TF_TRIGGER on a type without the value (only gamepads have a trigger threshold).
static int* TypeFieldPtr(JoyClass c, TypeField f) {
    const bool pad = c == JoyClass::Gamepad, arc = c == JoyClass::Arcade;
    switch (f) {
    case TF_DEADZONE:   return pad ? &config.stick_deadzone_pad   : arc ? &config.stick_deadzone_arcade   : &config.stick_deadzone_analog;
    case TF_SATURATION: return pad ? &config.stick_saturation_pad : arc ? &config.stick_saturation_arcade : &config.stick_saturation_analog;
    case TF_THRESHOLD:  return pad ? &config.stick_threshold_pad  : arc ? &config.stick_threshold_arcade  : &config.stick_threshold_analog;
    case TF_HYSTERESIS: return pad ? &config.stick_hysteresis_pad : arc ? &config.stick_hysteresis_arcade : &config.stick_hysteresis_analog;
    case TF_TRIGGER:    return pad ? &config.trigger_threshold_pad : nullptr;
    }
    return nullptr;
}

// The bounds that keep the values valid: dead zone 0 .. min(threshold, saturation - 1), saturation
// dead zone + 1 .. 100, threshold max(dead zone, hysteresis) .. 95, hysteresis 0 .. threshold,
// trigger threshold 1 .. 100.
static void TypeFieldBounds(JoyClass c, TypeField f, int* lo, int* hi) {
    const int dz  = *TypeFieldPtr(c, TF_DEADZONE);
    const int sat = *TypeFieldPtr(c, TF_SATURATION);
    const int thr = *TypeFieldPtr(c, TF_THRESHOLD);
    const int hy  = *TypeFieldPtr(c, TF_HYSTERESIS);
    switch (f) {
    case TF_DEADZONE:   *lo = 0;                    *hi = (std::min)(thr, sat - 1); break;
    case TF_SATURATION: *lo = dz + 1;               *hi = 100; break;
    case TF_THRESHOLD:  *lo = (std::max)(dz, hy);   *hi = 95; break;
    case TF_HYSTERESIS: *lo = 0;                    *hi = thr; break;
    case TF_TRIGGER:    *lo = 1;                    *hi = 100; break;
    }
    *hi = (std::max)(*lo, *hi);
}

static const char* TypePlural(JoyClass c) {
    return c == JoyClass::Gamepad ? "GAMEPADS" : (c == JoyClass::Arcade ? "ARCADE STICKS" : "ANALOG STICKS");
}
static const char* TypeSingular(JoyClass c) {
    return c == JoyClass::Gamepad ? "GAMEPAD" : (c == JoyClass::Arcade ? "ARCADE STICK" : "ANALOG STICK");
}

// A slider for one per-type value. `live` (optional) says the row still applies (its device is still
// there); without it the row is always live. Applied at once and saved through the StickSettings group.
static MenuItem MakeTypeFieldItem(const char* label, JoyClass c, TypeField f, const std::string& hint,
                                  std::function<bool()> live = nullptr) {
    int* v = TypeFieldPtr(c, f);
    auto isLive = [live]() { return !live || live(); };
    MenuItem it;
    it.label = label;
    it.saveGroup = MenuID::StickSettings;
    it.footerHint = hint;
    it.getValueDisplay = [v, isLive]() { return isLive() ? std::to_string(*v) + "%" : std::string(); };
    it.onAdjust = [v, c, f, isLive](int dir) {
        if (!isLive()) return;
        int lo = 0, hi = 100;
        TypeFieldBounds(c, f, &lo, &hi);
        *v = std::clamp(std::clamp(*v + dir, lo, hi), 0, 100);
    };
    it.hasLeft = [v, c, f, isLive]() {
        int lo = 0, hi = 100;
        TypeFieldBounds(c, f, &lo, &hi);
        return isLive() && *v > lo;
    };
    it.hasRight = [v, c, f, isLive]() {
        int lo = 0, hi = 100;
        TypeFieldBounds(c, f, &lo, &hi);
        return isLive() && *v < hi;
    };
    it.getFraction = [v, isLive]() { return isLive() ? std::clamp(*v / 100.0f, 0.0f, 1.0f) : 0.0f; };
    it.onActivate = []() {};
    return it;
}

// The old global keys stay equal to the gamepad values (an older build reading aae.ini gets a sensible
// number); called after every edit of the per-type values.
static void SyncLegacyStickKeys() {
    config.stick_hysteresis  = config.stick_hysteresis_pad;
    config.trigger_threshold = config.trigger_threshold_pad;
}

// Puts one type's values back to the built-in defaults and leaves every other type as it was
// (config_reset_stick_defaults resets all of them, so the rest are saved and put back).
static void ResetTypeStickDefaults(JoyClass c) {
    int* const all[] = {
        &config.stick_deadzone_pad, &config.stick_saturation_pad, &config.stick_threshold_pad, &config.stick_hysteresis_pad,
        &config.stick_deadzone_arcade, &config.stick_saturation_arcade, &config.stick_threshold_arcade, &config.stick_hysteresis_arcade,
        &config.stick_deadzone_analog, &config.stick_saturation_analog, &config.stick_threshold_analog, &config.stick_hysteresis_analog,
        &config.trigger_threshold_pad };
    int saved[sizeof(all) / sizeof(all[0])];
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); ++i) saved[i] = *all[i];
    config_reset_stick_defaults();
    const TypeField fields[] = { TF_DEADZONE, TF_SATURATION, TF_THRESHOLD, TF_HYSTERESIS, TF_TRIGGER };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); ++i) {
        bool mine = false;
        for (TypeField f : fields)
            if (all[i] == TypeFieldPtr(c, f)) mine = true;
        if (!mine) *all[i] = saved[i];
    }
    SyncLegacyStickKeys();
}

// A read-only heading row (-- ADVANCED --, -- LIVE --).
static MenuItem MakeHeadingItem(const char* text) {
    MenuItem h;
    h.label = text;
    h.readOnly = true;
    h.getValueDisplay = []() { return std::string(); };
    return h;
}

// DEFAULTS: GAMEPADS / ARCADE STICKS / ANALOG STICKS (ADVANCED, opened from DEVICES): the dead zone,
// saturation, digital threshold and hysteresis of one device type, and the trigger threshold of
// gamepads. Percent rows, 1% per press, bounded so the values stay valid.
void MenuManager::BuildTypeDefaultsMenu() {
    const JoyClass c = m_defaultsClass;
    const std::string hint = std::string("EVERY ") + TypeSingular(c) + " WITHOUT ITS OWN SETTINGS";
    m_items.push_back(MakeTypeFieldItem("DEAD ZONE", c, TF_DEADZONE, hint));
    m_items.push_back(MakeTypeFieldItem("SATURATION", c, TF_SATURATION, hint));
    m_items.push_back(MakeTypeFieldItem("DIGITAL THRESHOLD", c, TF_THRESHOLD, hint));
    m_items.push_back(MakeTypeFieldItem("HYSTERESIS", c, TF_HYSTERESIS, hint));
    if (TypeFieldPtr(c, TF_TRIGGER))
        m_items.push_back(MakeTypeFieldItem("TRIGGER THRESHOLD", c, TF_TRIGGER, hint));

    // Only this type's values go back to the built-in ones.
    AddTwoPressRow("RESET THESE DEFAULTS", std::string("BTN1 RESETS ALL ") + TypePlural(c) + " TO BUILT-IN",
        MenuID::StickSettings, [this, c]() {
            ResetTypeStickDefaults(c);
            config_push_stick_settings();
            RebuildCurrentMenu();
        });
}

// A reset row that needs two presses: the first arms it ("PRESS AGAIN"), the second runs `act`;
// moving the cursor or adjusting disarms it. `act` may rebuild the screen (the row's own closure is
// copied before it runs). The one implementation of every two-press reset on the DEVICES screens.
void MenuManager::AddTwoPressRow(const char* label, const std::string& hint, MenuID group,
                                 std::function<void()> act) {
    auto armed = std::make_shared<bool>(false);
    const int rowIndex = (int)m_items.size();
    MenuItem rs;
    rs.label = label;
    rs.isAction = true;
    rs.wideIfNoValue = true;     // a long label uses the whole width until it is armed
    rs.saveGroup = group;
    rs.footerHint = hint;
    rs.getValueDisplay = [this, armed, rowIndex]() {
        if (m_selectedIndex != rowIndex) *armed = false;
        return std::string(*armed ? "PRESS AGAIN" : "");
    };
    rs.hasLeft  = []() { return false; };
    rs.hasRight = []() { return false; };
    rs.onAdjust = [armed](int) { *armed = false; };
    rs.onActivate = [armed, act]() {
        if (!*armed) { *armed = true; return; }
        *armed = false;
        act();
    };
    m_items.push_back(rs);
}

// Cheap fingerprint of what the -- LIVE -- rows show: which devices exist and how
// many sticks / triggers each has.
static unsigned long long StickTestSignature() {
    unsigned long long h = 1469598103934665603ULL;
    auto mix = [&h](unsigned long long v) { h = (h ^ v) * 1099511628211ULL; };
    const int n = (std::max)(0, (std::min)(num_joysticks, (int)MAX_JOYSTICKS));
    mix((unsigned long long)n);
    for (int j = 0; j < n; ++j) {
        mix(joystick_is_connected(j) ? 1u : 0u);
        mix((unsigned long long)joy[j].num_sticks);
        mix((unsigned long long)joy[j].is_gamepad);
        mix((unsigned long long)joy[j].num_triggers);
        for (int s = 0; s < joy[j].num_sticks && s < MAX_JOYSTICK_STICKS; ++s)
            mix((unsigned long long)(joy[j].stick[s].has_raw * 8 + joy[j].stick[s].num_axis));
    }
    return h;
}

// Short display name of a canonical gamepad button (the XInput order documented
// in joystick.h; every gamepad-class backend fills it). nullptr for indices the
// layout does not name for display: 10..13 are the D-pad (shown on the D-PAD
// row instead) and 16 and up are not part of the layout.
static const char* PadButtonShortName(int b) {
    static const char* const names[16] = {
        "A", "B", "X", "Y", "LB", "RB", "BACK", "START", "LS", "RS",
        nullptr, nullptr, nullptr, nullptr,      // D-pad up / down / left / right
        "LT", "RT"                               // analog triggers acting as buttons
    };
    return (b >= 0 && b < 16) ? names[b] : nullptr;
}

// The held buttons of joy[j], space separated, in index order. Gamepad-class
// devices use the pad names; any other device shows 1-based button numbers.
static std::string HeldButtonsText(int j) {
    if (j < 0 || j >= num_joysticks || j >= MAX_JOYSTICKS) return std::string();
    const JOYSTICK_INFO& d = joy[j];
    char buf[256];
    size_t len = 0;
    buf[0] = '\0';
    for (int b = 0; b < d.num_buttons && b < MAX_JOYSTICK_BUTTONS; ++b) {
        if (!d.button[b].b) continue;
        char num[16];
        const char* nm = nullptr;
        if (d.is_gamepad) {
            if (b >= 10 && b <= 13) continue;           // on the D-PAD row
            nm = PadButtonShortName(b);
        }
        if (!nm) { snprintf(num, sizeof(num), "%d", b + 1); nm = num; }
        const size_t nl = strlen(nm);
        if (len + nl + 2 > sizeof(buf)) break;
        if (len) buf[len++] = ' ';
        memcpy(buf + len, nm, nl);
        len += nl;
        buf[len] = '\0';
    }
    return std::string(buf, len);
}

// A device has a D-pad when it is gamepad-class, or carries a digital 2-axis
// group after stick 0 (a hat / POV), the same test joy_info_dir_pressed uses.
static bool DeviceHasDpad(int j) {
    if (j < 0 || j >= num_joysticks || j >= MAX_JOYSTICKS) return false;
    const JOYSTICK_INFO& d = joy[j];
    if (d.is_gamepad) return true;
    for (int s = 1; s < d.num_sticks && s < MAX_JOYSTICK_STICKS; ++s)
        if (d.stick[s].num_axis == 2 && (d.stick[s].flags & JOYFLAG_ANALOGUE) == 0) return true;
    return false;
}

// UP / DOWN / LEFT / RIGHT or a diagonal such as "UP LEFT"; empty when centred.
static std::string DpadText(int j) {
    if (j < 0 || j >= num_joysticks || j >= MAX_JOYSTICKS) return std::string();
    const JOYSTICK_INFO& d = joy[j];
    bool up, down, left, right;
    if (d.is_gamepad) {
        up = d.dpad_y < 0; down = d.dpad_y > 0; left = d.dpad_x < 0; right = d.dpad_x > 0;
    } else {
        up    = joy_info_dir_pressed(&d, OSD_JOY_UP) != 0;
        down  = joy_info_dir_pressed(&d, OSD_JOY_DOWN) != 0;
        left  = joy_info_dir_pressed(&d, OSD_JOY_LEFT) != 0;
        right = joy_info_dir_pressed(&d, OSD_JOY_RIGHT) != 0;
    }
    std::string s;
    auto add = [&s](bool on, const char* w) { if (on) { if (!s.empty()) s += ' '; s += w; } };
    add(up, "UP"); add(down, "DOWN"); add(left, "LEFT"); add(right, "RIGHT");
    return s;
}

// One device's live rows (the -- LIVE -- section of its screen): every analog stick axis (raw and
// shaped), its triggers, the held buttons and the D-pad. The rows are built when the screen opens
// (and again when the device set changes); their value and gauge closures read joy[] every frame
// and re-check the indexes, since a device can vanish between a rebuild and a draw.
void MenuManager::AddStickTestRows(int j) {
    auto axisOf = [](int j, int s, int a) -> const JOYSTICK_AXIS_INFO* {
        if (j < 0 || j >= num_joysticks || j >= MAX_JOYSTICKS) return nullptr;
        if (s < 0 || s >= joy[j].num_sticks || s >= MAX_JOYSTICK_STICKS) return nullptr;
        if (a < 0 || a >= joy[j].stick[s].num_axis || a >= MAX_JOYSTICK_AXIS) return nullptr;
        return &joy[j].stick[s].axis[a];
    };
    auto pct = [](float v) { return (int)std::lround(std::clamp(v, -1.0f, 1.0f) * 100.0f); };

    if (j < 0 || j >= num_joysticks || j >= MAX_JOYSTICKS) return;
    {
        for (int s = 0; s < joy[j].num_sticks && s < MAX_JOYSTICK_STICKS; ++s) {
            if (!joy[j].stick[s].has_raw) continue;   // hats carry no analog value
            for (int a = 0; a < joy[j].stick[s].num_axis && a < MAX_JOYSTICK_AXIS; ++a) {
                const JOYSTICK_STICK_INFO& st = joy[j].stick[s];
                std::string label = st.name ? st.name : "STICK";
                const char* an = st.axis[a].name;
                if (an && an[0]) { label += " "; label += an; }

                MenuItem it;
                it.label = "  " + label;
                it.readOnly = true;
                it.getValueDisplay = [=]() -> std::string {
                    const JOYSTICK_AXIS_INFO* ax = axisOf(j, s, a);
                    if (!ax) return std::string();
                    char buf[48];
                    snprintf(buf, sizeof(buf), "R%+d%% S%+d%% %s", pct(ax->raw), pct(ax->shaped),
                        ax->d1 ? "<" : (ax->d2 ? ">" : ""));
                    return buf;
                };
                it.getFraction = [=]() -> float {
                    const JOYSTICK_AXIS_INFO* ax = axisOf(j, s, a);
                    return ax ? std::clamp((ax->shaped + 1.0f) * 0.5f, 0.0f, 1.0f) : 0.5f;
                };
                m_items.push_back(it);
            }
        }

        if (joy[j].num_triggers == 2) {
            for (int t = 0; t < 2; ++t) {
                MenuItem it;
                it.label = std::string("  ") + (t == 0 ? "LEFT TRIGGER" : "RIGHT TRIGGER");
                it.readOnly = true;
                it.getValueDisplay = [j, t]() -> std::string {
                    if (j >= num_joysticks || j >= MAX_JOYSTICKS) return std::string();
                    char buf[24];
                    snprintf(buf, sizeof(buf), "%d%%",
                        (int)std::lround(std::clamp(joy[j].trigger_shaped[t], 0.0f, 1.0f) * 100.0f));
                    return buf;
                };
                it.getFraction = [j, t]() -> float {
                    if (j >= num_joysticks || j >= MAX_JOYSTICKS) return 0.0f;
                    return std::clamp(joy[j].trigger_shaped[t], 0.0f, 1.0f);
                };
                m_items.push_back(it);
            }
        }

        {
            MenuItem it;
            it.label = "  BUTTONS";
            it.readOnly = true;
            it.getValueDisplay = [j]() { return HeldButtonsText(j); };
            m_items.push_back(it);
        }
        if (DeviceHasDpad(j)) {
            MenuItem it;
            it.label = "  D-PAD";
            it.readOnly = true;
            it.getValueDisplay = [j]() { return DpadText(j); };
            m_items.push_back(it);
        }
    }
}

// Fingerprint of the DEVICES list and a joystick's screen: what the live rows show,
// plus each connected device's id (a different pad can take over a slot with
// the same stick layout) and the ADVANCED switch (which changes the rows).
static unsigned long long DeviceSetSignature() {
    unsigned long long h = StickTestSignature();
    auto mix = [&h](unsigned long long v) { h = (h ^ v) * 1099511628211ULL; };
    const int n = (std::max)(0, (std::min)(num_joysticks, (int)MAX_JOYSTICKS));
    for (int j = 0; j < n; ++j) {
        if (!joystick_is_connected(j)) continue;
        const char* id = joystick_get_id(j);
        for (const char* p = id; p && *p; ++p) mix((unsigned char)*p);
        mix(0x100u);
        // The settings identity too: an XInput pad's model becomes known after it connects.
        const char* sid = joystick_get_settings_id(j);
        for (const char* p = sid; p && *p; ++p) mix((unsigned char)*p);
        mix(0x101u);
    }
    mix(config.input_advanced ? 1u : 0u);
    return h;
}

// Fingerprint of the mouse rows on DEVICES and of the mouse page: the ADVANCED switch and every
// mouse's path. Kept apart from DeviceSetSignature so a mouse showing up (they are listed as they
// send input) never throws the user off a joystick's page or ends a running CALIBRATE.
static unsigned long long MouseSetSignature() {
    unsigned long long h = 14695981039346656037ULL;
    auto mix = [&h](unsigned long long v) { h = (h ^ v) * 1099511628211ULL; };
    mix(config.input_advanced ? 1u : 0u);
    const int n = RawInput_GetMouseCount();
    for (int i = 0; i < n; ++i) {
        const char* p = RawInput_GetMousePath(i);
        for (; p && *p; ++p) mix((unsigned char)*p);
        mix(0x100u);
    }
    return h;
}

// True while joy index j is a connected device inside the joy[] table.
static bool DeviceLive(int j) {
    return j >= 0 && j < MAX_JOYSTICKS && j < num_joysticks && joystick_is_connected(j);
}

// Class of device j as the user's settings resolve it; the class it would have
// with no user choice when nothing is resolved yet.
static JoyClass AutoClassOf(int j) {
    return joy_classify(-1, joy[j].vendor_id, joy[j].product_id, joy[j].is_gamepad != 0).cls;
}

static const char* AutoClassShort(JoyClass c) {
    return c == JoyClass::Gamepad ? "GAMEPAD" : (c == JoyClass::Arcade ? "ARCADE" : "ANALOG");
}

// One resolved percent field, and its bounds (same rules as the per-type values, TypeFieldBounds):
// dead zone 0 .. min(threshold, saturation - 1), saturation dead zone + 1 .. 100, threshold
// max(dead zone, the device's hysteresis) .. 95. Shared by the device and the game position of a
// joystick's screen.
static int StickFieldPct(const ResolveOut& r, InputField f) {
    const auto& p = r.shape.params;
    return input_percent(f == IF_DEADZONE ? p.deadzone
                       : f == IF_SATURATION ? p.saturation : p.threshold);
}

static void StickFieldBounds(const ResolveOut& r, InputField f, int* lo, int* hi) {
    const int dz  = StickFieldPct(r, IF_DEADZONE);
    const int sat = StickFieldPct(r, IF_SATURATION);
    const int thr = StickFieldPct(r, IF_THRESHOLD);
    if (f == IF_DEADZONE)        { *lo = 0;  *hi = (std::min)(thr, sat - 1); }
    else if (f == IF_SATURATION) { *lo = dz + 1; *hi = 100; }
    else                         { *lo = (std::max)(dz, input_percent(r.shape.params.hysteresis)); *hi = 95; }
    *hi = (std::max)(*lo, *hi);
}

// ---- Rows of a joystick's screen ----------------------------------------------------------------
// One implementation of each row kind; the screen picks by the FOR position and the device's identity.

static std::string FitText(const std::string& s, size_t n) {
    if (s.size() <= n) return s;
    return n < 3 ? s.substr(0, n) : s.substr(0, n - 2) + "..";
}

// Display name of the running game, upper case; empty when no game is running (front end).
static std::string RunningGameName() {
    if (input_settings_game().empty()) return std::string();
    const char* d = (Machine && Machine->gamedrv) ? Machine->gamedrv->desc : nullptr;
    std::string s = (d && *d) ? d : input_settings_game();
    for (char& ch : s) ch = (char)std::toupper((unsigned char)ch);
    return s;
}

// A row the cursor can stop on but not change: the menu's greyed (disabled) style, the reason in the
// value column and a hint saying what to do about it.
static MenuItem MakeLockedItem(const char* label, const char* reason, const std::string& hint) {
    MenuItem it;
    it.label = label;
    it.isDisabled = true;
    it.disabledReason = reason;
    it.disabledHint = hint;
    it.getValueDisplay = [reason]() { return std::string(reason); };
    it.onAdjust = [](int) {};
    it.onActivate = []() {};
    it.hasLeft  = []() { return false; };
    it.hasRight = []() { return false; };
    return it;
}

// A slider for one of the device's own percent values (the ALL GAMES position of a device with a
// stable id). The value and its bounds come from the device's base values (no game layer); an edit
// writes the device section through the input_edit_* helper in `set` and re-resolves. `scale` is the
// value the gauge treats as full.
struct DevicePct {
    std::function<int(const ResolveOut&)> get;
    std::function<void(const ResolveOut&, int* lo, int* hi)> bounds;
    std::function<void(const ResolveOut& base, int percent)> set;
    int scale = 100;
};
static MenuItem MakeDevicePctItem(const char* label, const std::function<bool()>& live, int j,
                                  const DevicePct& d, const std::string& hint)
{
    MenuItem it;
    it.label = label;
    it.saveGroup = MenuID::Devices;
    it.footerHint = hint;
    it.getValueDisplay = [live, j, d]() -> std::string {
        ResolveOut base;
        if (!live() || !input_settings_device_base(j, &base)) return std::string();
        return std::to_string(d.get(base)) + "%";
    };
    it.getFraction = [live, j, d]() -> float {
        ResolveOut base;
        if (!live() || !input_settings_device_base(j, &base)) return 0.0f;
        return std::clamp(d.get(base) / (float)d.scale, 0.0f, 1.0f);
    };
    it.onAdjust = [live, j, d](int dir) {
        ResolveOut base;
        if (!live() || !input_settings_device_base(j, &base)) return;
        int lo = 0, hi = 100;
        d.bounds(base, &lo, &hi);
        const int cur = d.get(base);
        const int nv = std::clamp(std::clamp(cur + (dir < 0 ? -1 : 1), lo, (std::max)(lo, hi)), 0, 100);
        if (nv == cur) return;
        d.set(base, nv);
        input_settings_mark_dirty();
        input_settings_resolve_all();
    };
    it.hasLeft = [live, j, d]() {
        ResolveOut base;
        if (!live() || !input_settings_device_base(j, &base)) return false;
        int lo = 0, hi = 100;
        d.bounds(base, &lo, &hi);
        return d.get(base) > lo;
    };
    it.hasRight = [live, j, d]() {
        ResolveOut base;
        if (!live() || !input_settings_device_base(j, &base)) return false;
        int lo = 0, hi = 100;
        d.bounds(base, &lo, &hi);
        return d.get(base) < (std::max)(lo, hi);
    };
    it.onActivate = []() {};
    return it;
}

// A game position slider: dead zone, saturation or digital threshold as the running game uses it
// (the game's own value, or the all-games value while the game has none). Moving it gives the game
// its own value for the device's type; moving it back onto the all-games value clears it, so the
// game follows ALL GAMES again. `live` says the screen still shows the device j; `cls` is its
// resolved type (the game section's type).
static MenuItem MakeGameFieldItem(const char* label, InputField f, const std::function<bool()>& live, int j,
                                  const std::string& game, JoyClass cls, const std::string& hint)
{
    auto applyEdit = []() {
        input_settings_mark_dirty();
        input_settings_resolve_all();
    };

    MenuItem it;
    it.label = label;
    it.saveGroup = MenuID::Devices;
    it.footerHint = hint;
    auto current = [live, j, f]() -> int {
        if (!live()) return 0;
        const ResolveOut* eff = input_settings_device(j);   // includes the game layer
        return eff ? StickFieldPct(*eff, f) : 0;
    };
    it.getValueDisplay = [live, current]() -> std::string {
        if (!live()) return std::string();
        return std::to_string(current()) + "%";
    };
    it.getFraction = [current]() { return std::clamp(current() / 100.0f, 0.0f, 1.0f); };
    it.onAdjust = [live, f, game, cls, j, applyEdit](int dir) {
        if (!live()) return;
        const ResolveOut* eff = input_settings_device(j);   // with the game layer: value and bounds
        ResolveOut base;                                    // without it: the all-games value
        if (!eff || !input_settings_device_base(j, &base)) return;
        int lo = 0, hi = 100;
        StickFieldBounds(*eff, f, &lo, &hi);
        const int v = StickFieldPct(*eff, f);
        const int nv = std::clamp(v + (dir < 0 ? -1 : 1), lo, hi);
        if (nv == v) return;
        input_edit_set_game_field(input_settings_store(), game, cls, f,
            nv == StickFieldPct(base, f) ? -1 : nv);        // same as all games: no game value
        applyEdit();
    };
    it.hasLeft = [live, j, f]() {
        if (!live()) return false;
        const ResolveOut* eff = input_settings_device(j);
        if (!eff) return false;
        int lo = 0, hi = 100;
        StickFieldBounds(*eff, f, &lo, &hi);
        return StickFieldPct(*eff, f) > lo;
    };
    it.hasRight = [live, j, f]() {
        if (!live()) return false;
        const ResolveOut* eff = input_settings_device(j);
        if (!eff) return false;
        int lo = 0, hi = 100;
        StickFieldBounds(*eff, f, &lo, &hi);
        return StickFieldPct(*eff, f) < hi;
    };
    it.onActivate = []() {};
    return it;
}

// Response curve as a menu value: LINEAR (1.0), RELAXED 1.5, AGGRESSIVE 0.7, else the number.
// numberOnly drops the names (the "THIS GAME" forms must fit 16 characters).
static std::string CurveText(int tenths, bool numberOnly) {
    if (!numberOnly) {
        if (tenths == 10) return "LINEAR";
        if (tenths == 15) return "RELAXED 1.5";
        if (tenths == 7)  return "AGGRESSIVE 0.7";
    }
    char buf[16];
    snprintf(buf, sizeof(buf), "%d.%d", tenths / 10, tenths % 10);
    return buf;
}

// SMOOTHING (LAG) choices in milliseconds; index of the nearest one.
static const int kSmoothingMs[5] = { 0, 5, 10, 20, 40 };
static int SmoothingIndex(const ResolveOut& r) {
    const int ms = (int)std::lround(r.shape.feel.smoothing_tau * 1000.0f);
    int best = 0;
    for (int i = 1; i < 5; ++i)
        if (std::abs(kSmoothingMs[i] - ms) < std::abs(kSmoothingMs[best] - ms)) best = i;
    return best;
}

// The game position CURVE: the response curve as the running game uses it (the game's own value, or
// the all-games one while the game has none), 0.5 .. 3.0 by 0.1. Same rule as MakeGameFieldItem:
// moving it onto the all-games value clears the game's value.
static MenuItem MakeGameCurveItem(const std::function<bool()>& live, int j, const std::string& game,
                                  JoyClass cls, const std::string& hint)
{
    MenuItem it;
    it.label = "CURVE";
    it.saveGroup = MenuID::Devices;
    it.footerHint = hint;
    it.getValueDisplay = [live, j]() -> std::string {
        const ResolveOut* eff = live() ? input_settings_device(j) : nullptr;   // includes the game layer
        return eff ? CurveText(input_curve_tenths(eff->shape.feel.curve), false) : std::string();
    };
    it.onAdjust = [live, j, game, cls](int dir) {
        if (!live()) return;
        const ResolveOut* eff = input_settings_device(j);
        ResolveOut base;
        if (!eff || !input_settings_device_base(j, &base)) return;
        const int v = input_curve_tenths(eff->shape.feel.curve);
        const int nv = std::clamp(v + (dir < 0 ? -1 : 1), 5, 30);
        if (nv == v) return;
        input_edit_set_game_curve(input_settings_store(), game, cls,
            nv == input_curve_tenths(base.shape.feel.curve) ? -1 : nv);    // same as all games: no game value
        input_settings_mark_dirty();
        input_settings_resolve_all();
    };
    it.hasLeft = [live, j]() {
        const ResolveOut* eff = live() ? input_settings_device(j) : nullptr;
        return eff && input_curve_tenths(eff->shape.feel.curve) > 5;
    };
    it.hasRight = [live, j]() {
        const ResolveOut* eff = live() ? input_settings_device(j) : nullptr;
        return eff && input_curve_tenths(eff->shape.feel.curve) < 30;
    };
    it.onActivate = []() {};
    return it;
}

// An option row on the device's own values (the ALL GAMES position of a device with a stable id):
// DEAD ZONE SHAPE, CURVE, SMOOTHING (LAG). Shown and edited from the device's base values.
struct DeviceFeel {
    std::function<std::string(const ResolveOut&)> text;
    std::function<bool(const ResolveOut&)> canLeft;
    std::function<bool(const ResolveOut&)> canRight;
    std::function<void(const ResolveOut& base, int dir)> edit;   // writes the store
};
static MenuItem MakeDeviceFeelItem(const char* label, const std::function<bool()>& live, int j,
                                   const DeviceFeel& d, const std::string& hint)
{
    MenuItem it;
    it.label = label;
    it.saveGroup = MenuID::Devices;
    it.footerHint = hint;
    it.getValueDisplay = [live, j, d]() -> std::string {
        ResolveOut base;
        return (live() && input_settings_device_base(j, &base)) ? d.text(base) : std::string();
    };
    it.onAdjust = [live, j, d](int dir) {
        ResolveOut base;
        if (!live() || !input_settings_device_base(j, &base)) return;
        d.edit(base, dir);
        input_settings_mark_dirty();
        input_settings_resolve_all();
    };
    it.hasLeft = [live, j, d]() {
        ResolveOut base;
        return live() && input_settings_device_base(j, &base) && d.canLeft(base);
    };
    it.hasRight = [live, j, d]() {
        ResolveOut base;
        return live() && input_settings_device_base(j, &base) && d.canRight(base);
    };
    it.onActivate = []() {};
    return it;
}

void MenuManager::CheckStickTestDevices() {
    if (!m_showMenu) return;
    switch (m_page) {
    case MenuID::Devices:
        if (DeviceSetSignature() != m_stickTestSig || MouseSetSignature() != m_mouseSig)
            RebuildCurrentMenu();    // a device came or went, or ADVANCED was switched
        break;
    case MenuID::MousePage: {
        // Its mouse is gone: back to the list; TransitionTo saves.
        if (MouseSetSignature() != m_mouseSig &&
            (m_mousePagePath.empty() || RawInput_FindMouseByPath(m_mousePagePath.c_str()) < 0)) {
            m_mousePagePath.clear();
            TransitionTo(MenuID::Devices);
            break;
        }
        // The live MOVEMENT row: this frame's counts of this mouse. The read clears them, which is
        // fine while the menu is open, and it runs only while this screen is the open page.
        const int mi = m_mousePagePath.empty() ? -1 : RawInput_FindMouseByPath(m_mousePagePath.c_str());
        m_mouseLiveX = m_mouseLiveY = 0;
        if (mi >= 0) get_mouse_mickeys_ex(mi, &m_mouseLiveX, &m_mouseLiveY);
        break;
    }
    case MenuID::DevicePage:
        // The device set changed under the page: its device may be gone or be a
        // different one now. Back to the list; TransitionTo saves what was edited.
        if (DeviceSetSignature() != m_stickTestSig) {
            m_devicePageJoy = -1;
            TransitionTo(MenuID::Devices);
        }
        else if (m_calOfferDz > 0 && m_selectedIndex != m_calOfferRow) {
            // The cursor moved off the SET DEAD ZONE offer: that declines it.
            m_calOfferDz = 0;
            if (m_selectedIndex > m_calOfferRow) --m_selectedIndex;
            m_calKeepStatus = true;
            RebuildCurrentMenu();
        }
        else if (m_deviceForGame != m_deviceBuiltForGame) {
            // FOR was switched: the rows differ by position. Rebuilt here, not inside the FOR row's
            // own call (that would destroy the closure while it runs); the cursor stays on FOR.
            RebuildCurrentMenu();
            const int row = FindRowByLabel("FOR");
            m_selectedIndex = row >= 0 ? row : 0;
            m_scrollOffset = 0;
        }
        break;
    case MenuID::Controls:
        // FOR or SHOW was switched: the list differs by position. Leaving the list behind saves what
        // was edited, as leaving the old page did. Rebuilt here, not inside the switch's own call (that
        // would destroy the closure while it runs); the cursor stays on the switch (rows 0 and 1).
        if (m_controlsFor != m_controlsBuiltFor || m_controlsKeyboard != m_controlsBuiltKeyboard) {
            SaveConfigIfRequired(MenuID::Controls);
            RebuildCurrentMenu();
            m_scrollOffset = 0;
        }
        break;
    case MenuID::AnalogControl: {
        // The game stopped, or the control is no longer there: back to CONTROLS (which saves).
        int port = -1;
        if (emulator_is_gui_active() || !FindAnalogEntry(m_analogEntry, &port) || port != m_analogPort)
            ReturnToControls();
        break;
    }
    case MenuID::Calibrate:
        // The device set changed under a running CALIBRATE: nothing is written. Back to the device
        // page when its device is still in its slot, else to the list (EndCalCapture decides).
        if (DeviceSetSignature() != m_stickTestSig)
            EndCalCapture(false);
        break;
    default:
        break;
    }
}

// The players (0..3) that use a joystick slot / a mouse path, as the PLAYERS settings resolve them.
static std::vector<int> PlayersUsingJoy(int j) {
    std::vector<int> v;
    for (int p = 0; p < 4; ++p)
        if (osd_joy_resolve(p) == j) v.push_back(p);
    return v;
}
static std::vector<int> PlayersUsingMouse(const std::string& path) {
    std::vector<int> v;
    if (path.empty()) return v;
    for (int p = 0; p < 4; ++p)
        if (path == config.mouse_player_path[p]) v.push_back(p);
    return v;
}
// "P1" or "P1 P3"; empty when no player uses the device.
static std::string PlayerTags(const std::vector<int>& v) {
    std::string s;
    for (int p : v) { if (!s.empty()) s += ' '; s += "P" + std::to_string(p + 1); }
    return s;
}
// "BTN1 OPENS  -  USED BY PLAYER 2", or just "BTN1 OPENS".
static std::string DeviceRowHint(const std::vector<int>& v) {
    if (v.empty()) return "BTN1 OPENS";
    std::string s = v.size() == 1 ? "BTN1 OPENS  -  USED BY PLAYER" : "BTN1 OPENS  -  USED BY PLAYERS";
    for (int p : v) s += " " + std::to_string(p + 1);
    return s;
}

// Find a controller among several: its DEVICES row lights while anything on it is pressed, and for
// a moment after, so a quick tap is seen. Buttons (the triggers are among them once past their
// threshold), the D-pad and the digital direction flags of every stick count; the flags are
// already thresholded, so a stick that drifts or a trigger that rests off-centre lights nothing.
// Read-only: it looks at joy[] as the menu already does and changes no input.
static bool DevicePressedNow(int j) {
    if (j < 0 || j >= num_joysticks || j >= MAX_JOYSTICKS) return false;
    const JOYSTICK_INFO& d = joy[j];
    for (int b = 0; b < d.num_buttons && b < MAX_JOYSTICK_BUTTONS; ++b)
        if (d.button[b].b) return true;
    if (d.is_gamepad && (d.dpad_x != 0 || d.dpad_y != 0)) return true;
    for (int s = 0; s < d.num_sticks && s < MAX_JOYSTICK_STICKS; ++s)
        for (int a = 0; a < d.stick[s].num_axis && a < MAX_JOYSTICK_AXIS; ++a)
            if (d.stick[s].axis[a].d1 || d.stick[s].axis[a].d2) return true;
    return false;
}

static bool DeviceRowLit(int j) {
    static unsigned long long s_litUntilMs[MAX_JOYSTICKS] = {};
    if (j < 0 || j >= MAX_JOYSTICKS) return false;
    const unsigned long long now = (unsigned long long)MenuNowMs();
    if (DevicePressedNow(j)) s_litUntilMs[j] = now + 400;
    return now < s_litUntilMs[j];
}

// The other way round: rumble the controller whose row the cursor is on (left or right on the
// row), and flash that row's name while its motors run. One controller at a time. The motors are
// stopped by DeviceRumbleTick, which runs every frame whether or not the menu is open (see
// menu_rumble_tick), so closing the menu mid-rumble cannot leave a pad running.
static int    s_rumbleJoy = -1;
static double s_rumbleUntilMs = 0.0;
constexpr double kDeviceRumbleMs = 600.0;

static void DeviceRumbleStop() {
    if (s_rumbleJoy >= 0) joystick_stop_rumble(s_rumbleJoy);
    s_rumbleJoy = -1;
}

static void DeviceRumbleStart(int j) {
    if (!joystick_has_rumble(j)) return;
    if (s_rumbleJoy >= 0 && s_rumbleJoy != j) DeviceRumbleStop();
    if (joystick_set_rumble(j, 0.7f, 0.7f)) {
        s_rumbleJoy = j;
        s_rumbleUntilMs = MenuNowMs() + kDeviceRumbleMs;
    }
}

static void DeviceRumbleTick() {
    if (s_rumbleJoy < 0) return;
    if (MenuNowMs() >= s_rumbleUntilMs || !joystick_is_connected(s_rumbleJoy)) DeviceRumbleStop();
}

static bool DeviceRumbling(int j) { return j >= 0 && j == s_rumbleJoy; }

// DEVICES: one row per connected joystick and per mouse device (spinners and trackballs are mice):
// the display name, the player using it, and ">>" to its screen. ADVANCED adds the per-type defaults
// screens and 4-WAY GATE, under a heading, last. A joystick's row lights while that joystick is
// being pressed (DeviceRowLit); left or right on the row rumbles it (DeviceRumbleStart).
void MenuManager::BuildDevicesMenu() {
    m_stickTestSig = DeviceSetSignature();
    m_mouseSig = MouseSetSignature();

    int shown = 0;
    const int n = (std::max)(0, (std::min)(num_joysticks, (int)MAX_JOYSTICKS));
    for (int j = 0; j < n; ++j) {
        if (!joystick_is_connected(j)) continue;
        ++shown;
        // Not a MenuItem::Link: a link shows no value, and this row shows the player.
        MenuItem it;
        const char* nm = joystick_get_display_name(j);
        it.label = nm ? nm : "?";
        it.opensPage = true;
        // The players using it are in the row's value; the hint says how to find a pad.
        // Only a pad that can rumble offers it. The list is rebuilt when devices change.
        const bool canRumble = joystick_has_rumble(j);
        it.footerHint = canRumble ? "BTN1 OPENS   </> RUMBLE   OR PRESS THE PAD"
                                  : "BTN1 OPENS  -  PRESS A PAD TO FIND IT";
        it.isLit = [j]() { return DeviceLive(j) && DeviceRowLit(j); };
        it.isFlashing = [j]() { return DeviceRumbling(j); };
        it.getValueDisplay = [j]() -> std::string {
            return DeviceLive(j) ? PlayerTags(PlayersUsingJoy(j)) : std::string();
        };
        it.onAdjust = [j](int) { if (DeviceLive(j)) DeviceRumbleStart(j); };
        it.hasLeft  = []() { return false; };
        it.hasRight = []() { return false; };
        it.onActivate = [this, j]() {
            if (!DeviceLive(j)) return;
            m_devicePageJoy = j;
            m_deviceForGame = false;   // always opens on ALL GAMES; FOR switches to the running game
            TransitionTo(MenuID::DevicePage);
        };
        m_items.push_back(it);
    }
    // Mice are listed whether or not ADVANCED is on: a trackball owner must find SPEED without it.
    const int nm = RawInput_GetMouseCount();
    for (int i = 0; i < nm; ++i) {
        const char* pp = RawInput_GetMousePath(i);
        if (!pp || !*pp) continue;   // no stable identity: nothing to save against
        ++shown;
        const std::string path = pp;
        const char* mn = RawInput_GetMouseName(i);
        MenuItem it;
        it.label = mn ? mn : "?";
        it.opensPage = true;
        it.footerHint = DeviceRowHint(PlayersUsingMouse(path));
        it.getValueDisplay = [path]() -> std::string {
            return RawInput_FindMouseByPath(path.c_str()) < 0 ? std::string() : PlayerTags(PlayersUsingMouse(path));
        };
        it.onAdjust = [](int) {};
        it.hasLeft  = []() { return false; };
        it.hasRight = []() { return false; };
        it.onActivate = [this, path]() {
            if (RawInput_FindMouseByPath(path.c_str()) < 0) return;
            m_mousePagePath = path;
            TransitionTo(MenuID::MousePage);
        };
        m_items.push_back(it);
    }
    if (shown == 0) {
        MenuItem none;
        none.label = "NO DEVICES CONNECTED";
        none.readOnly = true;
        none.getValueDisplay = []() { return std::string(); };
        m_items.push_back(none);
    }

    // The ADVANCED switch itself is on the INPUT tab; with it off neither the heading nor the rows
    // are built (the settings keep their values).
    if (config.input_advanced) {
        m_items.push_back(MakeHeadingItem("-- ADVANCED --"));
        const JoyClass classes[3] = { JoyClass::Gamepad, JoyClass::Arcade, JoyClass::AnalogStick };
        const char* const labels[3] = { "DEFAULTS: GAMEPADS", "DEFAULTS: ARCADE STICKS", "DEFAULTS: ANALOG STICKS" };
        for (int k = 0; k < 3; ++k) {
            const JoyClass c = classes[k];
            MenuItem link = MenuItem::Link(labels[k], [this, c]() {
                m_defaultsClass = c;
                TransitionTo(MenuID::TypeDefaults);
            });
            link.footerHint = std::string("BTN1 OPENS  -  ALL ") + TypePlural(c);
            m_items.push_back(link);
        }
        MenuItem gate = MenuItem::Integer("4-WAY GATE", &config.stick_4way_gate, 0, 1, { "OFF", "ON" });
        gate.saveGroup = MenuID::Devices;
        gate.scope = MenuItem::Scope::Global;
        m_items.push_back(gate);
    }
}

// The screen of one joystick (m_devicePageJoy): FOR, DEAD ZONE, CALIBRATE, the live readout and, with
// ADVANCED on, the rest of the device's settings. One implementation of each row, by position:
//   ALL GAMES, stable id : every row edits the device's own section (custom is written on the first edit)
//   ALL GAMES, no id     : DEAD ZONE, SATURATION, DIGITAL THRESHOLD, HYSTERESIS and TRIGGER THRESHOLD edit the
//                          type's aae.ini values; the rest is greyed (NOT AVAILABLE)
//   the game             : DEAD ZONE, SATURATION, DIGITAL THRESHOLD and CURVE edit the game's section for the
//                          device's type; the rest says ALL GAMES ONLY
// Every closure re-checks that the slot still holds the device the screen was built for (and that FOR
// is still where it was) before it reads joy[] or writes the store. Edits write the store, mark it
// dirty and re-resolve so the shaping pass picks them up at once; leaving the screen saves the file.
void MenuManager::BuildDevicePageMenu() {
    const int j = m_devicePageJoy;
    // CALIBRATE's status and offer rows survive only the rebuild that was asked
    // to keep them (EndCalCapture's, and the offer's own); any other rebuild (or
    // leaving the page) drops them.
    const bool keepCal = m_calKeepStatus;
    m_calKeepStatus = false;
    if (!keepCal) { m_calStatus.clear(); m_calOfferDz = 0; }
    m_calOfferRow = -1;
    if (!DeviceLive(j)) {
        MenuItem gone;
        gone.label = "DEVICE NOT CONNECTED";
        gone.readOnly = true;
        gone.getValueDisplay = []() { return std::string(); };
        m_items.push_back(gone);
        return;
    }
    m_stickTestSig = DeviceSetSignature();
    m_devicePageStartRow = -1;   // set below to the DEAD ZONE row the cursor starts on

    const char* idp = joystick_get_settings_id(j);   // settings identity (not the player-assignment id)
    const std::string id = idp ? idp : "";
    const bool stable = input_settings_id_is_stable(id.c_str());
    const bool adv = config.input_advanced != 0;
    const std::string game = input_settings_game();
    if (game.empty()) m_deviceForGame = false;      // the front end has no game to switch to
    const bool forGame = m_deviceForGame;
    m_deviceBuiltForGame = forGame;
    const bool own = stable && !forGame;            // rows edit the device's own section
    const std::string gameName = RunningGameName();
    const ResolveOut* r0 = input_settings_device(j);
    const JoyClass c = r0 ? r0->shape.cls : AutoClassOf(j);

    // Still the same device in the same slot, and this screen still shows it.
    auto deviceHere = [this, j, id]() -> bool {
        if (m_devicePageJoy != j || !DeviceLive(j)) return false;
        const char* cur = joystick_get_settings_id(j);
        return cur && id == cur;
    };
    // The same, and FOR still where the rows were built for (until the rebuild, the rows go inert).
    const std::function<bool()> live = [this, deviceHere, forGame]() {
        return deviceHere() && m_deviceForGame == forGame;
    };
    auto applyEdit = []() {
        input_settings_mark_dirty();
        input_settings_resolve_all();
    };
    auto nameOf = [j]() -> const char* { return joystick_get_display_name(j); };

    // The hint line says whom the selected setting affects (at most 44 characters, to fit with BTN2 BACK).
    std::string hint;
    if (forGame) {
        const std::string prefix = std::string("ALL ") + TypePlural(c) + ", ";
        hint = prefix + FitText(gameName, 44 - prefix.size() - 5) + " ONLY";
    }
    else {
        hint = !stable                       ? std::string("ALL ") + TypePlural(c) + ", EVERY GAME"
             : input_id_is_xinput_model(id.c_str()) ? std::string("THIS CONTROLLER MODEL, EVERY GAME")
                                                    : std::string("THIS DEVICE, EVERY GAME");
    }
    // A setting row this position cannot change.
    auto locked = [&](const char* label) {
        if (forGame) m_items.push_back(MakeLockedItem(label, "ALL GAMES ONLY", "SWITCH FOR TO ALL GAMES TO CHANGE THIS"));
        else         m_items.push_back(MakeLockedItem(label, "NOT AVAILABLE", "NOT AVAILABLE FOR THIS DEVICE"));
    };

    // The result of the CALIBRATE that just ended on its own page, first on this page.
    if (own && !m_calStatus.empty()) {
        MenuItem st;
        st.label = m_calStatus;
        st.readOnly = true;
        st.getValueDisplay = []() { return std::string(); };
        m_items.push_back(st);
        if (m_calOfferDz > 0) {
            m_calOfferRow = (int)m_items.size();
            const int n = m_calOfferDz;
            MenuItem of;
            of.label = "SET DEAD ZONE " + std::to_string(n) + "%?";
            of.isAction = true;
            of.getValueDisplay = []() { return std::string("BTN1 = YES"); };
            of.hasLeft  = []() { return false; };
            of.hasRight = []() { return false; };
            of.onAdjust = [](int) {};
            of.onActivate = [this, j, n, live, id, nameOf, applyEdit]() {
                m_calOfferDz = 0;
                if (!live()) return;
                ResolveOut base;
                if (!input_settings_device_base(j, &base)) return;
                input_edit_set_device_field(input_settings_store(), id, nameOf(), IF_DEADZONE, n, base.shape.params);
                applyEdit();
                m_calKeepStatus = true;
                RebuildCurrentMenu();
            };
            m_items.push_back(of);
        }
    }

    // FOR: ALL GAMES / the running game. Only two positions; in the front end there is no game.
    {
        MenuItem fr;
        fr.label = "FOR";
        if (game.empty()) {
            fr.readOnly = true;
            fr.footerHint = "NO GAME IS RUNNING";
            fr.getValueDisplay = []() { return std::string("ALL GAMES"); };
        }
        else {
            fr.cycles = true;
            fr.footerHint = "ALL GAMES, OR ONLY THE RUNNING GAME";
            fr.getValueDisplay = [this, gameName]() {
                return m_deviceForGame ? FitText(gameName, 16) : std::string("ALL GAMES");
            };
            // The rows are rebuilt for the new position by CheckStickTestDevices (not from inside
            // this call, which would destroy the closure while it runs).
            fr.onAdjust = [this, deviceHere](int dir) {
                if (!deviceHere()) return;
                m_deviceForGame = dir > 0;
            };
            fr.hasLeft  = [this]() { return m_deviceForGame; };
            fr.hasRight = [this]() { return !m_deviceForGame; };
            fr.onActivate = []() {};
        }
        m_items.push_back(fr);
    }

    // The device's own percent rows (ALL GAMES, stable id) and the type's (no id) share one slider
    // each; the game position has its own. DEAD ZONE, SATURATION, DIGITAL THRESHOLD: all three positions.
    auto addTypeOrDevice = [&](const char* label, TypeField tf, const DevicePct& d) {
        if (forGame)      locked(label);
        else if (!stable) m_items.push_back(MakeTypeFieldItem(label, c, tf, hint, live));
        else              m_items.push_back(MakeDevicePctItem(label, live, j, d, hint));
    };
    auto fieldPct = [&](InputField f) {
        DevicePct d;
        d.get    = [f](const ResolveOut& b) { return StickFieldPct(b, f); };
        d.bounds = [f](const ResolveOut& b, int* lo, int* hi) { StickFieldBounds(b, f, lo, hi); };
        d.set    = [id, j, f](const ResolveOut& b, int nv) {
            input_edit_set_device_field(input_settings_store(), id, joystick_get_display_name(j), f, nv, b.shape.params);
        };
        return d;
    };
    auto addField = [&](const char* label, InputField f, TypeField tf) {
        if (forGame) m_items.push_back(MakeGameFieldItem(label, f, live, j, game, c, hint));
        else         addTypeOrDevice(label, tf, fieldPct(f));
    };

    m_devicePageStartRow = (int)m_items.size();
    addField("DEAD ZONE", IF_DEADZONE, TF_DEADZONE);

    // CALIBRATE only when there is something to learn: a stick with raw values or the two triggers.
    {
        bool anyRaw = joy[j].num_triggers == 2;
        for (int s = 0; s < joy[j].num_sticks && s < MAX_JOYSTICK_STICKS; ++s)
            if (joy[j].stick[s].has_raw && joy[j].stick[s].num_axis > 0) anyRaw = true;
        if (anyRaw) {
            if (!own) {
                locked("CALIBRATE");
            }
            else {
                MenuItem cal;
                cal.label = "CALIBRATE";
                cal.isAction = true;
                cal.footerHint = "BTN1 CALIBRATES THIS DEVICE";
                cal.getValueDisplay = [live, j]() -> std::string {
                    if (!live()) return std::string();
                    const ResolveOut* r = input_settings_device(j);
                    return (r && r->calibrated) ? "CALIBRATED" : "";
                };
                cal.hasLeft  = []() { return false; };
                cal.hasRight = []() { return false; };
                cal.onAdjust = [](int) {};
                cal.onActivate = [this, live, j]() {
                    if (!live()) return;
                    StartCalCapture(j);
                };
                m_items.push_back(cal);
            }
        }
    }

    m_items.push_back(MakeHeadingItem("-- LIVE --"));
    AddStickTestRows(j);

    if (!adv) return;

    m_items.push_back(MakeHeadingItem("-- ADVANCED --"));

    // TYPE: AUTO / GAMEPAD / ARCADE / ANALOG STICK. 0 = no user choice.
    if (!own) {
        locked("TYPE");
    }
    else {
        auto classIdx = [live, j]() -> int {
            if (!live()) return 0;
            const ResolveOut* r = input_settings_device(j);
            if (!r || r->class_src != JoyClassSource::User) return 0;
            return (int)r->shape.cls + 1;
        };
        MenuItem cls;
        cls.label = "TYPE";
        cls.cycles = true;
        cls.saveGroup = MenuID::Devices;
        cls.footerHint = hint;
        cls.getValueDisplay = [live, classIdx, j]() -> std::string {
            if (!live()) return std::string();
            const int idx = classIdx();
            if (idx == 0)
                return std::string("AUTO (") + AutoClassShort(AutoClassOf(j)) + ")";
            return joy_class_label((JoyClass)(idx - 1));
        };
        cls.onAdjust = [live, classIdx, id, nameOf, applyEdit](int dir) {
            if (!live()) return;
            const int cur = classIdx();
            const int nv = std::clamp(cur + dir, 0, 3);
            if (nv == cur) return;
            input_edit_set_class(input_settings_store(), id, nameOf(), nv - 1);
            applyEdit();
        };
        cls.hasLeft  = [live, classIdx]() { return live() && classIdx() > 0; };
        cls.hasRight = [live, classIdx]() { return live() && classIdx() < 3; };
        cls.onActivate = []() {};
        m_items.push_back(cls);
    }

    addField("SATURATION", IF_SATURATION, TF_SATURATION);
    addField("DIGITAL THRESHOLD", IF_THRESHOLD, TF_THRESHOLD);

    {
        DevicePct hy;
        hy.get    = [](const ResolveOut& b) { return input_percent(b.shape.params.hysteresis); };
        hy.bounds = [](const ResolveOut& b, int* lo, int* hi) { *lo = 0; *hi = StickFieldPct(b, IF_THRESHOLD); };
        hy.set    = [id, j](const ResolveOut& b, int nv) {
            input_edit_set_device_hysteresis(input_settings_store(), id, joystick_get_display_name(j), nv, b.shape.params);
        };
        addTypeOrDevice("HYSTERESIS", TF_HYSTERESIS, hy);
    }
    // The analog trigger threshold: devices with two analog triggers (the type values only exist for gamepads).
    if (joy[j].num_triggers == 2 && (forGame || stable || TypeFieldPtr(c, TF_TRIGGER))) {
        DevicePct tr;
        tr.get    = [](const ResolveOut& b) { return input_percent(b.shape.trigger_threshold); };
        tr.bounds = [](const ResolveOut&, int* lo, int* hi) { *lo = 1; *hi = 100; };
        tr.set    = [id, j](const ResolveOut& b, int nv) {
            input_edit_set_device_trigger_threshold(input_settings_store(), id, joystick_get_display_name(j), nv, b.shape.params);
        };
        addTypeOrDevice("TRIGGER THRESHOLD", TF_TRIGGER, tr);
    }

    // Feel rows: the device's own values, ALL GAMES with a stable id only (CURVE also per game).
    auto addFeel = [&](const char* label, const DeviceFeel& d) {
        if (!own) locked(label);
        else      m_items.push_back(MakeDeviceFeelItem(label, live, j, d, hint));
    };
    {
        DeviceFeel sh;
        sh.text     = [](const ResolveOut& r) { return std::string(r.shape.params.radial ? "CIRCLE" : "CROSS"); };
        sh.canLeft  = [](const ResolveOut& r) { return !r.shape.params.radial; };
        sh.canRight = [](const ResolveOut& r) { return r.shape.params.radial; };
        sh.edit     = [id, nameOf](const ResolveOut& base, int dir) {
            const bool want = dir < 0;   // left = CIRCLE, right = CROSS
            if (base.shape.params.radial == want) return;
            input_edit_set_device_shape(input_settings_store(), id, nameOf(), want, base.shape.params);
        };
        addFeel("DEAD ZONE SHAPE", sh);
    }
    // CURVE 0.5 .. 3.0 by 0.1.
    if (forGame) {
        m_items.push_back(MakeGameCurveItem(live, j, game, c, hint));
    }
    else {
        DeviceFeel cu;
        cu.text     = [](const ResolveOut& r) { return CurveText(input_curve_tenths(r.shape.feel.curve), false); };
        cu.canLeft  = [](const ResolveOut& r) { return input_curve_tenths(r.shape.feel.curve) > 5; };
        cu.canRight = [](const ResolveOut& r) { return input_curve_tenths(r.shape.feel.curve) < 30; };
        cu.edit     = [id, nameOf](const ResolveOut& base, int dir) {
            const int cur = input_curve_tenths(base.shape.feel.curve);
            const int nv = std::clamp(cur + (dir < 0 ? -1 : 1), 5, 30);
            if (nv == cur) return;
            input_edit_set_device_curve(input_settings_store(), id, nameOf(), nv, base.shape.params);
        };
        addFeel("CURVE", cu);
    }
    // ANTI DEAD ZONE 0 .. 50 % by 1.
    if (!own) {
        locked("ANTI DEAD ZONE");
    }
    else {
        DevicePct an;
        an.get    = [](const ResolveOut& b) { return input_percent(b.shape.feel.anti_deadzone); };
        an.bounds = [](const ResolveOut&, int* lo, int* hi) { *lo = 0; *hi = 50; };
        an.set    = [id, j](const ResolveOut& b, int nv) {
            input_edit_set_device_anti_deadzone(input_settings_store(), id, joystick_get_display_name(j), nv, b.shape.params);
        };
        an.scale  = 50;
        m_items.push_back(MakeDevicePctItem("ANTI DEAD ZONE", live, j, an, hint));
    }
    // SMOOTHING (LAG): OFF, 5, 10, 20, 40 ms; one step per press, no wrap.
    {
        DeviceFeel sm;
        sm.text     = [](const ResolveOut& r) {
            const int ms = kSmoothingMs[SmoothingIndex(r)];
            return ms == 0 ? std::string("OFF") : std::to_string(ms) + " MS";
        };
        sm.canLeft  = [](const ResolveOut& r) { return SmoothingIndex(r) > 0; };
        sm.canRight = [](const ResolveOut& r) { return SmoothingIndex(r) < 4; };
        sm.edit     = [id, nameOf](const ResolveOut& base, int dir) {
            const int cur = SmoothingIndex(base);
            const int ni = std::clamp(cur + (dir < 0 ? -1 : 1), 0, 4);
            if (ni == cur) return;
            input_edit_set_device_smoothing(input_settings_store(), id, nameOf(), kSmoothingMs[ni], base.shape.params);
        };
        addFeel("SMOOTHING (LAG)", sm);
    }

    // INVERT / SWAP per stick: the stick's two axes, when it has raw values.
    auto addToggle = [&](const std::string& label, std::function<bool(const ResolveOut&)> get,
                         std::function<void(bool)> set) {
        MenuItem it;
        it.label = label;
        it.cycles = true;
        it.saveGroup = MenuID::Devices;
        it.footerHint = hint;
        it.getValueDisplay = [live, j, get]() -> std::string {
            if (!live()) return std::string();
            const ResolveOut* r = input_settings_device(j);
            return (r && get(*r)) ? "ON" : "OFF";
        };
        it.onAdjust = [live, j, get, set, applyEdit](int dir) {
            if (!live()) return;
            const ResolveOut* r = input_settings_device(j);
            if (!r) return;
            const bool want = dir > 0;
            if (get(*r) == want) return;
            set(want);
            applyEdit();
        };
        it.hasLeft  = [live, j, get]() { const ResolveOut* r = live() ? input_settings_device(j) : nullptr; return r && get(*r); };
        it.hasRight = [live, j, get]() { const ResolveOut* r = live() ? input_settings_device(j) : nullptr; return r && !get(*r); };
        it.onActivate = []() {};
        m_items.push_back(it);
    };
    for (int s = 0; s < 2 && s < joy[j].num_sticks; ++s) {
        if (!joy[j].stick[s].has_raw || joy[j].stick[s].num_axis < 2) continue;
        const char* sfx = (s == 0) ? "" : "2";
        for (int a = 0; a < 2; ++a) {
            const std::string label = std::string("INVERT ") + (a == 0 ? "X" : "Y") + sfx;
            if (!own) { locked(label.c_str()); continue; }
            addToggle(label,
                [s, a](const ResolveOut& r) { return r.shape.invert[s][a]; },
                [=](bool on) { input_edit_set_invert(input_settings_store(), id, nameOf(), s, a, on); });
        }
        const std::string swapLabel = std::string("SWAP X") + sfx + " AND Y" + sfx;
        if (!own) { locked(swapLabel.c_str()); continue; }
        addToggle(swapLabel,
            [s](const ResolveOut& r) { return r.shape.swap_xy[s]; },
            [=](bool on) { input_edit_set_swap(input_settings_store(), id, nameOf(), s, on); });
    }

    if (!own) {
        locked("RESET CALIBRATION");
    }
    else {
        AddTwoPressRow("RESET CALIBRATION", "BTN1 CLEARS CALIBRATION, EVERY GAME", MenuID::Devices,
            [this, live, id, applyEdit]() {
                if (!live()) return;
                input_edit_clear_cal(input_settings_store(), id);
                applyEdit();
                RebuildCurrentMenu();
            });
    }

    if (forGame) {
        AddTwoPressRow("RESET FOR THIS GAME", std::string("BTN1 CLEARS ALL ") + TypePlural(c) + " FOR THIS GAME",
            MenuID::Devices, [this, live, game, c, applyEdit]() {
                if (!live()) return;
                input_edit_reset_game(input_settings_store(), game, c);
                applyEdit();
                RebuildCurrentMenu();
            });
    }
    else if (!stable) {
        locked("RESET THIS DEVICE");
    }
    else {
        AddTwoPressRow("RESET THIS DEVICE", "BTN1 BACK TO THE TYPE DEFAULTS, EVERY GAME", MenuID::Devices,
            [this, live, id, applyEdit]() {
                if (!live()) return;
                input_edit_reset_device(input_settings_store(), id);
                applyEdit();
                RebuildCurrentMenu();
            });
    }
}

// The screen of one mouse (m_mousePagePath): a spinner or trackball's SPEED and COUNTS PER TURN and a
// live readout. The settings are stored against the device path and only take effect for a player that
// has this mouse assigned on PLAYERS. Every closure re-checks the mouse is still attached.
void MenuManager::BuildMousePageMenu() {
    // The learn result row survives only the rebuild that was asked to keep it (EndMouseLearn's).
    const bool keepLearn = m_learnKeepStatus;
    m_learnKeepStatus = false;
    if (!keepLearn) m_learnStatus.clear();
    const std::string path = m_mousePagePath;
    const int mi = path.empty() ? -1 : RawInput_FindMouseByPath(path.c_str());
    if (mi < 0) {
        MenuItem gone;
        gone.label = "MOUSE NOT CONNECTED";
        gone.readOnly = true;
        gone.getValueDisplay = []() { return std::string(); };
        m_items.push_back(gone);
        return;
    }
    m_mouseSig = MouseSetSignature();

    const char* nmp = RawInput_GetMouseName(mi);
    const std::string name = nmp ? nmp : "";
    auto live = [this, path]() -> bool {
        return m_mousePagePath == path && RawInput_FindMouseByPath(path.c_str()) >= 0;
    };

    // The result of the COUNTS PER TURN learn that just ended on its own page, first on this page.
    if (!m_learnStatus.empty()) {
        MenuItem st;
        st.label = m_learnStatus;
        st.readOnly = true;
        st.getValueDisplay = []() { return std::string(); };
        m_items.push_back(st);
    }

    // The settings below only apply to a mouse a player uses (PLAYERS decides which).
    if (PlayersUsingMouse(path).empty()) {
        MenuItem note;
        note.label = "ASSIGN IN PLAYERS FIRST";
        note.readOnly = true;
        note.wideIfNoValue = true;
        note.footerHint = "THE SETTINGS APPLY ONLY TO AN ASSIGNED MOUSE";
        note.getValueDisplay = []() { return std::string(); };
        m_items.push_back(note);
    }

    // SPEED: percent of the counts the mouse delivers, 10..400 by 5; this device, every game.
    MenuItem sens;
    sens.label = "SPEED";
    sens.saveGroup = MenuID::Devices;
    sens.footerHint = "THIS DEVICE, EVERY GAME";
    sens.getValueDisplay = [live, path]() -> std::string {
        if (!live()) return std::string();
        return std::to_string(input_settings_mouse_sensitivity(path.c_str())) + "%";
    };
    sens.getFraction = [live, path]() -> float {
        if (!live()) return 0.0f;
        return std::clamp((input_settings_mouse_sensitivity(path.c_str()) - 10) / 390.0f, 0.0f, 1.0f);
    };
    sens.onAdjust = [live, path, name](int dir) {
        if (!live()) return;
        const int cur = input_settings_mouse_sensitivity(path.c_str());
        const int nv = std::clamp(cur + 5 * dir, 10, 400);
        if (nv != cur) input_settings_set_mouse_sensitivity(path.c_str(), name.c_str(), nv);
    };
    sens.hasLeft  = [live, path]() { return live() && input_settings_mouse_sensitivity(path.c_str()) > 10; };
    sens.hasRight = [live, path]() { return live() && input_settings_mouse_sensitivity(path.c_str()) < 400; };
    sens.onActivate = []() {};
    m_items.push_back(sens);

    // COUNTS PER TURN: <n> or NOT SET; opens the learn screen.
    MenuItem cpt;
    cpt.label = "COUNTS PER TURN";
    cpt.opensPage = true;
    cpt.saveGroup = MenuID::Devices;
    cpt.footerHint = "BTN1 OPENS  -  THIS DEVICE, EVERY GAME";
    cpt.getValueDisplay = [live, path]() -> std::string {
        if (!live()) return std::string();
        const int n = input_settings_mouse_cpt_raw(path.c_str());
        return n > 0 ? std::to_string(n) : std::string("NOT SET");
    };
    cpt.hasLeft  = []() { return false; };
    cpt.hasRight = []() { return false; };
    cpt.onAdjust = [](int) {};
    cpt.onActivate = [this, live, path, name]() {
        if (!live()) return;
        StartMouseLearn(path, name);
    };
    m_items.push_back(cpt);

    // The live readout: this frame's counts (read by CheckStickTestDevices while this screen is open)
    // and the buttons held.
    m_items.push_back(MakeHeadingItem("-- LIVE --"));
    {
        MenuItem mv;
        mv.label = "  MOVEMENT";
        mv.readOnly = true;
        mv.getValueDisplay = [this, live]() -> std::string {
            if (!live()) return std::string();
            char buf[32];
            snprintf(buf, sizeof(buf), "X %+d  Y %+d", m_mouseLiveX, m_mouseLiveY);
            return buf;
        };
        m_items.push_back(mv);

        MenuItem bt;
        bt.label = "  BUTTONS";
        bt.readOnly = true;
        bt.getValueDisplay = [live, path]() -> std::string {
            if (!live()) return std::string();
            const int mi = RawInput_FindMouseByPath(path.c_str());
            if (mi < 0) return std::string();
            const int b = RawInput_GetMouseButtons(mi);
            std::string s;
            auto add = [&s](bool on, const char* w) { if (on) { if (!s.empty()) s += ' '; s += w; } };
            add((b & 1) != 0, "LEFT"); add((b & 2) != 0, "RIGHT"); add((b & 4) != 0, "MIDDLE");
            return s;
        };
        m_items.push_back(bt);
    }

    // Two presses; clears the speed and the counts per turn of this mouse.
    AddTwoPressRow("RESET THIS DEVICE", "BTN1 BACK TO 100% AND NO COUNTS PER TURN", MenuID::Devices,
        [this, live, path, name]() {
            if (!live()) return;
            input_settings_set_mouse_sensitivity(path.c_str(), name.c_str(), 100);
            input_settings_set_mouse_cpt(path.c_str(), name.c_str(), 0);
            RebuildCurrentMenu();
        });
}

// The text of the one instruction row of the calibration screen, by phase. It is the only
// instruction on the page: the label is replaced in place each frame (PollCalCapture).
std::string MenuManager::CalInstruction() const {
    if (m_cal.phase == CalPhase::Rest) return "LET GO OF THE STICK";
    if (MenuNowMs() < m_calEarlyUntilMs) return "MOVE THE STICK FIRST";
    bool stick2 = false;
    for (int s = 0; s < m_cal.num_sticks; ++s)
        if (m_cal.num_axis[s] >= 2) stick2 = true;
    return stick2 ? "MOVE STICK TO ALL EDGES" : "MOVE EVERY CONTROL FULLY";
}

// CALIBRATE, on its own page: the instruction row, a blank row, then one live row per calibratable
// stick axis and trigger of the device (the backend raw values the capture itself reads). Every
// row is read-only; the capture masks navigation (m_isPolling), so the cursor stays on the
// instruction row. The axes and triggers are the ones cal_capture_begin takes.
void MenuManager::BuildCalibrateMenu() {
    const int j = m_calJoy;
    m_stickTestSig = DeviceSetSignature();
    if (!DeviceLive(j)) {
        MenuItem gone;
        gone.label = "DEVICE NOT CONNECTED";
        gone.readOnly = true;
        gone.getValueDisplay = []() { return std::string(); };
        m_items.push_back(gone);
        return;
    }

    MenuItem ins;
    ins.label = CalInstruction();
    ins.readOnly = true;
    ins.wideIfNoValue = true;
    ins.getValueDisplay = [this]() -> std::string {
        if (!m_calActive || m_cal.phase != CalPhase::Rest) return std::string();
        char buf[16];
        snprintf(buf, sizeof(buf), "%.1f", m_cal.rest_left);
        return buf;
    };
    m_items.push_back(ins);

    MenuItem gap;
    gap.readOnly = true;
    gap.getValueDisplay = []() { return std::string(); };
    m_items.push_back(gap);

    auto pct = [](float v) { return (int)std::lround(std::clamp(v, -1.0f, 1.0f) * 100.0f); };
    const int ns = (std::max)(0, (std::min)(joy[j].num_sticks, (int)MAX_JOYSTICK_STICKS));
    for (int s = 0; s < ns; ++s) {
        if (!joy[j].stick[s].has_raw) continue;
        const int na = (std::max)(0, (std::min)(joy[j].stick[s].num_axis, (int)MAX_JOYSTICK_AXIS));
        for (int a = 0; a < na; ++a) {
            const JOYSTICK_STICK_INFO& st = joy[j].stick[s];
            std::string label = st.name ? st.name : "STICK";
            const char* an = st.axis[a].name;
            if (an && an[0]) { label += " "; label += an; }

            auto rawOf = [j, s, a](float* out) -> bool {
                if (j < 0 || j >= num_joysticks || j >= MAX_JOYSTICKS) return false;
                if (s >= joy[j].num_sticks || s >= MAX_JOYSTICK_STICKS) return false;
                if (a >= joy[j].stick[s].num_axis || a >= MAX_JOYSTICK_AXIS) return false;
                *out = joy[j].stick[s].axis[a].raw;
                return true;
            };
            MenuItem it;
            it.label = label;
            it.readOnly = true;
            it.getValueDisplay = [rawOf, pct]() -> std::string {
                float v;
                if (!rawOf(&v)) return std::string();
                char buf[24];
                snprintf(buf, sizeof(buf), "R%+d%%", pct(v));
                return buf;
            };
            it.getFraction = [rawOf]() -> float {
                float v;
                return rawOf(&v) ? std::clamp((v + 1.0f) * 0.5f, 0.0f, 1.0f) : 0.5f;
            };
            m_items.push_back(it);
        }
    }

    if (joy[j].num_triggers == 2) {
        for (int t = 0; t < 2; ++t) {
            MenuItem it;
            it.label = t == 0 ? "LEFT TRIGGER" : "RIGHT TRIGGER";
            it.readOnly = true;
            it.getValueDisplay = [j, t]() -> std::string {
                if (j >= num_joysticks || j >= MAX_JOYSTICKS) return std::string();
                char buf[24];
                snprintf(buf, sizeof(buf), "%d%%",
                    (int)std::lround(std::clamp(joy[j].trigger[t], 0.0f, 1.0f) * 100.0f));
                return buf;
            };
            it.getFraction = [j, t]() -> float {
                if (j >= num_joysticks || j >= MAX_JOYSTICKS) return 0.0f;
                return std::clamp(joy[j].trigger[t], 0.0f, 1.0f);
            };
            m_items.push_back(it);
        }
    }
}

// The instruction of the spinner learn screen: TURN THE SPINNER FIRST for a moment after a finish
// press that came too early.
std::string MenuManager::LearnInstruction() const {
    return MenuNowMs() < m_learnEarlyUntilMs ? "TURN THE SPINNER FIRST" : "TURN SPINNER ONE FULL TURN";
}

// COUNTS PER TURN learn, on its own page: the instruction, a blank row and the absolute net X count
// so far. Read-only rows; navigation is masked while the learn runs.
void MenuManager::BuildSpinnerLearnMenu() {
    MenuItem ins;
    ins.label = LearnInstruction();
    ins.readOnly = true;
    ins.wideIfNoValue = true;
    ins.getValueDisplay = []() { return std::string(); };
    m_items.push_back(ins);

    MenuItem gap;
    gap.readOnly = true;
    gap.getValueDisplay = []() { return std::string(); };
    m_items.push_back(gap);

    MenuItem cnt;
    cnt.label = "COUNTS";
    cnt.readOnly = true;
    cnt.getValueDisplay = [this]() -> std::string {
        if (!m_learnActive) return std::string();
        return std::to_string(m_learnSum < 0 ? -m_learnSum : m_learnSum);
    };
    m_items.push_back(cnt);
}

void MenuManager::RebuildCurrentMenu() {
    m_items.clear();
    if (m_tabs.empty()) BuildTabList();

    if (m_page != MenuID::None) {
        switch (m_page) {
        case MenuID::MonoMonitor:
            BuildMonoMonitorMenu();
            TagItems(0, MenuID::MonoMonitor);
            AddResetRow(MenuID::MonoMonitor, "RESET THIS PAGE");
            break;
        case MenuID::ColorMonitor:
            BuildColorMonitorMenu();
            TagItems(0, MenuID::ColorMonitor);
            AddResetRow(MenuID::ColorMonitor, "RESET THIS PAGE");
            break;
        case MenuID::VectorMonitor: BuildVectorMonitorMenu(); TagItems(0, MenuID::VectorMonitor); break;
        case MenuID::DipSwitch:     BuildDipSwitchMenu();          break;
        case MenuID::Controls:      BuildControlsMenu();           break;
        case MenuID::AnalogControl: BuildAnalogControlMenu();      break;
        case MenuID::InputDevices:  BuildInputDevicesMenu();  TagItems(0, MenuID::InputDevices);  break;
        case MenuID::TypeDefaults:  BuildTypeDefaultsMenu();       break;
        case MenuID::Devices:       BuildDevicesMenu();            break;
        case MenuID::DevicePage:    BuildDevicePageMenu();         break;
        case MenuID::MousePage:     BuildMousePageMenu();          break;
        case MenuID::Calibrate:     BuildCalibrateMenu();          break;
        case MenuID::SpinnerLearn:  BuildSpinnerLearnMenu();       break;
        default: break;
        }
    }
    else {
        switch (CurrentTab()) {
        case Tab::Quick:   BuildQuickTab();   break;
        case Tab::Video:   BuildVideoMenu();  TagItems(0, MenuID::Video); break;
        case Tab::Monitor: BuildMonitorTab(); break;
        case Tab::Sound:   BuildSoundMenu();  TagItems(0, MenuID::Audio); break;
        case Tab::Input:   BuildInputTab();   break;
        case Tab::Game:    BuildGameTab();    break;
        default: break;
        }
    }

    if (m_selectedIndex >= (int)m_items.size())
        m_selectedIndex = m_items.empty() ? 0 : (int)m_items.size() - 1;
    if (m_selectedIndex < 0) m_selectedIndex = 0;
}

// ----------------------------------------------------------------------
// QUICK: the handful of things changed most often, one move from opening
// the menu. Volume, the picture settings for the kind of game running, the
// artwork switches, and the ways out. Every row here is the same setting
// that appears on its own tab.
// ----------------------------------------------------------------------
void MenuManager::BuildQuickTab() {
    const bool inGui = emulator_is_gui_active();
    const int  va    = MenuVideoAttr();

    PushPicked(BuildItemsFor(MenuID::Audio), "MAIN VOLUME");

    if (inGui || (va & VIDEO_TYPE_VECTOR) || va == 0) {
        const std::vector<MenuItem> v = BuildItemsFor(MenuID::VectorMonitor);
        PushPicked(v, "VECTOR GLOW");
        PushPicked(v, "PHOSPHOR TRAIL");
        PushPicked(v, "BEAM WIDTH");
        PushPicked(v, "MONITOR GAIN");
    }
    else if (va & VIDEO_TYPE_RASTER_BW) {
        const std::vector<MenuItem> m = BuildItemsFor(MenuID::MonoMonitor);
        PushPicked(m, "MONO EFFECT");
        PushPicked(m, "MONITOR COLOR");
        PushPicked(m, "SCANLINE RIPPLE");
    }
    else {
        const std::vector<MenuItem> c = BuildItemsFor(MenuID::ColorMonitor);
        PushPicked(c, "SCREEN EFFECT");
        PushPicked(c, "MASK STRENGTH");
        PushPicked(c, "SCANLINE STRENGTH");
    }

    {
        const std::vector<MenuItem> vid = BuildItemsFor(MenuID::Video);
        PushPicked(vid, "BACKDROP");
        PushPicked(vid, "OVERLAY");
        PushPicked(vid, "BEZEL ART");
        // In the frontend the style switch is the thing most likely wanted.
        if (inGui) {
            PushPicked(vid, "FRONTEND STYLE");
            PushPicked(vid, "FRONTEND FILTER");
            PushPicked(vid, "HIDE CLONES");
        }
    }

    // Pause from inside the menu. The pause key and chords are ignored while
    // the menu is open (a key being bound must not also pause), and beam
    // settings are easiest to judge on a still picture. This is the same
    // pause state those controls toggle; the menu itself never changes it.
    if (!inGui) {
        MenuItem pz;
        pz.label = "PAUSE GAME";
        pz.getValueDisplay = []() { return std::string(paused ? "YES" : "NO"); };
        pz.onAdjust = [](int dir) { emulator_set_paused(dir > 0 ? 1 : 0); };
        pz.onCycle  = []() { emulator_set_paused(paused ? 0 : 1); };
        pz.cycles   = true;
        pz.hasLeft  = []() { return paused != 0; };
        pz.hasRight = []() { return paused == 0; };
        pz.onActivate = []() {};
        m_items.push_back(pz);
    }

    // Quick Setup (the ROM and artwork folder walkthrough), game list only.
    if (inGui) {
        MenuItem qs = MenuItem::Link("QUICK SETUP",
            []() { set_menu_status(0); setup_wizard_open(true); });
        qs.isAction = true;
        m_items.push_back(qs);
    }

    {
        MenuItem back = MenuItem::Link(inGui ? "CLOSE MENU" : "RETURN TO GAME",
            []() { set_menu_status(0); });
        back.isAction = true;
        m_items.push_back(back);
    }
    {
        MenuItem quit = MenuItem::Link(inGui ? "EXIT AAE" : "EXIT GAME",
            []() { emulator_exit_from_menu(); });
        quit.isAction = true;
        m_items.push_back(quit);
    }
}

// ----------------------------------------------------------------------
// VECTOR / MONITOR: the full picture settings for the running game's kind
// of monitor. In the frontend it is the vector list (the global defaults),
// with the two raster pages one step away.
// ----------------------------------------------------------------------
void MenuManager::BuildMonitorTab() {
    const bool inGui = emulator_is_gui_active();
    const int  va    = MenuVideoAttr();

    if (inGui || (va & VIDEO_TYPE_VECTOR) || va == 0) {
        BuildVectorMonitorMenu();
        TagItems(0, MenuID::VectorMonitor);

        if (inGui) {
            m_items.push_back(MenuItem::Link("MONO MONITOR SETUP",
                [this]() { TransitionTo(MenuID::MonoMonitor); }));
            m_items.push_back(MenuItem::Link("COLOR MONITOR SETUP",
                [this]() { TransitionTo(MenuID::ColorMonitor); }));
        }
        else {
            // A color X-Y monitor was an ordinary shadow-mask tube, so color
            // vector games also run the color monitor settings.
            MenuItem link = MenuItem::Link("COLOR MASK OPTIONS",
                [this]() { TransitionTo(MenuID::ColorMonitor); });
            link.isDisabledFn = []() { return !is_color_vector_attr(MenuVideoAttr()); };
            link.disabledReason = "NOT A COLOR GAME";
            m_items.push_back(link);
        }
        // Beam settings only; the mono and color pages have their own reset.
        AddResetRow(MenuID::VectorMonitor, "RESET THIS TAB");
    }
    else if (va & VIDEO_TYPE_RASTER_BW) {
        BuildMonoMonitorMenu();
        TagItems(0, MenuID::MonoMonitor);
        AddResetRow(MenuID::MonoMonitor, "RESET THIS TAB");
    }
    else {
        BuildColorMonitorMenu();
        TagItems(0, MenuID::ColorMonitor);
        AddResetRow(MenuID::ColorMonitor, "RESET THIS TAB");
    }
}

// ----------------------------------------------------------------------
// INPUT: CONTROLS, DEVICES, PLAYERS, the ADVANCED switch and the controller guide.
// ----------------------------------------------------------------------
void MenuManager::BuildInputTab() {
    {
        MenuItem controls = MenuItem::Link("CONTROLS", [this]() {
            // Opens on the running game when there is one, else ALL GAMES; SHOW keeps its last value.
            m_controlsFor = emulator_is_gui_active() ? 1 : 2;
            TransitionTo(MenuID::Controls);
        });
        controls.footerHint = "WHAT EACH BUTTON AND KEY DOES";
        m_items.push_back(controls);
    }
    {
        MenuItem devices = MenuItem::Link("DEVICES", [this]() { TransitionTo(MenuID::Devices); });
        devices.footerHint = "HOW EACH PAD, STICK AND SPINNER BEHAVES";
        m_items.push_back(devices);
    }
    {
        MenuItem players = MenuItem::Link("PLAYERS", [this]() { TransitionTo(MenuID::InputDevices); });
        players.footerHint = "WHICH DEVICE EACH PLAYER USES";
        m_items.push_back(players);
    }

    // Saved to aae.ini [input] through the Devices group (SaveConfigIfRequired) when the tab is left;
    // the DEVICES screens see the new value on the next frame (DeviceSetSignature).
    {
        MenuItem adv = MenuItem::Integer("ADVANCED", &config.input_advanced, 0, 1, { "OFF", "ON" });
        adv.saveGroup = MenuID::Devices;
        adv.scope = MenuItem::Scope::Global;
        m_items.push_back(adv);
    }

    MenuItem help = MenuItem::Link("CONTROLLER HELP", []() {
        set_menu_status(0);        // close the menu so the guide has the screen
        controller_help_open();
    });
    help.isAction = true;
    m_items.push_back(help);
}

// ----------------------------------------------------------------------
// GAME: things that act on the running game. Not shown in the frontend.
// ----------------------------------------------------------------------
void MenuManager::BuildGameTab() {
    m_items.push_back(MenuItem::Link("DIP SWITCHES", [this]() { TransitionTo(MenuID::DipSwitch); }));

    // Two presses, like HDR RESET: the first arms it, moving the cursor away
    // disarms it.
    {
        auto armed = std::make_shared<bool>(false);
        const int rowIndex = (int)m_items.size();
        MenuItem rs;
        rs.label = "RESET GAME";
        rs.isAction = true;
        rs.getValueDisplay = [this, armed, rowIndex]() {
            if (m_selectedIndex != rowIndex) *armed = false;
            return std::string(*armed ? "PRESS AGAIN" : "");
        };
        rs.hasLeft  = []() { return false; };
        rs.hasRight = []() { return false; };
        rs.onAdjust = [armed](int) { *armed = false; };
        rs.onActivate = [armed]() {
            if (!*armed) { *armed = true; return; }
            *armed = false;
            cpu_reset(0);
            set_menu_status(0);
        };
        m_items.push_back(rs);
    }

    MenuItem quit = MenuItem::Link("EXIT GAME", []() { emulator_exit_from_menu(); });
    quit.isAction = true;
    m_items.push_back(quit);
}



void MenuManager::BuildVideoMenu() {
    // FULLSCREEN reflects and drives the LIVE window state via the same
    // borderless toggle ALT+ENTER uses (the old item only flipped a config
    // int that nothing applied). Displayed from ws.borderlessFullscreen so
    // it can never drift from reality, and saved GLOBALLY on menu exit --
    // window mode is a machine preference, never per-game.
    {
        MenuItem fs;
        fs.label = "FULLSCREEN";
        fs.getValueDisplay = []() {
            return std::string(GetWindowSetup().borderlessFullscreen ? "YES" : "NO");
        };
        fs.onAdjust = [](int) {
            GetSystemWindow().ToggleBorderlessFullscreen();
            config.windowed = GetWindowSetup().borderlessFullscreen ? 1 : 0;
        };
        fs.onActivate = []() {};
        fs.hasLeft  = []() { return GetWindowSetup().borderlessFullscreen; };
        fs.hasRight = []() { return !GetWindowSetup().borderlessFullscreen; };
        m_items.push_back(fs);
    }

    // RENDERER: which graphics backend starts NEXT run.
    //
    // Deliberately edits config.renderer_pending, never config.renderer:
    // init_gl() latches the live value on every game load, so flipping it
    // mid-session would try to switch APIs against a window whose context was
    // created for the other one at startup. The value display says so, and
    // SaveConfigIfRequired writes it to aae.ini [main] renderer globally.
    {
        MenuItem rend;
        rend.label = "RENDERER";
        rend.getValueDisplay = []() {
            const bool vk = (config.renderer_pending == RENDERER_VULKAN);
            // Flag a pending change so the user knows a restart is needed.
            const bool changed = (config.renderer_pending != config.renderer);
            return std::string(vk ? "VULKAN" : "OPENGL") +
                   (changed ? " (NEXT RUN)" : "");
        };
        rend.onAdjust = [](int dir) {
            (void)dir;   // two states: either direction toggles
            config.renderer_pending =
                (config.renderer_pending == RENDERER_VULKAN) ? RENDERER_OPENGL
                                                             : RENDERER_VULKAN;
        };
        rend.onActivate = []() {};
        rend.hasLeft  = []() { return config.renderer_pending == RENDERER_VULKAN; };
        rend.hasRight = []() { return config.renderer_pending == RENDERER_OPENGL; };
        m_items.push_back(rend);
    }

    // DVG ENGINE: MAME avgdvg port or the legacy vecsim, for the games whose
    // driver honors config.dvg_engine (asteroid family, Omega Race).
    //
    // Applies on the next launch of this game: drivers latch the engine at
    // init, so like RENDERER this edits dvg_engine_pending, never the live
    // value. Saved per game by SaveConfigIfRequired.
    if (!emulator_is_gui_active() && config.dvg_engine_selectable) {
        MenuItem dvg;
        dvg.label = "DVG ENGINE";
        dvg.getValueDisplay = []() {
            const bool vs = (config.dvg_engine_pending == DVG_ENGINE_VECSIM);
            const bool changed = (config.dvg_engine_pending != config.dvg_engine);
            return std::string(vs ? "VECSIM" : "MAME") +
                   (changed ? " (NEXT RUN)" : "");
        };
        dvg.onAdjust = [](int dir) {
            (void)dir;   // two states: either direction toggles
            config.dvg_engine_pending =
                (config.dvg_engine_pending == DVG_ENGINE_VECSIM) ? DVG_ENGINE_MAME
                                                                 : DVG_ENGINE_VECSIM;
        };
        dvg.onActivate = []() {};
        dvg.hasLeft  = []() { return config.dvg_engine_pending == DVG_ENGINE_VECSIM; };
        dvg.hasRight = []() { return config.dvg_engine_pending == DVG_ENGINE_MAME; };
        m_items.push_back(dvg);
    }

    // DISPLAY SYNC: for the boards whose interrupt is 246.09375 Hz (61.5
    // pictures a second). LOCK TO 60 HZ underclocks the whole machine 2.5% so
    // the picture never skips on a 60 Hz display; BOARD SPEED runs the real
    // clocks. See machine_clock.h. Shown only when the running driver honors
    // it; applies on the next launch of this game (the clocks are fixed at
    // init), so like DVG ENGINE this edits the _pending value.
    if (!emulator_is_gui_active() && config.display_sync_selectable) {
        MenuItem ds;
        ds.label = "DISPLAY SYNC";
        ds.getValueDisplay = []() {
            const bool board = (config.display_sync_pending == DISPLAY_SYNC_BOARD);
            const bool changed = (config.display_sync_pending != config.display_sync);
            return std::string(board ? "BOARD SPEED" : "LOCK TO 60 HZ") +
                   (changed ? " (NEXT RUN)" : "");
        };
        ds.onAdjust = [](int dir) {
            (void)dir;   // two states: either direction toggles
            config.display_sync_pending =
                (config.display_sync_pending == DISPLAY_SYNC_BOARD) ? DISPLAY_SYNC_LOCK60
                                                                    : DISPLAY_SYNC_BOARD;
        };
        ds.onActivate = []() {};
        ds.hasLeft  = []() { return config.display_sync_pending == DISPLAY_SYNC_BOARD; };
        ds.hasRight = []() { return config.display_sync_pending == DISPLAY_SYNC_LOCK60; };
        m_items.push_back(ds);
    }

    // VSYNC: present frames in step with the monitor refresh. Applies at once
    // (Vulkan rebuilds its swapchain, GL sets the swap interval) and is saved
    // globally as [main] force_vsync. With it ON, playback follows the monitor
    // refresh rather than a driver's own fps, so it suits 60 Hz games on a
    // 60 Hz display; leave it OFF for games that must run at another rate.
    {
        MenuItem vs;
        vs.label = "VSYNC";
        vs.getValueDisplay = []() { return std::string(config.forcesync ? "ON" : "OFF"); };
        vs.onAdjust = [](int dir) {
            (void)dir;   // two states: either direction toggles
            config.forcesync = config.forcesync ? 0 : 1;
            emulator_apply_vsync_setting();
        };
        vs.onActivate = []() {};
        vs.hasLeft  = []() { return config.forcesync != 0; };
        vs.hasRight = []() { return config.forcesync == 0; };
        m_items.push_back(vs);
    }

    // Resolution presets. Index 0 is AUTO (screenw/screenh = 0): the startup
    // code sizes the window to the largest aspect-fit on the monitor. The
    // fixed presets are honored literally at next launch - the window is
    // created at exactly that client size, not inflated to fill the screen.
    //
    // Applies on NEXT RUN, same pattern as the RENDERER item: the live window
    // was created at startup, so the value display flags a pending change by
    // comparing against a snapshot of the values the session started with.
    static const int kResW[] = { 0, 1024, 1152, 1280, 1600, 1920 };
    static const int kResH[] = { 0,  768,  864, 1024, 1200, 1080 };
    static constexpr int kResCount = 6;

    // Static so the index survives redraws; snapshot taken once per session.
    static int resIndex = 0;
    static int s_startupW = -1, s_startupH = -1;
    if (s_startupW < 0) { s_startupW = config.screenw; s_startupH = config.screenh; }
    for (int i = 0; i < kResCount; ++i)
        if (config.screenw == kResW[i] && config.screenh == kResH[i]) { resIndex = i; break; }

    MenuItem resItem;
    resItem.label = "RESOLUTION";
    resItem.getValueDisplay = []() {
        const char* names[] = { "AUTO", "1024x768", "1152x864", "1280x1024", "1600x1200", "1920x1080" };
        const bool changed = (config.screenw != s_startupW) || (config.screenh != s_startupH);
        return std::string(names[std::clamp(resIndex, 0, kResCount - 1)]) +
               (changed ? " (NEXT RUN)" : "");
        };
    resItem.onAdjust = [](int dir) {
        resIndex = std::clamp(resIndex + dir, 0, kResCount - 1);
        config.screenw = kResW[resIndex];
        config.screenh = kResH[resIndex];
        };
    resItem.hasLeft = []() { return resIndex > 0; };
    resItem.hasRight = []() { return resIndex < kResCount - 1; };
    resItem.onActivate = []() {};
    m_items.push_back(resItem);

    // ------------------------------------------------------------------
    // The following five settings exist in config and are saved/loaded
    // correctly, but are not yet connected to the rendering pipeline.
    // They show as DISABLED so the user knows they are not active yet.
    // To re-enable any of them once the rendering code is wired up,
    // swap the Disabled() call for the commented-out original below it.
    // ------------------------------------------------------------------
   // m_items.push_back(MenuItem::Disabled("GAMMA"));
    // m_items.push_back(MenuItem::Integer("GAMMA",      &config.gamma,    50, 200));

   // m_items.push_back(MenuItem::Disabled("BRIGHTNESS"));
    // m_items.push_back(MenuItem::Integer("BRIGHTNESS", &config.bright,   50, 200));

   // m_items.push_back(MenuItem::Disabled("CONTRAST"));
    // m_items.push_back(MenuItem::Integer("CONTRAST",   &config.contrast, 50, 200));

    // GAME ASPECT: display aspect override. AUTO (the default) applies
    // nothing -- every game keeps its natural computed aspect (rotated
    // games portrait, yiear narrow, etc.). The fixed ratios are the common
    // tweaks: 4:3 / 5:4 / 16:9 for horizontal games, 3:4 / 9:16 for
    // rotated ones. Applies live via the same WindowUtil_UpdateAspect path
    // run_game uses at launch; persists per-game during gameplay.
    {
        static std::string s_gameAspect;
        if (config.game_aspect && config.game_aspect[0])
            s_gameAspect = config.game_aspect;
        else
            s_gameAspect = "AUTO";

        MenuItem ga = MenuItem::String(
            "GAME ASPECT",
            &s_gameAspect,
            { "AUTO", "4:3", "3:4", "5:4", "16:9", "9:16" },
            [](const std::string& v) {
                config.game_aspect = (char*)v.c_str();
                // Apply immediately, every flip -- in-game AND in the GUI
                // frontend (there AUTO resolves to the frontend's own
                // natural aspect, so cycling back always restores it).
                float f = aspect_from_string(config.game_aspect);
                if (f <= 0.0f)
                    f = Layout_ComputeGameAspect();   // AUTO: natural aspect
                LOG_INFO("GAME ASPECT menu: %s -> %.3f", v.c_str(), f);
                if (f > 0.0f)
                    WindowUtil_UpdateAspect(f);
            }
        );
        // A command-line -aspect (or ini use_aspect) override outranks ANY
        // setting, including this one -- grey the item out so a live adjust
        // cannot clobber the forced aspect mid-game.
        ga.isDisabledFn = []() { return GetWindowSetup().aspectOverrideActive; };
        ga.disabledReason = "-ASPECT FORCED";
        m_items.push_back(ga);
    }

    // HDR10 output: Vulkan renderer only. The mode applies at next launch.
    // Paper white also affects raster games and the menu. Values are nits,
    // shown as whole numbers.
    if (config.renderer == RENDERER_VULKAN) {
        m_items.push_back(MenuItem::Integer("HDR (NEXT LAUNCH)", &config.hdr,
            hdr::kModeOff, hdr::kModeOn, { "OFF", "AUTO", "ON" }));

        // Display-only status row. A plain enabled item (normal colours) with
        // no onAdjust and no arrows, so it ignores input; the text comes from
        // the live renderer state each draw, so it follows a monitor change.
        // "NOT AVAILABLE" is short for the ~19-char column.
        auto hdrStatusText = []() {
            switch (vkchain_hdr_status()) {
            case VKCHAIN_HDR_ACTIVE: {
                // Show the maximum the display reports (it is what BEAM PEAK is
                // capped at, and cheap TVs often report it wrong).
                const float mx = vkchain_hdr_display_max_nits();
                if (mx > 0.0f) {
                    char b[32];
                    snprintf(b, 32, "ACTIVE (MAX %.0f)", mx);
                    return std::string(b);
                }
                return std::string("ACTIVE");
            }
            case VKCHAIN_HDR_OFF_IN_SETTINGS: return std::string("OFF IN SETTINGS");
            default:                          return std::string("NOT AVAILABLE");
            }
        };
        {
            MenuItem st;
            st.label = "HDR STATUS";
            st.getValueDisplay = hdrStatusText;
            st.hasLeft  = []() { return false; };
            st.hasRight = []() { return false; };
            st.onActivate = []() {};
            m_items.push_back(st);
        }

        auto addNitsItem = [this](const char* label, float* value,
                                  float lo, float hi, float step, int decimals = 0,
                                  std::function<std::string()> suffix = nullptr) {
            MenuItem it;
            // Greyed out and not adjustable unless HDR output is running.
            it.isDisabledFn = []() { return vkchain_hdr_status() != VKCHAIN_HDR_ACTIVE; };
            it.disabledReason = "HDR NOT ACTIVE";
            it.label = label;
            it.getValueDisplay = [value, decimals, suffix]() {
                char buf[32];
                snprintf(buf, 32, "%.*f", decimals, *value);
                std::string s(buf);
                if (suffix) s += suffix();
                return s;
                };
            it.onAdjust = [value, lo, hi, step, decimals](int dir) {
                *value += step * (float)dir;
                if (decimals > 0) {   // keep fractional steps from drifting
                    const float s = (decimals == 1) ? 10.0f : 100.0f;
                    *value = std::round(*value * s) / s;
                }
                *value = std::clamp(*value, lo, hi);
                };
            it.hasLeft  = [value, lo]() { return *value > lo; };
            it.hasRight = [value, hi]() { return *value < hi; };
            it.getFraction = [value, lo, hi]() { return (*value - lo) / (hi - lo); };
            it.onActivate = []() {};
            m_items.push_back(it);
            };
        addNitsItem("HDR PAPER WHITE", &config.hdr_paper_white,  80.0f,  500.0f, 10.0f);
        // When the display's maximum is below the setting, show the value in
        // use: "1000 (MAX 418)". The stored setting is never changed.
        float* beamPeak = &config.hdr_beam_peak;
        addNitsItem("HDR BEAM PEAK",   beamPeak,   hdr::kBeamPeakMin, hdr::kBeamPeakMax, 50.0f, 0,
            [beamPeak]() {
                const float mx = vkchain_hdr_display_max_nits();
                if (mx > 0.0f && *beamPeak > mx) {
                    char b[32];
                    snprintf(b, 32, " (MAX %.0f)", mx);
                    return std::string(b);
                }
                return std::string();
            });
        addNitsItem("HDR SHOT BOOST",  &config.hdr_shot_boost,  1.0f,   4.0f,    0.1f, 1);
        // Higher = dimmer beams stay at their SDR level and only beams near
        // maximum intensity reach the beam peak.
        addNitsItem("HDR BEAM CURVE",  &config.hdr_beam_curve,  hdr::kCurveMin, hdr::kCurveMax, 0.5f, 1);

        // Two-step reset of all HDR settings. Never greyed out, so a bad
        // setting can always be undone. state: 0 idle, 1 armed, 2 done.
        // The row is shown idle whenever the cursor is elsewhere, so moving
        // off the row disarms it; left/right also disarm. A menu rebuild
        // creates fresh state. Saving happens when the menu is left (the
        // Video branch of SaveConfigIfRequired writes these values).
        {
            auto state = std::make_shared<int>(0);
            const int rowIndex = (int)m_items.size();
            MenuItem rs;
            rs.label = "HDR RESET TO DEFAULTS";
            rs.getValueDisplay = [this, state, rowIndex]() {
                if (m_selectedIndex != rowIndex) *state = 0;
                if (*state == 1) return std::string("PRESS AGAIN");
                if (*state == 2) return std::string("DONE");
                return std::string();
            };
            rs.hasLeft  = []() { return false; };
            rs.hasRight = []() { return false; };
            rs.onAdjust = [state](int) { *state = 0; };
            rs.onActivate = [this, state]() {
                if (*state != 1) { *state = 1; RecalculateLayout(); return; }
                config.hdr             = hdr::kDefaultMode;
                config.hdr_paper_white = hdr::kDefaultPaperWhite;
                config.hdr_beam_peak   = hdr::kDefaultBeamPeak;
                config.hdr_beam_curve  = hdr::kDefaultBeamCurve;
                config.hdr_shot_boost  = hdr::kDefaultShotBoost;
                set_points_lines();
                setup_video_config();
                *state = 2;
                RecalculateLayout();
            };
            m_items.push_back(rs);
        }
    }

    // ------------------------------------------------------------------
    // Artwork items -- conditionally disabled based on availability flags.
    //
    // BoolWithAvailability checks the flag at build time (this function is
    // called fresh every time the Video submenu is entered). If the flag is
    // 0 the item is marked disabled: grayed out, no arrows, ignores input.
    // Your texture loading code must set these flags after loading art.
    //
    // artcrop depends on bezel, so it inherits g_bezelAvailable.
    // ------------------------------------------------------------------
    m_items.push_back(MenuItem::BoolWithAvailability(
        // The backdrop layer only (aae.ini "artwork"); OVERLAY and BEZEL ART
        // below are the other two. It was labelled ARTWORK, which read as
        // "this game has no artwork" for a game with a bezel and overlay but
        // no backdrop (Star Castle).
        "BACKDROP", &config.artwork, &g_artworkAvailable, "NOT LOADED"));
    m_items.push_back(MenuItem::BoolWithAvailability(
        "OVERLAY", &config.overlay, &g_overlayAvailable, "NOT LOADED"));
    m_items.push_back(MenuItem::BoolWithAvailability(
        "BEZEL ART", &config.bezel, &g_bezelAvailable, "NOT LOADED"));

    // Crop-bezel requires bezel to be present. Even if g_artcropAvailable
    // were set separately, we guard on g_bezelAvailable as the primary gate.
    {
        const int* cropFlag = g_bezelAvailable ? &g_artcropAvailable : &g_bezelAvailable;
        m_items.push_back(MenuItem::BoolWithAvailability(
            "CROP BEZEL", &config.artcrop, cropFlag, "NEEDS BEZEL"));
    }

    // (The raster/scanlines overlay selector moved into COLOR MONITOR SETUP
    // as part of the combined SCREEN EFFECT control.)

    m_items.push_back(MenuItem::Integer("PRIORITY", &config.priority, 0, 4,
        { "LOW", "NORMAL", "ABOVE NORMAL", "HIGH", "REALTIME" }));

    m_items.push_back(MenuItem::Bool("KB LEDS", &config.kbleds));

    // Which game-list screen the frontend shows. Read every frame by the
    // frontend, so it changes behind the menu as the row is changed.
    m_items.push_back(MenuItem::Integer("FRONTEND STYLE", &config.gui_style,
        0, fe::STYLE_COUNT - 1, { fe::style_name(0), fe::style_name(1), fe::style_name(2) }));

    // Which games the frontend lists. Two separate choices, so every
    // combination is available: the monitor type, and whether clone sets are
    // listed beside their parents. The frontend rebuilds its list as soon as
    // either changes (fe::tick).
    m_items.push_back(MenuItem::Integer("FRONTEND FILTER", &config.gui_filter,
        0, fe::SET_COUNT - 1, { fe::set_name(0), fe::set_name(1), fe::set_name(2) }));
    m_items.push_back(MenuItem::Bool("HIDE CLONES", &config.gui_hide_clones));
}

// ----------------------------------------------------------------------
// Vector Monitor submenu -- beam renderer settings for vector games.
// Moved out of the main Video menu when the Mono Monitor submenu was
// added; the two monitor-setup entries sit side by side there now.
// All values live-adjust while a vector game runs.
// ----------------------------------------------------------------------
void MenuManager::BuildVectorMonitorMenu() {
    m_items.push_back(MenuItem::Integer("PHOSPHOR TRAIL", &config.vectrail, 0, 3,
        { "NONE", "LITTLE", "MORE", "MAX" }));
    m_items.push_back(MenuItem::Integer("VECTOR GLOW", &config.vecglow, 0, 25));

    // Glow blur algorithm + dual-filter pyramid tuning. All read per frame
    // by both renderers, so every adjustment here applies live. The four
    // GLOW2 items only matter when GLOW FILTER is PYRAMID; they stay
    // visible either way so the menu layout is stable.
    m_items.push_back(MenuItem::Integer("GLOW FILTER", &config.glow_filter, 0, 1,
        { "CLASSIC", "PYRAMID" }));

    // Small helper for the float knobs: value +/- step within [lo, hi],
    // displayed with two decimals. Same hand-rolled pattern as BEAM WIDTH.
    auto addFloatItem = [this](const char* label, float* value,
                               float lo, float hi, float step) {
        MenuItem it;
        it.label = label;
        it.getValueDisplay = [value]() {
            char buf[32];
            snprintf(buf, 32, "%.2f", *value);
            return std::string(buf);
            };
        it.onAdjust = [value, lo, hi, step](int dir) {
            *value += step * (float)dir;
            *value = std::clamp(*value, lo, hi);
            };
        it.hasLeft  = [value, lo]() { return *value > lo; };
        it.hasRight = [value, hi]() { return *value < hi; };
        it.getFraction = [value, lo, hi]() { return (*value - lo) / (hi - lo); };
        it.onActivate = []() {};
        m_items.push_back(it);
        };

    addFloatItem("GLOW2 GAIN",   &config.glow2_gain,   0.0f, 30.0f, 0.5f);
    addFloatItem("GLOW2 SPREAD", &config.glow2_spread, 0.2f,  3.0f, 0.05f);
    addFloatItem("GLOW2 TAIL",   &config.glow2_tail,   0.0f,  2.0f, 0.05f);
    addFloatItem("GLOW2 CORE",   &config.glow2_core,   0.0f,  2.0f, 0.05f);

    {
        MenuItem lwItem;
        lwItem.label = "BEAM WIDTH";
        lwItem.getValueDisplay = []() {
            char buf[32];
            snprintf(buf, 32, "%2.1f", config.m_line * 0.1f);
            return std::string(buf);
            };
        lwItem.onAdjust = [](int dir) {
            config.m_line += dir;
            if (config.m_line < 10) config.m_line = 10;
            if (config.m_line > 70) config.m_line = 70;
            config.linewidth = config.m_line * 0.1f;
            };
        lwItem.hasLeft = []() { return config.m_line > 10; };
        lwItem.hasRight = []() { return config.m_line < 70; };
        lwItem.getFraction = []() { return (config.m_line - 10) / 60.0f; };
        lwItem.onActivate = []() {};
        m_items.push_back(lwItem);
    }
    {
        MenuItem csItem;
        csItem.label = "BEAM CORNERSIZE";
        csItem.getValueDisplay = []() {
            char buf[32];
            snprintf(buf, 32, "%2.2f", config.corner_strength);
            return std::string(buf);
            };
        csItem.onAdjust = [](int dir) {
            config.corner_strength += dir * 0.05f;
            if (config.corner_strength < 0.3f) config.corner_strength = 0.3f;
            if (config.corner_strength > 2.5f) config.corner_strength = 2.5f;
            };
        csItem.hasLeft = []() { return config.corner_strength > 0.3f; };
        csItem.hasRight = []() { return config.corner_strength < 2.5f; };
        csItem.getFraction = []() { return (config.corner_strength - 0.3f) / 2.2f; };
        csItem.onActivate = []() {};
        m_items.push_back(csItem);
    }
    {
        MenuItem smItem;
        smItem.label = "BEAM SMOOTHING";
        smItem.getValueDisplay = []() {
            char buf[32];
            snprintf(buf, 32, "%2.1f", config.line_smoothing);
            return std::string(buf);
            };
        smItem.onAdjust = [](int dir) {
            config.line_smoothing += dir * 0.1f;
            if (config.line_smoothing < 0.4f) config.line_smoothing = 0.4f;
            if (config.line_smoothing > 2.0f) config.line_smoothing = 2.0f;
            };
        smItem.hasLeft = []() { return config.line_smoothing > 0.4f; };
        smItem.hasRight = []() { return config.line_smoothing < 2.0f; };
        smItem.getFraction = []() { return (config.line_smoothing - 0.4f) / 1.6f; };
        smItem.onActivate = []() {};
        m_items.push_back(smItem);
    }

    m_items.push_back(MenuItem::Integer("VECTOR SHOTS", &config.shots_textured, 0, 1,
        { "PROCEDURAL", "TEXTURED" }));

    m_items.push_back(MenuItem::Integer("MONITOR GAIN", &config.gain, -127, 127));
}

// ----------------------------------------------------------------------
// Mono Monitor submenu -- knobs for the mono CRT shader applied to B/W
// raster games. All values live-adjust: the render pass reads config
// every frame, so changes are visible immediately while the menu is up.
// Ranges match the shader's designed limits (see config.cpp clamps).
// ----------------------------------------------------------------------
void MenuManager::BuildMonoMonitorMenu() {
    m_items.push_back(MenuItem::Bool("MONO EFFECT", &config.mono_enable));

    m_items.push_back(MenuItem::Integer("MONITOR COLOR", &config.mono_tint, 0, 2,
        { "P4 WHITE", "P1 GREEN", "P3 AMBER" }));

    m_items.push_back(MenuItem::Float("BEAM BLUR HORIZ", &config.mono_blur_h,
        0.05f, 0.0f, 2.5f, "%.2f"));
    m_items.push_back(MenuItem::Float("BEAM BLUR VERT", &config.mono_blur_v,
        0.05f, 0.0f, 1.0f, "%.2f"));
    m_items.push_back(MenuItem::Float("HALATION", &config.mono_halation,
        0.02f, 0.0f, 1.0f, "%.2f"));
    m_items.push_back(MenuItem::Float("HALATION RADIUS", &config.mono_halation_radius,
        0.5f, 1.0f, 16.0f, "%.1f"));
    m_items.push_back(MenuItem::Float("SCANLINE RIPPLE", &config.mono_scanline,
        0.02f, 0.0f, 1.0f, "%.2f"));
    m_items.push_back(MenuItem::Float("BEAM CONTRAST", &config.mono_contrast,
        0.05f, 1.0f, 3.0f, "%.2f"));
    m_items.push_back(MenuItem::Float("BLACK LEVEL LIFT", &config.mono_brightness,
        0.01f, 0.0f, 0.25f, "%.2f"));
}

void MenuManager::BuildColorMonitorMenu() {
    // SCREEN EFFECT: single selector for the color raster look. It drives
    // the two underlying config fields so the render path and all existing
    // inis keep working unchanged:
    //   OFF    -> color_enable=0, raster_effect="NONE"  (raw pixels)
    //   SHADER -> color_enable=1, raster_effect="NONE"  (color CRT shader)
    //   6100 SOFT PHOSPHOR -> color_enable=2, raster_effect="NONE"
    //   *.png  -> color_enable=0, raster_effect=<file>  (texture overlay)
    {
        static std::string s_screenEffect;
        if (config.raster_effect && config.raster_effect[0] &&
            aae_stricmp(config.raster_effect, "NONE") != 0)
            s_screenEffect = config.raster_effect;
        else
            s_screenEffect = config.color_enable == 2 ? "6100 SOFT PHOSPHOR" :
                (config.color_enable ? "SHADER" : "OFF");

        std::vector<std::string> fxOptions = {
            "OFF", "SHADER", "6100 SOFT PHOSPHOR", "aperture4x6.png", "scanlines.png", "scanrez2.png", "scanrez2r.png"
        };
        // Include any custom filename that came from the ini but is not listed.
        bool alreadyListed = false;
        for (const auto& opt : fxOptions) {
            if (opt == s_screenEffect) { alreadyListed = true; break; }
        }
        if (!alreadyListed)
            fxOptions.push_back(s_screenEffect);

        m_items.push_back(MenuItem::String(
            "SCREEN EFFECT",
            &s_screenEffect,
            fxOptions,
            [](const std::string& v) {
                if (v == "OFF") {
                    config.color_enable = 0;
                    config.raster_effect = (char*)"NONE";
                }
                else if (v == "SHADER") {
                    config.color_enable = 1;
                    config.raster_effect = (char*)"NONE";
                }
                else if (v == "6100 SOFT PHOSPHOR") {
                    config.color_enable = 2;
                    config.raster_effect = (char*)"NONE";
                }
                else {
                    // v aliases the static s_screenEffect above, so the
                    // pointer stays valid (same trick the old Video-menu
                    // RASTER EFFECT item used).
                    config.color_enable = 0;
                    config.raster_effect = (char*)v.c_str();
                }
                // Live texture load/unload so the change shows immediately.
                init_raster_overlay();
            }
        ));
    }

    const size_t firstShaderKnob = m_items.size();

    m_items.push_back(MenuItem::Integer("SHADOW MASK TYPE", &config.color_mask_type, 0, 2,
        { "APERTURE GRILLE", "SLOT MASK", "DOT TRIAD" }));
    m_items.push_back(MenuItem::Float("MASK STRENGTH", &config.color_mask_strength,
        0.02f, 0.0f, 1.0f, "%.2f"));
    m_items.push_back(MenuItem::Float("MASK SIZE", &config.color_mask_scale,
        0.5f, 1.0f, 6.0f, "%.1f"));

    m_items.push_back(MenuItem::Float("SCANLINE STRENGTH", &config.color_scanline,
        0.02f, 0.0f, 1.0f, "%.2f"));

    m_items.push_back(MenuItem::Float("BEAM BLUR HORIZ", &config.color_blur_h,
        0.05f, 0.0f, 2.5f, "%.2f"));
    m_items.push_back(MenuItem::Float("BEAM BLUR VERT", &config.color_blur_v,
        0.05f, 0.0f, 1.0f, "%.2f"));
    m_items.push_back(MenuItem::Float("CONVERGENCE ERROR", &config.color_converge,
        0.05f, 0.0f, 2.0f, "%.2f"));

    m_items.push_back(MenuItem::Float("HALATION", &config.color_halation,
        0.02f, 0.0f, 1.0f, "%.2f"));
    m_items.push_back(MenuItem::Float("HALATION RADIUS", &config.color_halation_radius,
        0.5f, 1.0f, 16.0f, "%.1f"));

    m_items.push_back(MenuItem::Float("BEAM CONTRAST", &config.color_contrast,
        0.05f, 1.0f, 3.0f, "%.2f"));
    m_items.push_back(MenuItem::Float("BLACK LEVEL LIFT", &config.color_brightness,
        0.01f, 0.0f, 0.25f, "%.2f"));
    m_items.push_back(MenuItem::Float("SATURATION", &config.color_saturation,
        0.05f, 0.0f, 2.0f, "%.2f"));

    // Everything below SCREEN EFFECT tunes the shader; grey it all out
    // (live) whenever the shader is not the selected effect.
    for (size_t i = firstShaderKnob; i < m_items.size(); ++i) {
        // Soft phosphor only uses strength and size. Preserve legacy knob
        // values for switching back, but do not suggest they affect this mode.
        const bool softKnob = i == firstShaderKnob + 1 || i == firstShaderKnob + 2;
        m_items[i].isDisabledFn = [softKnob]() {
            return config.color_enable == 0 || (config.color_enable == 2 && !softKnob);
        };
        m_items[i].disabledReason = "NOT USED BY THIS EFFECT";
    }
}
void MenuManager::BuildSoundMenu() {
    auto clamp_int = [](int v, int lo, int hi) -> int {
        if (v < lo) return lo;
        if (v > hi) return hi;
        return v;
    };

    // Convert a 0..255 byte volume to a 0..100 percentage for display.
    auto vol255_to_percent = [&](int vol255) -> int {
        vol255 = clamp_int(vol255, 0, 255);
        int pct = (int)std::lround((double)vol255 * 100.0 / 255.0);
        return clamp_int(pct, 0, 100);
    };

    // Convert a 0..100 percentage back to a 0..255 byte volume.
    auto percent_to_vol255 = [&](int pct) -> int {
        pct = clamp_int(pct, 0, 100);
        int vol255 = (int)std::lround((double)pct * 255.0 / 100.0);
        return clamp_int(vol255, 0, 255);
    };

    // Helper that builds a volume item displaying as percentage with
    // smart stepping (1% steps below 10%, 5% steps otherwise).
    auto addVolItemPercent = [this, &clamp_int, &vol255_to_percent, &percent_to_vol255]
        (const std::string& title, int* val255)
    {
        MenuItem item;
        item.label = title;

        item.getValueDisplay = [val255, &vol255_to_percent]() {
            int pct = vol255_to_percent(*val255);
            return std::to_string(pct) + "%";
        };

        item.onAdjust = [val255, &clamp_int, &vol255_to_percent, &percent_to_vol255](int dir) {
            int pct  = vol255_to_percent(*val255);
            int step = (pct < 10) ? 1 : 5;
            pct += dir * step;
            pct = clamp_int(pct, 0, 100);
            *val255 = percent_to_vol255(pct);
        };

        item.hasLeft = [val255, &vol255_to_percent]() {
            return vol255_to_percent(*val255) > 0;
        };
        item.hasRight = [val255, &vol255_to_percent]() {
            return vol255_to_percent(*val255) < 100;
        };
        item.getFraction = [val255]() { return std::clamp(*val255, 0, 255) / 255.0f; };

        item.onActivate = []() {};
        m_items.push_back(item);
    };

    // Clamp before building so the display starts in a sane state.
    config.mainvol   = clamp_int(config.mainvol,   0, 255);
    config.samplevol = clamp_int(config.samplevol, 0, 255);
    config.pokeyvol  = clamp_int(config.pokeyvol,  0, 255);
    config.noisevol  = clamp_int(config.noisevol,  0, 255);

    // MAIN is the backend master. SAMPLE and CHIP are mixer group volumes
    // (mixer_groups.h): SAMPLE scales recorded game sounds, CHIP scales every
    // emulated sound chip stream (POKEY, AY8910, SN76477, Namco, DAC, TMS5220).
    // ROM-decoded speech played through sample_start (OKI, Bosco) is SAMPLE.
    addVolItemPercent("MAIN VOLUME",    &config.mainvol);
    addVolItemPercent("SAMPLE VOLUME",  &config.samplevol);
    addVolItemPercent("CHIP VOLUME",    &config.pokeyvol);
    addVolItemPercent("AMBIENT VOLUME", &config.noisevol);

    m_items.push_back(MenuItem::Bool("HV CHATTER", &config.hvnoise));
    m_items.push_back(MenuItem::Bool("PS HISS",    &config.pshiss));
    m_items.push_back(MenuItem::Bool("PS NOISE",   &config.psnoise));

    // Cabinet-tone output filter (global, aae.ini). LIVE: pushed to the mixer
    // on every adjust so the change is heard immediately.
    config.audio_filter = clamp_int(config.audio_filter, 0, 2);
    {
        MenuItem filt = MenuItem::Integer("AUDIO FILTER", &config.audio_filter, 0, 2,
            { "OFF", "LIGHT", "WARM" });
        auto baseAdjust = filt.onAdjust;
        filt.onAdjust = [baseAdjust](int dir) {
            baseAdjust(dir);
            mixer_set_output_filter(config.audio_filter);
        };
        m_items.push_back(filt);
    }

    // Output device mode (global, aae.ini). Applies when the next game starts:
    // the backend decides its mode once at Init.
    config.audio_output = clamp_int(config.audio_output, 0, 3);
    m_items.push_back(MenuItem::Integer("OUTPUT MODE", &config.audio_output, 0, 3,
        { "AUTO", "SOUNDBAR", "5.1 SURROUND", "STEREO" }));

    MenuItem active;
    active.label = "ACTIVE";
    active.getValueDisplay = []() { return std::string(); };
    active.isDisabled = true;
    active.disabledReasonFn = []() {
        std::string d = mixer_get_output_mode_description();
        if (d.empty()) d = "NONE";
        if (config.audio_output != mixer_get_audio_output())
            d += " - NEW MODE AT NEXT GAME";
        return d;
    };
    m_items.push_back(active);
}

void MenuManager::BuildDipSwitchMenu() {
    if (Machine->input_ports == nullptr) {
        MenuItem none = MenuItem::Link("NO INPUT PORTS", []() {});
        none.isAction = true;   // a note, not a page: no ">>"
        m_items.push_back(none);
        return;
    }

    InputPort* in = Machine->input_ports;
    while (in->type != IPT_END) {
        if ((in->type & ~IPF_MASK) == IPT_DIPSWITCH_NAME &&
            input_port_name(in) != nullptr &&
            !(in->type & IPF_UNUSED) &&
            !(!options.cheat && (in->type & IPF_CHEAT)))
        {
            MenuItem item;
            item.label = input_port_name(in);
            UINT16 mask = in->mask;

            // Collect all valid settings for this dipswitch.
            auto getSettings = [in, mask]() {
                std::vector<InputPort*> settings;
                InputPort* p = in + 1;
                while ((p->type & ~IPF_MASK) == IPT_DIPSWITCH_SETTING) {
                    if (!(!options.cheat && (p->type & IPF_CHEAT)))
                        settings.push_back(p);
                    p++;
                }
                return settings;
            };

            item.getValueDisplay = [in, mask]() {
                UINT16 currentVal = in->default_value & mask;
                InputPort* setting = in + 1;
                while ((setting->type & ~IPF_MASK) == IPT_DIPSWITCH_SETTING) {
                    if ((setting->default_value & mask) == currentVal) {
                        if (input_port_name(setting))
                            return std::string(input_port_name(setting));
                        else if (setting->name)
                            return std::string(setting->name);
                    }
                    setting++;
                }
                return std::string("INVALID");
            };

            item.onAdjust = [in, mask, getSettings](int dir) {
                auto settings = getSettings();
                if (settings.empty()) return;

                UINT16 currentVal = in->default_value & mask;
                int curIdx = 0;
                for (size_t i = 0; i < settings.size(); ++i) {
                    if ((settings[i]->default_value & mask) == currentVal) {
                        curIdx = (int)i;
                        break;
                    }
                }

                curIdx += dir;
                if (curIdx >= (int)settings.size()) curIdx = (int)settings.size() - 1;
                if (curIdx < 0) curIdx = 0;

                in->default_value = (in->default_value & ~mask) |
                                    (settings[curIdx]->default_value & mask);
            };

            item.hasLeft = [in, mask, getSettings]() {
                auto settings = getSettings();
                if (settings.empty()) return false;
                UINT16 currentVal = in->default_value & mask;
                return (settings[0]->default_value & mask) != currentVal;
            };

            item.hasRight = [in, mask, getSettings]() {
                auto settings = getSettings();
                if (settings.empty()) return false;
                UINT16 currentVal = in->default_value & mask;
                return (settings.back()->default_value & mask) != currentVal;
            };

            item.onActivate = []() {};
            // The first button steps to the next setting, wrapping.
            item.cycles = true;
            m_items.push_back(item);
        }
        in++;
    }

    if (m_items.empty()) {
        MenuItem none = MenuItem::Link("NO DIPSWITCHES FOUND", []() {});
        none.isAction = true;   // a note, not a page: no ">>"
        m_items.push_back(none);
    }
}

// ----------------------------------------------------------------------
// PLAYERS: per-player physical device assignment (controller, spinner / mouse, keyboard; multi-mouse /
// multi-keyboard). Machine-level settings, saved globally to aae.ini
// [input] on leaving the page.
// ----------------------------------------------------------------------
void MenuManager::BuildInputDevicesMenu() {
    // Rows are built per kind below and listed per player at the end: [player][0 controller, 1 spinner /
    // mouse, 2 keyboard], then the cabinet controls.
    MenuItem playerRows[4][3];
    MenuItem cabinetRow;

    // ------------------------------------------------------------------
    // Per-player mouse device assignment (multi-mouse).
    // Cycle: NONE (-2) / AUTO = all mice merged (-1) / MOUSE 1..N.
    // Specific devices are remembered by PATH (stable identity), so the
    // assignment survives reboots and enumeration-order changes; the index
    // shown is just where the device happens to sit this session.
    // Saved to aae.ini [input] mouse_player1..4(+_path) on leaving.
    // ------------------------------------------------------------------

    // effective selection: -2 none, -1 system, 0.. current index of the
    // path-assigned device; -3 = path assigned but device not attached
    // ------------------------------------------------------------------
    // Cabinet controls: Start 1 as a shift key, for control panels with no
    // spare buttons (see cab_shift.h):
    //     Start 1 + stick right   open / close this menu
    //     Start 1 + stick down    pause
    //     Start 1 + Start 2       back, cascading to exit
    // AUTO turns it on for a Player 1 device that is not gamepad-class.
    // SOFTWARE SHIFT forces it on (for encoders that present themselves as
    // Xbox pads) and switches the gamepad chords off on the players' devices.
    // The A-PAC preset is not built yet: an ini that asks for it shows as
    // such, behaves as OFF, and moving the row leaves it for OFF.
    // Saved globally to aae.ini [input] cabinet_controls on leaving.
    // ------------------------------------------------------------------
    {
        // Display order of the three selectable values.
        static const int kOrder[3] = { CAB_CONTROLS_AUTO, CAB_CONTROLS_SOFTWARE, CAB_CONTROLS_OFF };
        auto orderIndex = []() -> int {
            for (int i = 0; i < 3; ++i)
                if (kOrder[i] == config.cabinet_controls) return i;
            return 2;   // APAC (or anything unknown) sits at the OFF end
        };

        MenuItem cc;
        cc.label = "CABINET CONTROLS";
        cc.getValueDisplay = []() -> std::string {
            switch (config.cabinet_controls) {
            case CAB_CONTROLS_AUTO:     return "AUTO";
            case CAB_CONTROLS_SOFTWARE: return "SOFTWARE SHIFT";
            case CAB_CONTROLS_APAC:     return "A-PAC (NOT YET)";
            default:                    return "OFF";
            }
        };
        cc.onAdjust = [orderIndex](int dir) {
            if (config.cabinet_controls == CAB_CONTROLS_APAC) {
                config.cabinet_controls = CAB_CONTROLS_OFF;
                return;
            }
            config.cabinet_controls = kOrder[std::clamp(orderIndex() + dir, 0, 2)];
        };
        cc.hasLeft  = [orderIndex]() {
            return config.cabinet_controls == CAB_CONTROLS_APAC || orderIndex() > 0;
        };
        cc.hasRight = [orderIndex]() {
            return config.cabinet_controls == CAB_CONTROLS_APAC || orderIndex() < 2;
        };
        cc.onActivate = []() {};
        cc.cycles = true;
        cabinetRow = cc;
    }

    auto effective_mouse = [](int p) -> int {
        if (config.mouse_player_path[p][0]) {
            int dev = RawInput_FindMouseByPath(config.mouse_player_path[p]);
            return (dev >= 0) ? dev : -3;
        }
        int v = config.mouse_player[p];
        return (v < -2) ? -2 : v;
    };
    auto assign_mouse = [](int p, int v) {
        config.mouse_player[p] = v;
        if (v >= 0)
            aae_strncpy(config.mouse_player_path[p], sizeof(config.mouse_player_path[p]),
                      RawInput_GetMousePath(v));
        else
            config.mouse_player_path[p][0] = 0;
        input_settings_mouse_refresh();   // the player's cached sensitivity follows the assignment
    };

    for (int p = 0; p < 4; p++) {
        MenuItem mi;
        mi.label = "P" + std::to_string(p + 1) + " SPINNER/MOUSE";
        mi.getValueDisplay = [p, effective_mouse]() -> std::string {
            int v = effective_mouse(p);
            if (v == -3) return "ASSIGNED DEVICE NOT ATTACHED";
            if (v == -2) return "NONE";
            if (v == -1) return "AUTO (ALL MICE)";
            std::string s = "MOUSE " + std::to_string(v + 1) + ": " + RawInput_GetMouseName(v);
            // '*' = this device has actually sent input (wiggle a mouse
            // to identify it; phantom keyboard collections never move)
            if (RawInput_MouseSeenInput(v)) s += " *";
            return s;
        };
        mi.onAdjust = [p, effective_mouse, assign_mouse](int dir) {
            int v = effective_mouse(p);
            if (v == -3) v = -2;            // adjusting a missing device clears it
            v += dir;
            int hi = RawInput_GetMouseCount() - 1;
            if (v < -2) v = -2;
            if (v > hi) v = hi;
            assign_mouse(p, v);
        };
        mi.hasLeft  = [p, effective_mouse]() { return effective_mouse(p) != -2; };
        mi.hasRight = [p, effective_mouse]() {
            int v = effective_mouse(p);
            return v == -3 || v < RawInput_GetMouseCount() - 1;
        };
        mi.onActivate = []() {};
        playerRows[p][1] = mi;
    }

    // ------------------------------------------------------------------
    // Per-player keyboard device assignment (multi-keyboard), same scheme.
    // Default is AUTO (all keyboards) for everyone (several players sharing one keyboard,
    // the classic model). Assign specific devices for multi-encoder setups
    // (e.g. two Ultimarc I-PACs); coin/start follow player 1's keyboard,
    // UI/menu keys always work from any keyboard.
    // ------------------------------------------------------------------
    auto effective_kbd = [](int p) -> int {
        if (config.kbd_player_path[p][0]) {
            int dev = RawInput_FindKeyboardByPath(config.kbd_player_path[p]);
            return (dev >= 0) ? dev : -3;
        }
        int v = config.kbd_player[p];
        return (v < -2) ? -2 : v;
    };
    auto assign_kbd = [](int p, int v) {
        config.kbd_player[p] = v;
        if (v >= 0)
            aae_strncpy(config.kbd_player_path[p], sizeof(config.kbd_player_path[p]),
                      RawInput_GetKeyboardPath(v));
        else
            config.kbd_player_path[p][0] = 0;
    };

    for (int p = 0; p < 4; p++) {
        MenuItem mi;
        mi.label = "P" + std::to_string(p + 1) + " KEYBOARD";
        mi.getValueDisplay = [p, effective_kbd]() -> std::string {
            int v = effective_kbd(p);
            // routing falls back to ALL KEYBOARDS while the device is away
            if (v == -3) return "NOT ATTACHED (USING ALL KBDS)";
            if (v == -2) return "NONE";
            if (v == -1) return "AUTO (ALL KEYBOARDS)";
            std::string s = "KBD " + std::to_string(v + 1) + ": " + RawInput_GetKeyboardName(v);
            // '*' = this keyboard has actually sent a key (press one to identify)
            if (RawInput_KeyboardSeenInput(v)) s += " *";
            return s;
        };
        mi.onAdjust = [p, effective_kbd, assign_kbd](int dir) {
            int v = effective_kbd(p);
            if (v == -3) v = -2;            // adjusting a missing device clears it
            v += dir;
            int hi = RawInput_GetKeyboardCount() - 1;
            if (v < -2) v = -2;
            if (v > hi) v = hi;
            assign_kbd(p, v);
        };
        mi.hasLeft  = [p, effective_kbd]() { return effective_kbd(p) != -2; };
        mi.hasRight = [p, effective_kbd]() {
            int v = effective_kbd(p);
            return v == -3 || v < RawInput_GetKeyboardCount() - 1;
        };
        mi.onActivate = []() {};
        playerRows[p][2] = mi;
    }

    // ------------------------------------------------------------------
    // Per-player joystick assignment. AUTO = stick N drives player N (the
    // legacy default). Specific devices are remembered by stable id --
    // DirectInput instance GUID for generic sticks (survives reboots and
    // enumeration-order changes; twin Ultimarc sticks stay pinned), XInput
    // slot for pads.
    // ------------------------------------------------------------------
    auto effective_joy = [](int p) -> int {
        if (config.joy_player_id[p][0]) {
            int j = joystick_find_by_id(config.joy_player_id[p]);
            return (j >= 0) ? j : -3;   // -3 = assigned but not attached
        }
        int v = config.joy_player[p];
        return (v < -2) ? -2 : v;
    };
    auto assign_joy = [](int p, int v) {
        config.joy_player[p] = v;
        if (v >= 0)
            aae_strncpy(config.joy_player_id[p], sizeof(config.joy_player_id[p]),
                      joystick_get_id(v));
        else
            config.joy_player_id[p][0] = 0;
    };

    for (int p = 0; p < 4; p++) {
        MenuItem mi;
        mi.label = "P" + std::to_string(p + 1) + " CONTROLLER";
        mi.getValueDisplay = [p, effective_joy]() -> std::string {
            int v = effective_joy(p);
            const int count = joystick_device_count();
            const int idx = (v >= 0) ? v : ((v == -1 && p < count) ? p : -1);
            const char* name = nullptr;
            bool connected = false;
            if (idx >= 0) {
                name = joystick_get_display_name(idx);
                connected = joystick_is_connected(idx) != 0;
            }
            return joy_row_text(v, p, count, name, connected);
        };
        mi.onAdjust = [p, effective_joy, assign_joy](int dir) {
            int v = effective_joy(p);
            if (v == -3) v = -2;            // adjusting a missing device clears it
            v += dir;
            int hi = joystick_device_count() - 1;
            if (v < -2) v = -2;
            if (v > hi) v = hi;
            assign_joy(p, v);
        };
        mi.hasLeft  = [p, effective_joy]() { return effective_joy(p) != -2; };
        mi.hasRight = [p, effective_joy]() {
            int v = effective_joy(p);
            return v == -3 || v < joystick_device_count() - 1;
        };
        mi.onActivate = []() {};
        playerRows[p][0] = mi;
    }

    // The page lists each player's three rows together, a blank row between players, and the
    // cabinet controls last. (TagItems gives every row without a save group the global tag; the
    // blank rows carry the page's group already so they stay unmarked.)
    for (int p = 0; p < 4; p++) {
        for (int k = 0; k < 3; k++) m_items.push_back(playerRows[p][k]);
        MenuItem gap;
        gap.readOnly = true;
        gap.saveGroup = MenuID::InputDevices;
        gap.getValueDisplay = []() { return std::string(); };
        m_items.push_back(gap);
    }
    m_items.push_back(cabinetRow);
}

// "JOY 1: LEFT STICK X" style name of an analog source, shortened to fit the
// value column: "J1: L STICK X", "J2: Z", "J1: L TRIGGER". Descriptor names,
// upper-cased; device number = joy index + 1 as DEVICES shows it.
static std::string AnalogSrcText(const AnalogSource& s) {
    if (s.kind == AnalogSrcKind::None || s.joy_index < 0 ||
        s.joy_index >= num_joysticks || s.joy_index >= MAX_JOYSTICKS)
        return "NONE";
    const JOYSTICK_INFO& d = joy[s.joy_index];
    std::string name;
    if (s.kind == AnalogSrcKind::Trigger) {
        name = (s.trigger == 0) ? "LEFT TRIGGER" : "RIGHT TRIGGER";
    }
    else {
        if (s.stick < 0 || s.stick >= d.num_sticks || s.stick >= MAX_JOYSTICK_STICKS)
            return "NONE";
        const JOYSTICK_STICK_INFO& st = d.stick[s.stick];
        if (st.name && st.name[0]) name = st.name;
        const char* an = (s.axis >= 0 && s.axis < MAX_JOYSTICK_AXIS) ? st.axis[s.axis].name : nullptr;
        if (an && an[0]) {
            if (!name.empty()) name += " ";
            name += an;
        }
        if (name.empty()) name = "AXIS";
    }
    for (char& c : name) c = (char)std::toupper((unsigned char)c);
    if (name.compare(0, 5, "LEFT ") == 0)       name = "L " + name.substr(5);
    else if (name.compare(0, 6, "RIGHT ") == 0) name = "R " + name.substr(6);
    return "J" + std::to_string(s.joy_index + 1) + ": " + name;
}

// What the STICK AXIS row shows. A saved binding is read from the cfg (so a
// capture shows at once); AUTO is read from the per-frame resolution.
static std::string AnalogAxisText(int port) {
    const AnalogControlCfg* cfg = analog_control_cfg(port);
    const AnalogResolved* r = analog_control_resolved(port);
    if (!cfg) return "NONE";
    if (cfg->kind != 0) {
        const int j = joystick_find_by_id(cfg->dev_id);
        if (j < 0) return "NOT ATTACHED (USING AUTO)";
        AnalogSource s;
        s.joy_index = j;
        if (cfg->kind == 2) { s.kind = AnalogSrcKind::Trigger; s.trigger = cfg->trigger; }
        else { s.kind = AnalogSrcKind::StickAxis; s.stick = cfg->stick < 0 ? 0 : cfg->stick; s.axis = cfg->axis < 0 ? 0 : cfg->axis; }
        return AnalogSrcText(s);
    }
    return "AUTO (" + (r ? AnalogSrcText(r->src) : std::string("NONE")) + ")";
}

static bool GlobalRowListed(const struct ipd* in, bool isJoystick);   // defined with the binding rows below
static bool LocalRowListed(const InputPort* in, bool isJoystick);

// Is this port entry the primary entry of an analog control the menu lists? Its extension entry (the
// "increase" half) follows it.
static bool IsListedAnalogControl(const InputPort* in) {
    const int type = in->type & 0xFF;
    return type > IPT_ANALOG_START && type < IPT_ANALOG_END &&
           !(!options.cheat && (in->type & IPF_CHEAT));
}

// The listed analog control whose primary entry is entry number `entry` of the running game's input
// ports, and its input_analog[] ordinal (IPT_PORT entries seen so far, minus one); null when the game
// has no such control (a different game, no ports).
static InputPort* FindAnalogEntry(int entry, int* portOut) {
    if (entry < 0 || !Machine || !Machine->input_ports) return nullptr;
    int port = -1, i = 0;
    for (InputPort* in = Machine->input_ports; in->type != IPT_END; ++in, ++i) {
        if (in->type == IPT_PORT) { port++; continue; }
        if (i != entry) continue;
        if (!IsListedAnalogControl(in)) return nullptr;
        if (portOut) *portOut = port;
        return in;
    }
    return nullptr;
}

// One analog control's screen (m_analogEntry): the settings the old ANALOG CONTROLS page showed for it,
// plus its two direction bindings (for the SHOW choice kept by CONTROLS). Always for the running game.
// The expert rows (STICK AXIS, CENTRE SPEED, SPINNER 1:1) sit under -- ADVANCED --, last, and exist
// only with ADVANCED on (a stored value keeps applying while hidden). Everything is saved by
// save_input_port_settings when the screen is left.
void MenuManager::BuildAnalogControlMenu() {
    int port = -1;
    InputPort* in = FindAnalogEntry(m_analogEntry, &port);
    if (!in) {
        MenuItem gone;
        gone.label = "CONTROL NOT AVAILABLE";
        gone.readOnly = true;
        gone.getValueDisplay = []() { return std::string(); };
        m_items.push_back(gone);
        return;
    }
    m_analogPort = port;
    const int type = in->type & 0xFF;
    const std::string gameHint = "THIS GAME ONLY";
    {
        {
            // Key speed / delta (built here, listed after the bindings)
            MenuItem deltaItem;
            deltaItem.label = "KEY SPEED";
            deltaItem.footerHint = gameHint;
            deltaItem.getValueDisplay = [in]() { return std::to_string(IP_GET_DELTA(in)); };
            deltaItem.onAdjust = [in](int dir) {
                int val = IP_GET_DELTA(in) + dir;
                if (val < 1)   val = 1;
                if (val > 255) val = 255;
                IP_SET_DELTA(in, val);
            };
            deltaItem.hasLeft  = [in]() { return IP_GET_DELTA(in) > 1;   };
            deltaItem.hasRight = [in]() { return IP_GET_DELTA(in) < 255; };
            deltaItem.onActivate = []() {};
            deltaItem.getFraction = [in]() { return (IP_GET_DELTA(in) - 1) / 254.0f; };

            // Sensitivity
            MenuItem sensItem;
            sensItem.label = "SENSITIVITY";
            sensItem.footerHint = gameHint;
            sensItem.getValueDisplay = [in]() { return std::to_string(IP_GET_SENSITIVITY(in)) + "%"; };
            sensItem.onAdjust = [in](int dir) {
                int val = IP_GET_SENSITIVITY(in) + dir;
                if (val < 1)   val = 1;
                if (val > 255) val = 255;
                IP_SET_SENSITIVITY(in, val);
            };
            sensItem.hasLeft  = [in]() { return IP_GET_SENSITIVITY(in) > 1;   };
            sensItem.hasRight = [in]() { return IP_GET_SENSITIVITY(in) < 255; };
            sensItem.onActivate = []() {};
            sensItem.getFraction = [in]() { return (IP_GET_SENSITIVITY(in) - 1) / 254.0f; };
            m_items.push_back(sensItem);

            // Reverse toggle
            MenuItem revItem;
            revItem.label = "REVERSE";
            revItem.footerHint = gameHint;
            revItem.getValueDisplay = [in]() { return (in->type & IPF_REVERSE) ? "ON" : "OFF"; };
            revItem.onAdjust = [in](int dir) {
                int isRev = (in->type & IPF_REVERSE) ? 1 : 0;
                int newVal = isRev + dir;
                if (newVal < 0) newVal = 0;
                if (newVal > 1) newVal = 1;
                if (newVal) in->type |=  IPF_REVERSE;
                else        in->type &= ~IPF_REVERSE;
            };
            revItem.hasLeft  = [in]() { return (in->type & IPF_REVERSE) != 0; };
            revItem.hasRight = [in]() { return (in->type & IPF_REVERSE) == 0; };
            revItem.onActivate = []() {};
            revItem.cycles = true;
            m_items.push_back(revItem);

            // The two digital bindings, named for the control and shown for the SHOW choice (PAD
            // BUTTONS / KEYBOARD) kept by CONTROLS. The decrease half is the primary entry, the
            // increase half the extension entry that follows it. Listed where the old binding page
            // listed them (a binding the driver leaves out is not shown).
            {
                const bool joyShown = !m_controlsKeyboard;
                const bool isY = (type == IPT_TRACKBALL_Y || type == IPT_AD_STICK_Y);
                const char* decName = type == IPT_DIAL ? "TURN LEFT"  : isY ? "MOVE UP"   : "MOVE LEFT";
                const char* incName = type == IPT_DIAL ? "TURN RIGHT" : isY ? "MOVE DOWN" : "MOVE RIGHT";
                const std::string bindHint = std::string("BTN1 CHANGE  -  ") +
                    (joyShown ? "PAD, THIS GAME" : "KEYS, THIS GAME");
                if (LocalRowListed(in, joyShown))
                    m_items.push_back(MakeLocalBindingRow(in, joyShown, decName, bindHint));
                if (LocalRowListed(in + 1, joyShown))
                    m_items.push_back(MakeLocalBindingRow(in + 1, joyShown, incName, bindHint));
            }
            m_items.push_back(deltaItem);

            const bool haveCfg = port >= 0 && port < MAX_INPUT_PORTS && analog_control_cfg(port);
            if (haveCfg) {
                // STICK MODE: paddles only (dials and trackballs are always speed).
                if (type == IPT_PADDLE) {
                    MenuItem modeItem;
                    modeItem.label = "STICK MODE";
                    modeItem.footerHint = gameHint;
                    modeItem.getValueDisplay = [port]() -> std::string {
                        const AnalogControlCfg* c = analog_control_cfg(port);
                        if (!c) return "";
                        if (c->mode == AnalogMode::Position) return "POSITION";
                        if (c->mode == AnalogMode::Speed)    return "SPEED";
                        const AnalogResolved* r = analog_control_resolved(port);
                        return (r && r->mode == AnalogMode::Position) ? "AUTO (POSITION)" : "AUTO (SPEED)";
                    };
                    modeItem.onAdjust = [port](int dir) {
                        AnalogControlCfg* c = analog_control_cfg(port);
                        if (!c) return;
                        int v = (int)c->mode + dir;
                        if (v < 0) v = 0;
                        if (v > 2) v = 2;
                        c->mode = (AnalogMode)v;
                    };
                    modeItem.hasLeft  = [port]() { const AnalogControlCfg* c = analog_control_cfg(port); return c && c->mode != AnalogMode::Auto; };
                    modeItem.hasRight = [port]() { const AnalogControlCfg* c = analog_control_cfg(port); return c && c->mode != AnalogMode::Speed; };
                    modeItem.onActivate = []() {};
                    modeItem.cycles = true;
                    m_items.push_back(modeItem);
                }
            }

            // ADVANCED: STICK AXIS, CENTRE SPEED, SPINNER 1:1, last on the screen. Only built (heading
            // included) with ADVANCED on; a stored value keeps applying while hidden.
            if (haveCfg && config.input_advanced) {
                m_items.push_back(MakeHeadingItem("-- ADVANCED --"));

                // STICK AXIS: AUTO, or the axis / trigger bound by moving it.
                MenuItem axisItem;
                axisItem.label = "STICK AXIS";
                axisItem.getValueDisplay = [port]() { return AnalogAxisText(port); };
                axisItem.onAdjust = [port](int) {
                    AnalogControlCfg* c = analog_control_cfg(port);
                    if (!c) return;
                    c->kind = 0;
                    c->stick = -1;
                    c->axis = -1;
                    c->trigger = -1;
                    std::memset(c->dev_id, 0, sizeof(c->dev_id));
                };
                axisItem.hasLeft  = [port]() { const AnalogControlCfg* c = analog_control_cfg(port); return c && c->kind != 0; };
                axisItem.hasRight = axisItem.hasLeft;
                const bool adStick = (type == IPT_AD_STICK_X || type == IPT_AD_STICK_Y);
                axisItem.onActivate = [this, port, adStick]() { StartAxisCapture(port, adStick); };
                axisItem.footerHint = "BTN1 MOVE AN AXIS TO BIND   </> BACK TO AUTO";
                m_items.push_back(axisItem);

                // CENTRE SPEED: self-centring analog sticks only (IPT_AD_STICK_X/Y with IPF_CENTER).
                // Dials with IPF_CENTER keep their instant reset and get no row.
                if (adStick && (in->type & IPF_CENTER)) {
                    MenuItem centreItem;
                    centreItem.label = "CENTER SPEED";
                    centreItem.footerHint = gameHint;
                    centreItem.getValueDisplay = [port]() -> std::string {
                        const AnalogControlCfg* c = analog_control_cfg(port);
                        if (!c || c->centre_speed == 0) return "DEFAULT";
                        return std::to_string((int)c->centre_speed);
                    };
                    centreItem.onAdjust = [port](int dir) {
                        AnalogControlCfg* c = analog_control_cfg(port);
                        if (!c) return;
                        int v = (int)c->centre_speed + dir;
                        if (v < 0) v = 0;
                        if (v > ANALOG_CFG_MAX_CENTRE_SPEED) v = ANALOG_CFG_MAX_CENTRE_SPEED;
                        c->centre_speed = (uint8_t)v;
                    };
                    centreItem.hasLeft  = [port]() { const AnalogControlCfg* c = analog_control_cfg(port); return c && c->centre_speed > 0; };
                    centreItem.hasRight = [port]() { const AnalogControlCfg* c = analog_control_cfg(port); return c && c->centre_speed < ANALOG_CFG_MAX_CENTRE_SPEED; };
                    centreItem.onActivate = []() {};
                    centreItem.cycles = true;
                    m_items.push_back(centreItem);
                }

                // SPINNER 1:1: a dial only, with ADVANCED on. One turn of the player's spinner equals
                // one turn of the original control. When it cannot work the row is read-only and says
                // why; a stored ON stays stored.
                if (type == IPT_DIAL) {
                    int spinPlayer = 0;
                    switch (in->type & IPF_PLAYERMASK) {
                    case IPF_PLAYER2: spinPlayer = 1; break;
                    case IPF_PLAYER3: spinPlayer = 2; break;
                    case IPF_PLAYER4: spinPlayer = 3; break;
                    default: break;
                    }
                    // "" when usable, else the reason, in this order.
                    auto spinWhy = [spinPlayer]() -> std::string {
                        if (!Machine || !Machine->gamedrv || dial_original_counts_per_turn(Machine->gamedrv->name) <= 0)
                            return "NO GAME FIGURE";
                        const char* mp = config.mouse_player_path[spinPlayer];
                        if (!mp || !mp[0]) return "ASSIGN A MOUSE";
                        if (input_settings_mouse_cpt_raw(mp) <= 0) return "LEARN SPINNER";
                        return std::string();
                    };
                    MenuItem spinItem;
                    spinItem.label = "SPINNER 1:1";
                    spinItem.isDisabledFn = [spinWhy]() { return !spinWhy().empty(); };
                    spinItem.disabledReasonFn = spinWhy;
                    spinItem.getValueDisplay = [port, spinWhy]() -> std::string {
                        const std::string why = spinWhy();
                        if (!why.empty()) return why;
                        const AnalogControlCfg* c = analog_control_cfg(port);
                        return (c && c->dial_1to1 == 1) ? "ON" : "OFF";
                    };
                    spinItem.onAdjust = [port, spinWhy](int dir) {
                        AnalogControlCfg* c = analog_control_cfg(port);
                        if (!c || !spinWhy().empty()) return;
                        c->dial_1to1 = dir > 0 ? 1 : 0;
                    };
                    spinItem.hasLeft  = [port, spinWhy]() { const AnalogControlCfg* c = analog_control_cfg(port); return c && spinWhy().empty() && c->dial_1to1 == 1; };
                    spinItem.hasRight = [port, spinWhy]() { const AnalogControlCfg* c = analog_control_cfg(port); return c && spinWhy().empty() && c->dial_1to1 != 1; };
                    spinItem.onActivate = []() {};
                    spinItem.cycles = true;
                    spinItem.footerHint = "ONE TURN OF YOUR SPINNER = ONE TURN OF THE ORIGINAL";
                    m_items.push_back(spinItem);
                }
            }
        }
    }
}

// Is `code` also bound to another named input of the running game? Used to
// flag clashes on the game's own bindings. (Not done for the global lists:
// its defaults share keys on purpose -- P1 Left is also Paddle, Dial and
// Trackball left -- so nearly every row would be flagged.)
static bool BindingShared(const InputPort* self, bool isJoystick, int code) {
    if (code == 0 || code == IP_KEY_NONE || !Machine || !Machine->input_ports) return false;
    for (InputPort* p = Machine->input_ports; p->type != IPT_END; ++p) {
        if (p == self) continue;
        const int base = (int)(p->type & ~IPF_MASK);
        if (base == IPT_PORT || base == IPT_DIPSWITCH_NAME ||
            base == IPT_DIPSWITCH_SETTING || base == IPT_EXTENSION)
            continue;
        if (!input_port_name(p)) continue;
        const int other = isJoystick ? input_port_joy(p) : input_port_key(p);
        if (other == code) return true;
    }
    return false;
}

// ---- Binding rows ---------------------------------------------------------------------------------
// One implementation of each row kind, used by every screen that lists bindings (CONTROLS and, for
// an analog control's two directions, its own screen). The first button opens REBIND / CLEAR /
// RESTORE DEFAULT; the capture and the save are the menu's (m_isPolling, m_inputAssignmentHandler,
// save_input_port_settings on leaving the screen).

// Does the global list (inputport_defaults[]) show this entry for pad buttons / keys? Of the UI
// hotkeys the pad list has only the three that can be bound to a pad button (Pause, Cancel / Exit,
// Open Menu -- read by osd_ui_joy_poll); the rest are keyboard-only.
static bool GlobalRowListed(const struct ipd* in, bool isJoystick) {
    const bool joyBindableUi =
        in->type == IPT_UI_PAUSE || in->type == IPT_UI_CANCEL ||
        in->type == IPT_UI_CONFIGURE;
    return in->name &&
        !(in->type & IPF_UNUSED) &&
        !(!options.cheat && (in->type & IPF_CHEAT)) &&
        !(isJoystick && is_ui_input_type(in->type) && !joyBindableUi) &&
        ((isJoystick  && in->joystick != IP_JOY_NONE) ||
         (!isJoystick && in->keyboard  != IP_KEY_NONE));
}

// Does the game's own list show this port entry for pad buttons / keys?
static bool LocalRowListed(const InputPort* in, bool isJoystick) {
    return input_port_name(in) &&
        ((isJoystick  && input_port_joy(in) != IP_JOY_NONE) ||
         (!isJoystick && input_port_key(in) != IP_KEY_NONE));
}

MenuItem MenuManager::MakeGlobalBindingRow(struct ipd* in, bool isJoystick, const std::string& hint) {
    MenuItem item;
    item.label = in->name;
    item.footerHint = hint;
    item.getValueDisplay = [in, isJoystick]() {
        if (isJoystick) return std::string(osd_joy_name(in->joystick));
        return GetKeyName(in->keyboard);
    };
    item.onActivate = [this, in, isJoystick]() {
        m_isPolling    = true;
        m_pollingIsJoy = isJoystick;
        m_pollArmed    = false;   // see PollInput: the A that got us here may still be down
        m_inputAssignmentHandler = [in, isJoystick](int code) {
            // No osd_key_invalid() filter — UI hotkeys are now
            // rebindable via the same menu, so no keys are reserved.
            // Conflicts (binding the same key to two actions) make
            // both actions fire.
            if (isJoystick) in->joystick = code;
            else            in->keyboard = code;
        };
    };
    // The first button opens REBIND / CLEAR / RESTORE DEFAULT.
    // Left/Right used to clear the binding outright, which a
    // slightly diagonal stick push did by accident.
    item.isBinding = true;
    item.onRebind  = item.onActivate;
    item.onActivate = []() {};
    item.onClear = [in, isJoystick]() {
        if (isJoystick) in->joystick = 0;
        else            in->keyboard = 0;
    };
    item.onRestore = [in, isJoystick]() {
        int key = 0, joy = 0;
        if (!input_default_binding(in->type, &key, &joy)) return;
        if (isJoystick) in->joystick = (UINT16)joy;
        else            in->keyboard = (UINT16)key;
    };
    item.onAdjust = [](int) {};
    // Key/joy input rows do not have a left/right range to arrow through.
    item.hasLeft  = []() { return false; };
    item.hasRight = []() { return false; };
    return item;
}

MenuItem MenuManager::MakeLocalBindingRow(InputPort* in, bool isJoystick, const std::string& label,
                                          const std::string& hint) {
    MenuItem item;
    item.label = label;
    item.footerHint = hint;
    item.getValueDisplay = [in, isJoystick]() {
        const int code = isJoystick ? input_port_joy(in) : input_port_key(in);
        std::string s = isJoystick ? std::string(osd_joy_name(code)) : GetKeyName(code);
        // Another input of this game answers to the same key or
        // button: both will act on one press.
        if (BindingShared(in, isJoystick, code)) s += " (SHARED)";
        return s;
    };
    item.onActivate = [this, in, isJoystick]() {
        m_isPolling    = true;
        m_pollingIsJoy = isJoystick;
        m_pollArmed    = false;   // see PollInput: the A that got us here may still be down
        m_inputAssignmentHandler = [in, isJoystick](int code) {
            // No osd_key_invalid() filter — see the global row above.
            if (isJoystick) in->joystick = code;
            else            in->keyboard = code;
        };
    };
    // Same three-way choice as the global list. The default here
    // is the driver's own entry for this port (usually "follow
    // the global binding").
    item.isBinding = true;
    item.onRebind  = item.onActivate;
    item.onActivate = []() {};
    item.onClear = [in, isJoystick]() {
        if (isJoystick) in->joystick = 0;
        else            in->keyboard = 0;
    };
    item.onRestore = [in, isJoystick]() {
        if (!Machine || !Machine->gamedrv || !Machine->gamedrv->input_ports) return;
        const InputPort* def = Machine->gamedrv->input_ports + (in - Machine->input_ports);
        if (isJoystick) in->joystick = def->joystick;
        else            in->keyboard = def->keyboard;
    };
    item.onAdjust = [](int) {};
    item.hasLeft  = []() { return false; };
    item.hasRight = []() { return false; };
    return item;
}

// CONTROLS. FOR picks the list (MENU AND SYSTEM / ALL GAMES / the running game), SHOW the kind of
// binding (pad buttons / keyboard). Rows 0 and 1 are the two switches and stay there, so a rebuild
// can leave the cursor where it was. The lists are today's: inputport_defaults[] split into its UI
// entries (MENU AND SYSTEM) and the rest (ALL GAMES), and the driver's own ports (the game). In the
// game list an analog control's two bindings are not listed; the control is one row that opens its
// screen. Saved by save_input_port_settings (default.cfg and the game's cfg) when the screen is left
// or a switch is moved.
void MenuManager::BuildControlsMenu() {
    const bool haveGame = !emulator_is_gui_active() && Machine && Machine->gamedrv;
    if (!haveGame && m_controlsFor == 2) m_controlsFor = 1;
    m_controlsBuiltFor = m_controlsFor;
    m_controlsBuiltKeyboard = m_controlsKeyboard;
    const bool joy = !m_controlsKeyboard;
    const int  pos = m_controlsFor;
    std::string gameName = RunningGameName();
    if (gameName.empty() && haveGame) {
        const char* d = Machine->gamedrv->desc;
        gameName = (d && *d) ? d : "THIS GAME";
        for (char& ch : gameName) ch = (char)std::toupper((unsigned char)ch);
    }

    // FOR. The rows are rebuilt for the new position by CheckStickTestDevices.
    {
        const int maxPos = haveGame ? 2 : 1;
        MenuItem fr;
        fr.label = "FOR";
        fr.cycles = true;
        fr.footerHint = haveGame ? "MENU KEYS, ALL GAMES, THIS GAME" : "MENU KEYS OR ALL GAMES";
        fr.getValueDisplay = [this, gameName]() -> std::string {
            if (m_controlsFor == 0) return "MENU AND SYSTEM";
            if (m_controlsFor == 1) return "ALL GAMES";
            return FitText(gameName, 16);
        };
        fr.onAdjust = [this, maxPos](int dir) {
            m_controlsFor = std::clamp(m_controlsFor + (dir < 0 ? -1 : 1), 0, maxPos);
        };
        fr.hasLeft  = [this]() { return m_controlsFor > 0; };
        fr.hasRight = [this, maxPos]() { return m_controlsFor < maxPos; };
        fr.onActivate = []() {};
        m_items.push_back(fr);
    }
    // SHOW.
    {
        MenuItem sh;
        sh.label = "SHOW";
        sh.cycles = true;
        sh.footerHint = "PAD BUTTONS OR KEYBOARD KEYS";
        sh.getValueDisplay = [this]() { return std::string(m_controlsKeyboard ? "KEYBOARD" : "PAD BUTTONS"); };
        sh.onAdjust = [this](int dir) { m_controlsKeyboard = dir > 0; };
        sh.hasLeft  = [this]() { return m_controlsKeyboard; };
        sh.hasRight = [this]() { return !m_controlsKeyboard; };
        sh.onActivate = []() {};
        m_items.push_back(sh);
    }

    // Whom a rebind affects, said on the hint line.
    const std::string kind = "BTN1 CHANGE  -  ";
    const std::string hint = pos == 0 ? kind + "MENU AND SYSTEM"
                           : pos == 1 ? kind + "EVERY GAME"
                                      : kind + "THIS GAME ONLY";

    const size_t listStart = m_items.size();
    if (pos == 2) {
        if (Machine->input_ports == nullptr) {
            MenuItem none = MenuItem::Link("NO INPUT PORTS", []() {});
            none.isAction = true;   // a note, not a page: no ">>"
            m_items.push_back(none);
        }
        else {
            int port = -1;   // input_analog[] ordinal: IPT_PORT entries seen so far, minus one
            for (InputPort* in = Machine->input_ports; in->type != IPT_END; ++in) {
                if (in->type == IPT_PORT) { port++; continue; }
                if ((in->type & ~IPF_MASK) == IPT_EXTENSION) continue;   // an analog control's second half
                if (IsListedAnalogControl(in)) {
                    // One row per analog control; its two bindings are on its own screen.
                    MenuItem ac;
                    ac.label = input_port_name(in);
                    ac.opensPage = true;
                    ac.getValueDisplay = []() { return std::string(); };
                    ac.onAdjust = [](int) {};
                    ac.hasLeft  = []() { return false; };
                    ac.hasRight = []() { return false; };
                    ac.onActivate = [this, in, port]() {
                        m_analogEntry = (int)(in - Machine->input_ports);
                        m_analogPort = port;
                        m_controlsReturnRow = m_selectedIndex;
                        TransitionTo(MenuID::AnalogControl);
                    };
                    m_items.push_back(ac);
                    continue;
                }
                if (LocalRowListed(in, joy))
                    m_items.push_back(MakeLocalBindingRow(in, joy, input_port_name(in), hint));
            }
        }
    }
    else {
        for (struct ipd* in = inputport_defaults; in->type != IPT_END; ++in) {
            if (is_ui_input_type(in->type) != (pos == 0)) continue;
            if (GlobalRowListed(in, joy))
                m_items.push_back(MakeGlobalBindingRow(in, joy, hint));
        }
    }
    const size_t listEnd = m_items.size();

    // Restores the default binding of every row listed above: the same action as each row's own
    // RESTORE DEFAULT. Nothing is rebuilt; leaving the screen saves, as for any rebind.
    AddTwoPressRow("RESET THESE CONTROLS", "BTN1 RESTORES THESE BINDINGS", MenuID::None,
        [this, listStart, listEnd]() {
            if (m_page != MenuID::Controls || listEnd > m_items.size()) return;
            for (size_t i = listStart; i < listEnd; ++i)
                if (m_items[i].isBinding && m_items[i].onRestore) m_items[i].onRestore();
        });
}

// ----------------------------------------------------------------------
// Drawing & Navigation
// ----------------------------------------------------------------------

namespace {

    // ---- Frame geometry, in the 1024x768 overlay (y runs upward) ----
    constexpr float PANEL_L   = 56.0f;
    constexpr float PANEL_R   = 968.0f;
    constexpr float PANEL_T   = 730.0f;
    constexpr float PANEL_B   = 92.0f;
    constexpr float HEAD_Y    = 690.0f;    // tab bar / page title baseline
    constexpr float SEP_TOP_Y = 672.0f;
    constexpr float ROW0_Y    = 636.0f;    // first list row; rows step down by MENU_LINE_HEIGHT
    constexpr float MSG_Y     = 182.0f;    // capture prompt
    constexpr float SEP_BOT_Y = 166.0f;
    constexpr float FOOT_Y    = 124.0f;

    constexpr float LABEL_X   = 92.0f;
    constexpr float VALUE_X   = LABEL_X + VALUE_X_OFFSET;   // 442
    constexpr float VALUE_W   = 320.0f;    // value field; longer values marquee or are cut
    constexpr float GAUGE_W   = 170.0f;
    constexpr float TAG_R     = 946.0f;    // right edge of the THIS GAME / ALL GAMES tag
    constexpr float TAG_SCALE = 1.2f;
    constexpr float CURSOR_L  = 80.0f;
    constexpr float CURSOR_R  = 954.0f;
    constexpr float GUTTER_X  = 60.0f;     // scroll triangles, left of the cursor box
    constexpr float TAB_GAP   = 30.0f;

    // ---- Colours ----
    constexpr unsigned int COL_PANEL  = MAKE_RGBA(3, 6, 12, 238);
    constexpr unsigned int COL_FRAME  = MAKE_RGBA(95, 208, 255, 255);
    constexpr unsigned int COL_CURSOR = MAKE_RGBA(95, 208, 255, 255);
    constexpr unsigned int COL_TEXT   = MAKE_RGBA(190, 215, 240, 255);
    constexpr unsigned int COL_SEL    = MAKE_RGBA(255, 255, 255, 255);
    constexpr unsigned int COL_DIM    = MAKE_RGBA(105, 125, 145, 255);
    constexpr unsigned int COL_HINT   = MAKE_RGBA(255, 215, 95, 255);
    // The ">>" that marks a row opening another page: green, distinct from the
    // cyan cursor, the pale blue text, the grey tag and the yellow hint.
    constexpr unsigned int COL_PAGE   = MAKE_RGBA(120, 225, 140, 255);
    constexpr float PAGE_GAP = 12.0f;   // space between a link label and its ">>"

    void MenuBox(float l, float b, float r, float t, unsigned int col) {
        VF.DrawLine(l, b, r, b, col);
        VF.DrawLine(r, b, r, t, col);
        VF.DrawLine(r, t, l, t, col);
        VF.DrawLine(l, t, l, b, col);
    }

    // Cut a string to what fits in `width` at the menu font, marking the cut.
    std::string MenuFit(const std::string& s, float width) {
        const size_t maxChars = (size_t)(width / CHAR_PITCH);
        if (s.length() <= maxChars || maxChars < 3) return s;
        return s.substr(0, maxChars - 2) + "..";
    }

    // Line gauge: a bright bar for the filled part, a faint line for the
    // rest, and a tick at each end.
    void MenuGauge(float x, float y, float frac, unsigned int colFill) {
        frac = std::clamp(frac, 0.0f, 1.0f);
        const float mid = y + 9.0f;
        const float xf  = x + GAUGE_W * frac;
        VF.DrawLine(x, mid, x + GAUGE_W, mid, COL_DIM);
        if (frac > 0.0f) {
            VF.DrawLine(x, mid - 1.5f, xf, mid - 1.5f, colFill);
            VF.DrawLine(x, mid + 1.5f, xf, mid + 1.5f, colFill);
            VF.DrawLine(xf, mid - 1.5f, xf, mid + 1.5f, colFill);
        }
        VF.DrawLine(x, mid - 7.0f, x, mid + 7.0f, COL_TEXT);
        VF.DrawLine(x + GAUGE_W, mid - 7.0f, x + GAUGE_W, mid + 7.0f, COL_TEXT);
    }

} // end anonymous namespace

// The dark backdrop and outline every menu-style panel sits on. Exported so
// the first-run notice and the exit dialog share the look (see menu.h).
void menu_draw_panel(float left, float bottom, float right, float top) {
    VF.DrawQuad((left + right) * 0.5f, (bottom + top) * 0.5f,
        right - left, top - bottom, COL_PANEL);
    MenuBox(left, bottom, right, top, COL_FRAME);
}

// Footer line: what the two buttons and the stick do on the row under the
// cursor. Named for a control panel (BTN1 / BTN2); on a pad those are A and
// B, on a keyboard Enter and Esc.
std::string MenuManager::FooterHint() const {
    if (m_capAxis) {
        if (m_capSettling) return "LET GO OF THE AXIS";
        return m_capAdStick ? "MOVE THE AXIS TO USE  -  BACK TO CANCEL"
                            : "MOVE THE AXIS OR TRIGGER TO USE  -  BACK TO CANCEL";
    }
    if (m_calActive) {
        // What the buttons do on the calibration screen: only button 0 finishes, only button 1 (and
        // the menu keys) cancels. A gamepad names them A and B.
        const bool pad = m_calJoy >= 0 && m_calJoy < MAX_JOYSTICKS && joy[m_calJoy].is_gamepad != 0;
        if (m_cal.phase == CalPhase::Rest)
            return pad ? "B = CANCEL" : "ESC = CANCEL";
        return pad ? "A = DONE   B = CANCEL" : "BUTTON 1 = DONE   ESC = CANCEL";
    }
    if (m_learnActive) return "BUTTON = DONE   ESC = CANCEL";
    if (m_isPolling)  return "WAITING FOR INPUT";
    if (!m_capNote.empty() && MenuNowMs() < m_capNoteUntilMs) return m_capNote;
    if (m_choiceOpen) return "UP/DOWN CHOOSE   BTN1 SELECT   BTN2 CANCEL";
    if (m_focusTabs)  return "</> CHANGE TAB   DOWN LIST   BTN2 CLOSE";

    std::string h;
    if (m_selectedIndex >= 0 && m_selectedIndex < (int)m_items.size()) {
        const MenuItem& it = m_items[m_selectedIndex];
        if (it.disabled())        h = it.disabledHint.empty() ? std::string("NOT AVAILABLE") : it.disabledHint;
        else if (!it.footerHint.empty()) h = it.footerHint;
        else if (it.isBinding)    h = "BTN1 CHANGE";
        else if (it.isAction)     h = "BTN1 SELECT";
        else if (it.isLink || it.opensPage) h = "BTN1 OPENS";
        else if (it.readOnly)     h = "";
        else if (it.getFraction)  h = "</> ADJUST";
        else if (it.cycles)       h = "</> OR BTN1 CHANGE";
        else if ((it.hasLeft && it.hasLeft()) || (it.hasRight && it.hasRight()))
                                  h = "</> CHANGE";
    }
    if (!h.empty()) h += "   ";
    h += (m_page != MenuID::None) ? "BTN2 BACK" : "BTN2 CLOSE";
    if (m_page == MenuID::None && m_selectedIndex == 0) h += "   UP TABS";
    return h;
}

void MenuManager::DrawRows() {
    const int count = (int)m_items.size();
    if (m_selectedIndex < m_scrollOffset)
        m_scrollOffset = m_selectedIndex;
    if (m_selectedIndex >= m_scrollOffset + VISIBLE_ITEMS)
        m_scrollOffset = m_selectedIndex - VISIBLE_ITEMS + 1;
    if (m_scrollOffset < 0) m_scrollOffset = 0;

    const int visibleCount = (std::max)(0, (std::min)(count - m_scrollOffset, VISIBLE_ITEMS));

    float y = ROW0_Y;
    for (int i = m_scrollOffset; i < m_scrollOffset + visibleCount; ++i, y -= MENU_LINE_HEIGHT) {
        const MenuItem& it = m_items[i];
        const bool isSelected = (i == m_selectedIndex) && !m_focusTabs;
        const bool isOff = it.disabled();
        // A lit row (its controller is being pressed) is drawn in the hint color with a frame
        // just inside where the cursor goes, so it shows on the selected row too.
        const bool isLit = !isOff && it.isLit && it.isLit();
        // A flashing row (its controller is rumbling) swaps between the hint color and dim
        // about four times a second.
        const bool isFlashing = !isOff && it.isFlashing && it.isFlashing();
        const bool flashOn = (((long long)(MenuNowMs() / 125.0)) & 1) == 0;
        const unsigned int color = isOff ? RGB_DISABLED
            : isFlashing ? (flashOn ? COL_HINT : COL_DIM)
            : isLit ? COL_HINT
            : (isSelected ? COL_SEL : COL_TEXT);

        // The cursor is an outline box, drawn the same on a greyed row, so it
        // can never be invisible.
        if (isSelected)
            MenuBox(CURSOR_L, y - 6.0f, CURSOR_R, y + 22.0f, isOff ? RGB_DISABLED : COL_CURSOR);
        if (isLit)
            MenuBox(CURSOR_L + 4.0f, y - 3.0f, CURSOR_R - 4.0f, y + 19.0f, COL_HINT);

        const bool wideLabel = it.wideIfNoValue && !isOff &&
            (!it.getValueDisplay || it.getValueDisplay().empty());
        const bool hasValueColumn = (!it.isLink || isOff) && !wideLabel;
        // A row that opens a page carries ">>" at the right edge.
        const bool opensPageRow = (it.isLink && !it.isAction) || it.opensPage;
        const float pageMarkW = VF.GetStringPitch(">>", FONT_SCALE, 0);
        const float labelW = hasValueColumn ? (VALUE_X - LABEL_X - 16.0f)
            : (TAG_R - LABEL_X - (opensPageRow ? pageMarkW + PAGE_GAP : 0.0f));
        if (isSelected)
            VF.PrintMarquee(LABEL_X, (int)y, labelW, color, FONT_SCALE, "%s", it.label.c_str());
        else
            VF.Print(LABEL_X, (int)y, color, FONT_SCALE, "%s", MenuFit(it.label, labelW).c_str());

        if (isOff) {
            // Why it is greyed -- for links as well as values.
            const std::string why = it.reasonText();
            if (isSelected)
                VF.PrintMarquee(VALUE_X, (int)y, TAG_R - VALUE_X, RGB_DISABLED, FONT_SCALE, "%s", why.c_str());
            else
                VF.Print(VALUE_X, (int)y, RGB_DISABLED, FONT_SCALE, "%s",
                    MenuFit(why, TAG_R - VALUE_X).c_str());
            continue;
        }

        if (it.isLink) {
            // A sub-page is marked with ">>" at the right edge; a command has no mark.
            if (!it.isAction)
                VF.Print(TAG_R - pageMarkW, (int)y, COL_PAGE, FONT_SCALE, ">>");
            continue;
        }

        const std::string val = it.getValueDisplay ? it.getValueDisplay() : std::string();
        const bool left  = isSelected && it.hasLeft  && it.hasLeft();
        const bool right = isSelected && it.hasRight && it.hasRight();
        float endX = VALUE_X;

        if (left)
            VF.Print(VALUE_X - CHAR_PITCH - 5.0f, (int)y, COL_CURSOR, FONT_SCALE, "<");

        if (it.getFraction) {
            MenuGauge(VALUE_X, y, it.getFraction(), isSelected ? COL_CURSOR : COL_TEXT);
            const float numX = VALUE_X + GAUGE_W + 14.0f;
            VF.Print(numX, (int)y, color, FONT_SCALE, "%s", val.c_str());
            endX = numX + (float)val.length() * CHAR_PITCH;
        }
        else {
            // A read-only value has no arrows or tag to leave room for.
            const float valW = it.readOnly ? (TAG_R - VALUE_X) : VALUE_W;
            if (isSelected) {
                VF.PrintMarquee(VALUE_X, (int)y, valW, color, FONT_SCALE, "%s", val.c_str());
                endX = VALUE_X + (std::min)((float)val.length() * CHAR_PITCH, valW);
            }
            else {
                VF.Print(VALUE_X, (int)y, color, FONT_SCALE, "%s", MenuFit(val, valW).c_str());
            }
        }

        if (right)
            VF.Print(endX + 5.0f, (int)y, COL_CURSOR, FONT_SCALE, ">");

        // Where the setting is saved.
        if (it.scope != MenuItem::Scope::None) {
            const char* tag = (it.scope == MenuItem::Scope::Global) ? "ALL GAMES" : "THIS GAME";
            const float w = VF.GetStringPitch(tag, TAG_SCALE, 0);
            VF.Print(TAG_R - w, (int)(y + 3.0f), COL_DIM, TAG_SCALE, "%s", tag);
        }

        // A value row that opens a page (DEVICES): the value above, ">>" at the right edge.
        if (it.opensPage)
            VF.Print(TAG_R - pageMarkW, (int)y, COL_PAGE, FONT_SCALE, ">>");
    }

    // More rows above / below.
    if (m_scrollOffset > 0)
        VF.Print(GUTTER_X, (int)ROW0_Y, COL_HINT, FONT_SCALE, "\x1E");
    if (m_scrollOffset + visibleCount < count)
        VF.Print(GUTTER_X, (int)(ROW0_Y - (VISIBLE_ITEMS - 1) * MENU_LINE_HEIGHT),
            COL_HINT, FONT_SCALE, "\x1F");
}

// The REBIND / CLEAR / RESTORE DEFAULT box. It takes over the list area:
// the filled backdrop is drawn before any text, so a box laid over the rows
// would show them through it.
void MenuManager::DrawChoice() {
    if (m_selectedIndex < 0 || m_selectedIndex >= (int)m_items.size()) return;
    const MenuItem& it = m_items[m_selectedIndex];

    const std::string now = it.getValueDisplay ? it.getValueDisplay() : std::string();
    VF.Print(LABEL_X, (int)ROW0_Y, COL_HINT, FONT_SCALE, "%s", MenuFit(it.label, TAG_R - LABEL_X).c_str());
    VF.Print(LABEL_X, (int)(ROW0_Y - MENU_LINE_HEIGHT), COL_TEXT, FONT_SCALE, "NOW: %s",
        MenuFit(now, TAG_R - LABEL_X - 6.0f * CHAR_PITCH).c_str());

    static const char* const kChoices[3] = { "REBIND", "CLEAR", "RESTORE DEFAULT" };
    float y = ROW0_Y - 3.0f * MENU_LINE_HEIGHT;
    for (int i = 0; i < 3; ++i, y -= MENU_LINE_HEIGHT) {
        const bool sel = (i == m_choiceIndex);
        if (sel) MenuBox(CURSOR_L, y - 6.0f, CURSOR_R, y + 22.0f, COL_CURSOR);
        VF.Print(LABEL_X, (int)y, sel ? COL_SEL : COL_TEXT, FONT_SCALE, "%s", kChoices[i]);
    }
}

// The live tuning strip: one picture setting on a narrow panel along the
// bottom edge, everything else left clear (the renderer also drops its
// full-screen dim) so the change is judged on the real picture.
void MenuManager::DrawStrip() {
    constexpr float STRIP_B = 18.0f, STRIP_T = 110.0f;
    constexpr float ROW_Y = 70.0f, HINT_Y = 32.0f;

    menu_draw_panel(PANEL_L, STRIP_B, PANEL_R, STRIP_T);

    if (m_selectedIndex < 0 || m_selectedIndex >= (int)m_items.size()) return;
    const MenuItem& it = m_items[m_selectedIndex];

    VF.Print(LABEL_X, (int)ROW_Y, COL_SEL, FONT_SCALE, "%s",
        MenuFit(it.label, VALUE_X - LABEL_X - 16.0f).c_str());

    const std::string val = it.getValueDisplay ? it.getValueDisplay() : std::string();
    const bool left  = it.hasLeft  && it.hasLeft();
    const bool right = it.hasRight && it.hasRight();
    float endX = VALUE_X;

    if (left)
        VF.Print(VALUE_X - CHAR_PITCH - 5.0f, (int)ROW_Y, COL_CURSOR, FONT_SCALE, "<");
    if (it.getFraction) {
        MenuGauge(VALUE_X, ROW_Y, it.getFraction(), COL_CURSOR);
        const float numX = VALUE_X + GAUGE_W + 14.0f;
        VF.Print(numX, (int)ROW_Y, COL_SEL, FONT_SCALE, "%s", val.c_str());
        endX = numX + (float)val.length() * CHAR_PITCH;
    }
    else {
        VF.PrintMarquee(VALUE_X, (int)ROW_Y, VALUE_W, COL_SEL, FONT_SCALE, "%s", val.c_str());
        endX = VALUE_X + (std::min)((float)val.length() * CHAR_PITCH, VALUE_W);
    }
    if (right)
        VF.Print(endX + 5.0f, (int)ROW_Y, COL_CURSOR, FONT_SCALE, ">");

    // Say so when the strip has let a paused game run for this setting
    // (UpdateAutoPause), so the picture starting to move is not a surprise.
    VF.Print(LABEL_X, (int)HINT_Y, COL_HINT, TAG_SCALE, "%s",
        m_autoUnpaused ? "GAME RUNS WHILE YOU TUNE THIS     UP/DOWN NEXT SETTING     BTN2 DONE"
                       : "</> ADJUST     UP/DOWN NEXT SETTING     BTN2 DONE");
}

void MenuManager::Draw() {
    if (!m_showMenu) return;

    // Fold the strip back out by itself after a few seconds without input.
    if (m_strip &&
        ((MenuNowMs() - m_stripStampMs) > STRIP_IDLE_MS ||
         m_selectedIndex < 0 || m_selectedIndex >= (int)m_items.size()))
        m_strip = false;

    // Every frame, whatever just changed the strip: let a paused game run
    // while it is on a setting that needs movement, and pause it again after.
    UpdateAutoPause();

    if (m_strip) {
        DrawStrip();
        return;
    }

    menu_draw_panel(PANEL_L, PANEL_B, PANEL_R, PANEL_T);
    VF.DrawLine(PANEL_L, SEP_TOP_Y, PANEL_R, SEP_TOP_Y, COL_FRAME);
    VF.DrawLine(PANEL_L, SEP_BOT_Y, PANEL_R, SEP_BOT_Y, COL_FRAME);

    // ---- Header: the tab bar, or the open page's title ----
    if (m_page == MenuID::None) {
        float x = LABEL_X;
        for (int t = 0; t < (int)m_tabs.size(); ++t) {
            const char* name = TabName(m_tabs[t]);
            const float w = VF.GetStringPitch(name, FONT_SCALE, 0);
            const bool current = (t == m_tabIndex);
            VF.Print(x, (int)HEAD_Y, current ? COL_HINT : COL_DIM, FONT_SCALE, "%s", name);
            if (current) {
                if (m_focusTabs) {
                    MenuBox(x - 9.0f, HEAD_Y - 7.0f, x + w + 9.0f, HEAD_Y + 23.0f, COL_CURSOR);
                }
                else {
                    VF.DrawLine(x - 2.0f, HEAD_Y - 6.0f,  x + w + 2.0f, HEAD_Y - 6.0f,  COL_HINT);
                    VF.DrawLine(x - 2.0f, HEAD_Y - 10.0f, x + w + 2.0f, HEAD_Y - 10.0f, COL_HINT);
                }
            }
            x += w + TAB_GAP;
        }
    }
    else {
        VF.Print(LABEL_X, (int)HEAD_Y, COL_HINT, FONT_SCALE, "%s", GetTitleText().c_str());
    }

    // ---- Body ----
    if (m_choiceOpen) DrawChoice();
    else              DrawRows();

    // ---- Capture prompt, with the seconds left before it gives up ----
    if (m_isPolling) {
        const double left = POLL_TIMEOUT_MS - (MenuNowMs() - m_pollStartMs);
        const int secs = (std::max)(1, (int)std::ceil(left / 1000.0));
        if (m_calActive) {
            const double calLeft = CAL_TIMEOUT_MS - (MenuNowMs() - m_pollStartMs);
            VF.Print(LABEL_X, (int)MSG_Y, COL_HINT, FONT_SCALE, "CALIBRATING   CANCELS IN %d",
                (std::max)(1, (int)std::ceil(calLeft / 1000.0)));
        }
        else if (m_learnActive) {
            const double learnLeft = CAL_TIMEOUT_MS - (MenuNowMs() - m_pollStartMs);
            VF.Print(LABEL_X, (int)MSG_Y, COL_HINT, FONT_SCALE, "LEARNING   CANCELS IN %d",
                (std::max)(1, (int)std::ceil(learnLeft / 1000.0)));
        }
        else if (m_capAxis)
            VF.Print(LABEL_X, (int)MSG_Y, COL_HINT, FONT_SCALE, "%s",
                m_capSettling ? "BOUND" : (m_capAdStick ? "MOVE THE AXIS" : "MOVE AN AXIS OR TRIGGER"));
        else
        VF.Print(LABEL_X, (int)MSG_Y, COL_HINT, FONT_SCALE, "%s   CANCELS IN %d",
            m_pollingIsJoy ? "PRESS A BUTTON OR PUSH THE STICK" : "PRESS A KEY", secs);
    }

    // ---- Footer: hints on the left, position in the list on the right ----
    VF.Print(LABEL_X, (int)FOOT_Y, COL_HINT, FOOTER_SCALE, "%s", FooterHint().c_str());
    if (!m_focusTabs && !m_choiceOpen && !m_items.empty()) {
        char pos[24];
        snprintf(pos, sizeof(pos), "%d/%d", m_selectedIndex + 1, (int)m_items.size());
        const float w = VF.GetStringPitch(pos, FOOTER_SCALE, 0);
        VF.Print(TAG_R - w, (int)FOOT_Y, COL_HINT, FOOTER_SCALE, "%s", pos);
    }
}




void MenuManager::Navigate(int dir) {
    if (m_isPolling) return;

    if (m_strip) {
        StripStep(dir);
        return;
    }

    if (m_choiceOpen) {
        m_choiceIndex = std::clamp(m_choiceIndex + (dir < 0 ? -1 : 1), 0, 2);
        return;
    }

    // On the tab bar: down drops back into the list, up does nothing.
    if (m_focusTabs) {
        if (dir > 0) m_focusTabs = false;
        return;
    }

    const int count = (int)m_items.size();
    if (count == 0) {
        if (dir < 0 && m_page == MenuID::None) m_focusTabs = true;
        return;
    }

    if (dir < 0) {
        if (m_selectedIndex > 0)
            --m_selectedIndex;
        else if (m_page == MenuID::None)
            m_focusTabs = true;     // up past the first row reaches the tabs
    }
    else {
        // Down from the last row wraps to the first.
        m_selectedIndex = (m_selectedIndex + 1) % count;
    }
}

// Things that have to happen as soon as a setting changes: apply it where
// the page used to do so wholesale, and remember that its group needs saving.
void MenuManager::AfterChange(const MenuItem& it) {
    if (it.saveGroup == MenuID::Video) {
        set_points_lines();
        setup_video_config();
    }
    else if (it.saveGroup == MenuID::Audio) {
        // Apply master volume and ambient toggles immediately.
        AAE_ApplyAudioVolumesFromConfig(0);
        setup_ambient(0);
    }
    else if (it.saveGroup == MenuID::StickSettings) {
        // Apply at once: the next poll shapes with the new values.
        SyncLegacyStickKeys();
        config_push_stick_settings();
    }
    MarkDirty(it.saveGroup);
}

// Step a two-state or option row to its next value, wrapping at the end.
void MenuManager::CycleItem(const MenuItem& it) {
    if (it.onCycle) {
        it.onCycle();
        return;
    }
    if (!it.onAdjust) return;
    if (it.hasRight && it.hasRight()) {
        it.onAdjust(1);
        return;
    }
    // At the last value: walk back to the first.
    for (int guard = 0; guard < 64 && it.hasLeft && it.hasLeft(); ++guard)
        it.onAdjust(-1);
}

void MenuManager::Adjust(int dir) {
    if (m_isPolling || m_choiceOpen) return;

    if (m_focusTabs) {
        ChangeTab(dir);
        return;
    }

    if (m_selectedIndex < 0 || m_selectedIndex >= (int)m_items.size()) return;
    const MenuItem& it = m_items[m_selectedIndex];

    // Greyed rows do nothing. Neither do links, or binding rows: left/right
    // used to clear a binding with no warning.
    if (it.disabled() || it.isLink || it.isBinding || it.readOnly) return;

    if (it.onAdjust) {
        it.onAdjust(dir);
        AfterChange(it);
        // A picture setting: get the menu out of the way of the picture.
        if (it.liveTune) EnterStrip();
    }
}

void MenuManager::Select() {
    if (m_isPolling) return;

    if (m_strip) {
        m_strip = false;     // done tuning: back to the full menu
        return;
    }

    if (m_choiceOpen) {
        if (m_selectedIndex < 0 || m_selectedIndex >= (int)m_items.size()) {
            m_choiceOpen = false;
            return;
        }
        // Copy the action out first: a rebind starts a capture, and nothing
        // here may depend on the row surviving the call.
        const MenuItem& it = m_items[m_selectedIndex];
        std::function<void()> act =
            (m_choiceIndex == 0) ? it.onRebind :
            (m_choiceIndex == 1) ? it.onClear  : it.onRestore;
        m_choiceOpen = false;
        if (act) act();
        return;
    }

    if (m_focusTabs) {
        m_focusTabs = false;
        return;
    }

    if (m_selectedIndex < 0 || m_selectedIndex >= (int)m_items.size()) return;
    const MenuItem& it = m_items[m_selectedIndex];

    // Block Enter on disabled items (e.g. a greyed-out submenu link).
    if (it.disabled() || it.readOnly) return;

    if (it.isBinding) {
        m_choiceOpen = true;
        m_choiceIndex = 0;
        return;
    }

    if (it.cycles) {
        CycleItem(it);
        AfterChange(it);
        if (it.liveTune) EnterStrip();
        return;
    }

    // A numeric picture setting: the first button opens the strip without
    // changing the value.
    if (it.liveTune) {
        EnterStrip();
        return;
    }

    if (it.onActivate) {
        // Copied before the call: a link rebuilds the list (destroying this
        // very row and its closure) while the action is still running.
        const std::function<void()> act = it.onActivate;
        const bool isLink = it.isLink;
        const MenuID group = it.saveGroup;
        act();
        if (!isLink) MarkDirty(group);
    }
}

// ---- STICK AXIS capture ----------------------------------------------------
// Samples every connected device's raw stick axes and triggers when it starts;
// the first one that then moves more than half its travel from where it was
// is the binding. Stick axes are bipolar and triggers 0..1, so a half-travel
// change is a deliberate push on either. Triggers are refused on an analog
// stick control (a 0..1 trigger would give only half the yoke's range).

void MenuManager::StartAxisCapture(int port, bool adStick) {
    m_capPort = port;
    m_capAdStick = adStick;
    m_capSettling = false;
    m_capBackArmed = false;
    m_capNote.clear();
    const int n = (std::max)(0, (std::min)(num_joysticks, (int)MAX_JOYSTICKS));
    for (int j = 0; j < MAX_JOYSTICKS; ++j) {
        m_capHave[j] = (j < n) && joystick_is_connected(j);
        for (int s = 0; s < MAX_JOYSTICK_STICKS; ++s)
            for (int a = 0; a < MAX_JOYSTICK_AXIS; ++a)
                m_capRaw[j][s][a] = (m_capHave[j] && s < joy[j].num_sticks) ? joy[j].stick[s].axis[a].raw : 0.0f;
        m_capTrig[j][0] = m_capHave[j] ? joy[j].trigger[0] : 0.0f;
        m_capTrig[j][1] = m_capHave[j] ? joy[j].trigger[1] : 0.0f;
    }
    m_capAxis = true;
    m_isPolling = true;
    m_pollingIsJoy = true;
    m_pollArmed = false;
    m_inputAssignmentHandler = nullptr;
}

void MenuManager::EndAxisCapture() {
    m_capAxis = false;
    m_capSettling = false;
    m_isPolling = false;
    m_wasPolling = false;
    m_inputAssignmentHandler = nullptr;
}

void MenuManager::PollAxisCapture() {
    const double now = MenuNowMs();

    // Pad B is not an axis, so it cancels here (the emulator masks it for the
    // menu while a capture runs; it must be seen released first, because the
    // press that opened the capture may still be down).
    bool padB = false;
    const int mi = osd_menu_joy_index();
    if (mi >= 0 && mi < MAX_JOYSTICKS) padB = joy[mi].button[1].b != 0;
    if (!padB) m_capBackArmed = true;
    const bool cancel = osd_key_pressed_memory(OSD_KEY_FAST_EXIT) ||
        osd_key_pressed_memory(OSD_KEY_CANCEL) || osd_key_pressed_memory(OSD_KEY_ESC) ||
        (padB && m_capBackArmed);

    const int n = (std::max)(0, (std::min)(num_joysticks, (int)MAX_JOYSTICKS));

    if (m_capSettling) {
        // Bound. Stay blocked until the pushed axis is back near where it
        // started, so the stick that was just moved cannot also act on the
        // menu (left/right on STICK AXIS returns it to AUTO).
        bool quiet = true;
        for (int j = 0; j < n && quiet; ++j) {
            if (!m_capHave[j] || !joystick_is_connected(j)) continue;
            for (int s = 0; s < joy[j].num_sticks && s < MAX_JOYSTICK_STICKS && quiet; ++s) {
                if (!joy[j].stick[s].has_raw) continue;
                for (int a = 0; a < joy[j].stick[s].num_axis && a < MAX_JOYSTICK_AXIS; ++a)
                    if (std::fabs(joy[j].stick[s].axis[a].raw - m_capRaw[j][s][a]) > 0.35f) { quiet = false; break; }
            }
            for (int t = 0; t < 2 && quiet; ++t)
                if (std::fabs(joy[j].trigger[t] - m_capTrig[j][t]) > 0.35f) quiet = false;
        }
        if (quiet || cancel || now - m_capSettleMs >= 2000.0)
            EndAxisCapture();
        return;
    }

    if (cancel || (now - m_pollStartMs) >= POLL_TIMEOUT_MS) {
        EndAxisCapture();
        return;
    }

    AnalogControlCfg* cfg = analog_control_cfg(m_capPort);
    if (!cfg) { EndAxisCapture(); return; }

    // Every stick axis and trigger of every connected device is a candidate; the one that moved
    // furthest from rest this frame (past the half-travel threshold) is the binding.
    struct CapCand { int j, kind, stick, axis, trig; };
    static CapCand cand[MAX_JOYSTICKS * (MAX_JOYSTICK_STICKS * MAX_JOYSTICK_AXIS + 2)];
    static float candChange[MAX_JOYSTICKS * (MAX_JOYSTICK_STICKS * MAX_JOYSTICK_AXIS + 2)];
    int nc = 0;
    for (int j = 0; j < n; ++j) {
        if (!m_capHave[j] || !joystick_is_connected(j)) continue;
        for (int s = 0; s < joy[j].num_sticks && s < MAX_JOYSTICK_STICKS; ++s) {
            if (!joy[j].stick[s].has_raw) continue;   // hats carry no analog value
            for (int a = 0; a < joy[j].stick[s].num_axis && a < MAX_JOYSTICK_AXIS; ++a) {
                cand[nc] = { j, 1, s, a, -1 };
                candChange[nc++] = std::fabs(joy[j].stick[s].axis[a].raw - m_capRaw[j][s][a]);
            }
        }
        if (!m_capAdStick) {
            for (int t = 0; t < 2 && t < joy[j].num_triggers; ++t) {
                cand[nc] = { j, 2, -1, -1, t };
                candChange[nc++] = std::fabs(joy[j].trigger[t] - m_capTrig[j][t]);
            }
        }
    }
    const int pick = analog_capture_pick(candChange, nc, 0.5f);
    if (pick >= 0) {
        const int j = cand[pick].j;
        const int kind = cand[pick].kind, stick = cand[pick].stick, axis = cand[pick].axis, trig = cand[pick].trig;

        const char* id = joystick_get_id(j);
        if (!id || !id[0] || std::strlen(id) >= sizeof(cfg->dev_id)) {
            m_capNote = "THIS DEVICE'S ID IS TOO LONG TO SAVE  -  NOT BOUND";
            m_capNoteUntilMs = now + 4000.0;
            EndAxisCapture();
            return;
        }
        cfg->kind = (uint8_t)kind;
        cfg->stick = (int8_t)stick;
        cfg->axis = (int8_t)axis;
        cfg->trigger = (int8_t)trig;
        std::memset(cfg->dev_id, 0, sizeof(cfg->dev_id));
        std::memcpy(cfg->dev_id, id, std::strlen(id));
        m_capSettling = true;
        m_capSettleMs = now;
        return;
    }
}

// ---- CALIBRATE capture -----------------------------------------------------
// Device page, stable ids only. Rest (let go), then Sweep (move to every stop),
// confirmed by a button of that device or the menu's select key. The learning
// is CalCapture (cal_capture.h); this part supplies the clock, the buttons and
// writes the result. It reads the backend values of joy[j] once per frame and
// adds no polling.

int MenuManager::FindRowByLabel(const char* label) const {
    for (size_t i = 0; i < m_items.size(); ++i)
        if (m_items[i].label == label) return (int)i;
    return -1;
}

void MenuManager::StartCalCapture(int j) {
    if (!DeviceLive(j)) return;
    const char* idp = joystick_get_settings_id(j);
    m_calId = idp ? idp : "";
    m_calJoy = j;
    m_calStatus.clear();
    m_calOfferDz = 0;
    cal_capture_begin(m_cal, joy[j]);
    m_calLastMs = MenuNowMs();
    m_calEarlyUntilMs = 0.0;
    m_calArmedA = m_calArmedB = m_calArmedSel = false;
    m_calBackArmed = false;
    m_calPrevA = m_calPrevB = m_calPrevSel = false;
    // Open the page first: TransitionTo runs StopModes, which clears every capture flag, so the
    // flags are raised only after it. The state the page builder reads (m_calJoy, m_cal) is set above.
    // This runs from a copy of the row's closure (Select copies it), so the rebuild is safe.
    TransitionTo(MenuID::Calibrate);
    m_calActive = true;
    m_isPolling = true;
    m_pollingIsJoy = true;
    m_pollArmed = false;
    m_wasPolling = false;    // PollInput stamps the timeout start on the next call
    m_inputAssignmentHandler = nullptr;
}

// Leaves the calibration page. Nothing is written here; ApplyCalResult has already run when the
// capture finished. showResult: carry the status / offer rows (set by ApplyCalResult) onto the
// device screen. The destination is that device's screen, or the DEVICES list when the device
// is no longer in its slot.
//
// The result survives the move like this: TransitionTo runs StopModes, which clears m_calStatus and
// m_calOfferDz, and the device page builder drops them unless m_calKeepStatus is set. So they are
// copied out first, TransitionTo builds the page, they are put back with m_calKeepStatus set, and
// one more rebuild shows them (the builder then clears the flag, as for the offer's own rebuild).
// Safe from the poll function: it is not inside any row's closure.
void MenuManager::EndCalCapture(bool showResult) {
    const std::string status = showResult ? m_calStatus : std::string();
    const int offer = showResult ? m_calOfferDz : 0;
    const int j = m_calJoy;
    const char* cur = (j >= 0 && j < MAX_JOYSTICKS) ? joystick_get_settings_id(j) : nullptr;
    const bool deviceHere = DeviceLive(j) && cur && m_calId == cur;

    // Whatever else happened (a page change already ran StopModes), the capture is over.
    m_calActive = false;
    m_isPolling = false;
    m_wasPolling = false;
    m_inputAssignmentHandler = nullptr;
    if (m_page != MenuID::Calibrate) return;

    if (!deviceHere) {
        m_devicePageJoy = -1;
        TransitionTo(MenuID::Devices);
        m_wasPolling = false;
        return;
    }
    m_devicePageJoy = j;
    m_deviceForGame = false;      // CALIBRATE is an ALL GAMES setting: back to that position
    TransitionTo(MenuID::DevicePage);
    m_calStatus = status;
    m_calOfferDz = offer;
    m_calKeepStatus = true;
    RebuildCurrentMenu();
    // Land on the offer, if there is one, else back on the CALIBRATE row.
    int row = (m_calOfferDz > 0) ? m_calOfferRow : FindRowByLabel("CALIBRATE");
    if (row < 0) row = 0;
    m_selectedIndex = row;
    m_scrollOffset = 0;
    m_wasPolling = false;
}

// Writes every ok axis and trigger, then sets the status row and, when a better
// dead zone was learned, the offer row. Failed axes keep their old entry.
void MenuManager::ApplyCalResult(int j) {
    const CalCaptureResult res = cal_capture_finish(m_cal);
    layset::Store& store = input_settings_store();
    const char* nm = joystick_get_display_name(j);
    int written = 0;
    for (int s = 0; s < m_cal.num_sticks; ++s)
        for (int a = 0; a < m_cal.num_axis[s]; ++a)
            if (res.axis[s][a].ok) {
                input_edit_set_cal(store, m_calId, nm, s, a, res.axis[s][a].cal);
                ++written;
            }
    for (int t = 0; t < m_cal.num_triggers; ++t)
        if (res.trigger[t].ok) {
            input_edit_set_trigger_cal(store, m_calId, nm, t, res.trigger[t].cal.min, res.trigger[t].cal.max);
            ++written;
        }

    m_calOfferDz = 0;
    if (written > 0) {
        input_settings_mark_dirty();
        input_settings_resolve_all();
        m_calStatus = "CALIBRATED " + std::to_string(written) + (written == 1 ? " AXIS" : " AXES");

        // Offer the learned dead zone when it is a change (and fits the bounds).
        ResolveOut base;
        if (res.suggested_deadzone > 0.0f && input_settings_device_base(j, &base)) {
            int n = input_percent(res.suggested_deadzone);
            int lo = 0, hi = 100;
            StickFieldBounds(base, IF_DEADZONE, &lo, &hi);
            n = (std::min)(n, hi);
            if (n > 0 && n != StickFieldPct(base, IF_DEADZONE))
                m_calOfferDz = n;
        }
    }
    else {
        m_calStatus = "NOT MOVED: KEPT OLD";
    }
}

void MenuManager::PollCalCapture() {
    const double now = MenuNowMs();
    const int j = m_calJoy;
    float dt = (float)((now - m_calLastMs) / 1000.0);
    m_calLastMs = now;
    dt = (std::max)(0.0f, (std::min)(dt, 0.1f));

    const char* cur = (j >= 0) ? joystick_get_settings_id(j) : nullptr;
    const bool connected = DeviceLive(j) && cur && m_calId == cur;

    // Menu pad B cancels, as in the axis capture (it must be seen released first:
    // the press that opened the menu page may still be down).
    bool padB = false;
    const int mi = osd_menu_joy_index();
    if (mi >= 0 && mi < MAX_JOYSTICKS) padB = joy[mi].button[1].b != 0;
    if (!padB) m_calBackArmed = true;
    const bool cancel = osd_key_pressed_memory(OSD_KEY_FAST_EXIT) ||
        osd_key_pressed_memory(OSD_KEY_CANCEL) || osd_key_pressed_memory(OSD_KEY_ESC) ||
        (padB && m_calBackArmed) || (now - m_pollStartMs) >= CAL_TIMEOUT_MS;

    // Only two buttons of the device mean anything here: button 0 (A) finishes, button 1 (B)
    // cancels. Every other one, the D-pad buttons included, is ignored. Each press must come after
    // the button was seen up since the page opened (the press that opened it may still be down).
    // The menu's select key also finishes; its level is read here because the emulator consumes
    // its edge before this runs (and ignores it while a capture is on).
    bool aEdge = false, bEdge = false;
    if (connected) {
        if (joy[j].num_buttons > 0) {
            const bool a = joy[j].button[0].b != 0;
            if (!a) m_calArmedA = true;
            aEdge = a && !m_calPrevA && m_calArmedA;
            m_calPrevA = a;
        }
        if (joy[j].num_buttons > 1) {
            const bool b = joy[j].button[1].b != 0;
            if (!b) m_calArmedB = true;
            bEdge = b && !m_calPrevB && m_calArmedB;
            m_calPrevB = b;
        }
    }
    const bool sel = osd_key_pressed(OSD_KEY_UI_SELECT) != 0;
    if (!sel) m_calArmedSel = true;
    const bool selEdge = sel && !m_calPrevSel && m_calArmedSel;
    m_calPrevSel = sel;

    const bool confirm = aEdge || selEdge;
    const bool cancelNow = cancel || bEdge;
    const bool wasSweep = m_cal.phase == CalPhase::Sweep;

    if (!connected) {
        cal_capture_feed(m_cal, joy[j >= 0 ? j : 0], dt, false, false, true);
    }
    else {
        cal_capture_feed(m_cal, joy[j], dt, true, false, cancelNow);
        // A finish press only ends the sweep once the stick has really moved (this frame's sample
        // is in already); too early it is refused and the instruction says so for a moment. A
        // press during the rest phase is ignored, and one on the frame the rest ended too.
        if (confirm && wasSweep && m_cal.phase == CalPhase::Sweep) {
            if (cal_capture_moved(m_cal))
                cal_capture_feed(m_cal, joy[j], 0.0f, true, true, false);
            else
                m_calEarlyUntilMs = now + CAL_EARLY_MS;
        }
    }

    if (m_cal.phase == CalPhase::Done) {
        ApplyCalResult(j);
        EndCalCapture(true);
    }
    else if (m_cal.phase == CalPhase::Cancelled) {
        EndCalCapture(false);
    }
    else if (m_page == MenuID::Calibrate && !m_items.empty()) {
        // The one instruction row follows the phase.
        m_items[0].label = CalInstruction();
    }
}

// ---- COUNTS PER TURN learn (mouse page) -----------------------------------
// Sums the signed X counts of the one mouse until the mouse's left button (pressed after having been
// released) or the select key finishes; the absolute net count is the spinner's counts per turn.
// A finish under MOUSE_CPT_MIN counts is refused. Same m_isPolling handling, cancel keys and
// timeout as the calibration capture above; the learn runs on its own page (MenuID::SpinnerLearn).

void MenuManager::StartMouseLearn(const std::string& path, const std::string& name) {
    const int mi = RawInput_FindMouseByPath(path.c_str());
    if (mi < 0) return;
    m_learnPath = path;
    m_learnName = name;
    m_learnSum = 0;
    m_learnArmed = false;
    m_learnSelArmed = false;
    m_learnBackArmed = false;
    m_learnPrevSel = false;
    m_learnPrevBtn = false;
    m_learnEarlyUntilMs = 0.0;
    int dx = 0, dy = 0;
    get_mouse_mickeys_ex(mi, &dx, &dy);    // drop the counts that piled up before the learn
    // Open the page first: TransitionTo runs StopModes, which clears every capture flag and the
    // old result row, so the flags are raised only after it. This runs from a copy of the row's
    // closure (Select copies it), so the rebuild is safe.
    TransitionTo(MenuID::SpinnerLearn);
    m_learnActive = true;
    m_isPolling = true;
    m_pollingIsJoy = true;
    m_pollArmed = false;
    m_wasPolling = false;    // PollInput stamps the timeout start on the next call
    m_inputAssignmentHandler = nullptr;
}

// Leaves the spinner learn page for the mouse page (or the list when the mouse is gone). Nothing is
// written here. showResult: the LEARNED n row (m_learnStatus, set by the poll) is carried onto the
// mouse page: TransitionTo's StopModes clears it and the builder drops it unless m_learnKeepStatus
// is set, so it is copied out, put back with the flag set, and one more rebuild shows it.
void MenuManager::EndMouseLearn(bool showResult) {
    const std::string status = showResult ? m_learnStatus : std::string();
    const std::string path = m_learnPath;
    m_learnActive = false;
    m_isPolling = false;
    m_wasPolling = false;
    m_inputAssignmentHandler = nullptr;
    if (m_page != MenuID::SpinnerLearn) return;   // a page change already ran StopModes

    if (path.empty() || RawInput_FindMouseByPath(path.c_str()) < 0) {
        m_mousePagePath.clear();
        TransitionTo(MenuID::Devices);
        m_wasPolling = false;
        return;
    }
    m_mousePagePath = path;
    TransitionTo(MenuID::MousePage);
    m_learnStatus = status;
    m_learnKeepStatus = true;
    RebuildCurrentMenu();
    int row = FindRowByLabel("COUNTS PER TURN");
    if (row < 0) row = 0;
    m_selectedIndex = row;
    m_scrollOffset = 0;
    m_wasPolling = false;
}

void MenuManager::PollMouseLearn() {
    const double now = MenuNowMs();
    const int mi = RawInput_FindMouseByPath(m_learnPath.c_str());
    if (mi < 0) {                       // the mouse went away: nothing is written
        EndMouseLearn(false);
        return;
    }

    // Menu pad B cancels (it must be seen released first), as do the cancel keys and the timeout.
    bool padB = false;
    const int pj = osd_menu_joy_index();
    if (pj >= 0 && pj < MAX_JOYSTICKS) padB = joy[pj].button[1].b != 0;
    if (!padB) m_learnBackArmed = true;
    const bool cancel = osd_key_pressed_memory(OSD_KEY_FAST_EXIT) ||
        osd_key_pressed_memory(OSD_KEY_CANCEL) || osd_key_pressed_memory(OSD_KEY_ESC) ||
        (padB && m_learnBackArmed) || (now - m_pollStartMs) >= CAL_TIMEOUT_MS;
    if (cancel) {
        EndMouseLearn(false);
        return;
    }

    int dx = 0, dy = 0;
    get_mouse_mickeys_ex(mi, &dx, &dy);
    m_learnSum += dx;

    // Finish: the mouse's left button (bit 0) going down, or the select key, each after having
    // been seen up since the page opened. Other buttons of the mouse are ignored.
    const bool btn = (RawInput_GetMouseButtons(mi) & 1) != 0;
    if (!btn) m_learnArmed = true;
    const bool btnEdge = btn && !m_learnPrevBtn && m_learnArmed;
    m_learnPrevBtn = btn;
    const bool sel = osd_key_pressed(OSD_KEY_UI_SELECT) != 0;
    if (!sel) m_learnSelArmed = true;
    const bool selEdge = sel && !m_learnPrevSel && m_learnSelArmed;
    m_learnPrevSel = sel;

    const int n = m_learnSum < 0 ? -m_learnSum : m_learnSum;
    if ((btnEdge || selEdge) && n < MOUSE_CPT_MIN) {
        // Refused: the spinner has not turned yet. The instruction says so for a moment.
        m_learnEarlyUntilMs = now + CAL_EARLY_MS;
    }
    else if (btnEdge || selEdge) {
        input_settings_set_mouse_cpt(m_learnPath.c_str(), m_learnName.c_str(), n);
        m_learnStatus = "LEARNED " + std::to_string(n);
        EndMouseLearn(true);
        return;
    }
    if (m_page == MenuID::SpinnerLearn && !m_items.empty())
        m_items[0].label = LearnInstruction();
}

void MenuManager::PollInput() {
    // Note the moment a capture starts; the rows that start one only set
    // m_isPolling.
    if (m_isPolling && !m_wasPolling)
        m_pollStartMs = MenuNowMs();
    m_wasPolling = m_isPolling;
    if (!m_isPolling) return;
    if (m_capAxis) {
        PollAxisCapture();
        return;
    }
    if (m_calActive) {
        PollCalCapture();
        return;
    }
    if (m_learnActive) {
        PollMouseLearn();
        return;
    }

    // ESC / cancel aborts the assignment; so does simply waiting, which is
    // the way out when there is no keyboard.
    if (osd_key_pressed_memory(OSD_KEY_FAST_EXIT) ||
        osd_key_pressed_memory(OSD_KEY_CANCEL)    ||
        osd_key_pressed_memory(OSD_KEY_ESC)       ||
        (MenuNowMs() - m_pollStartMs) >= POLL_TIMEOUT_MS)
    {
        m_isPolling = false;
        m_wasPolling = false;
        m_inputAssignmentHandler = nullptr;
        return;
    }

    int detectedCode = -1;

    if (m_pollingIsJoy) {
        int firstPressed = -1;
        // Every bindable code: the legacy 1-60 plus buttons 11-32 (61-148).
        // The "any button" codes are skipped -- a specific button is what
        // gets bound.
        for (int j = 1; j <= OSD_JOY_CODE_LAST; ++j) {
            JoyCodeInfo ci;
            if (!joy_code_decode(j, &ci) || ci.kind == JOYCODE_ANY) continue;
            if (osd_joy_pressed(j)) {
                firstPressed = j;
                break;
            }
        }
        // Arm on the first frame with nothing held; until then a held button
        // (the select press, or a button down when the menu was opened) is not
        // a binding.
        if (firstPressed < 0)
            m_pollArmed = true;
        else if (m_pollArmed)
            detectedCode = firstPressed;
    }
    else {
        int k = osd_read_key_immediate();
        if (k != OSD_KEY_NONE && k != OSD_KEY_PAUSE && k != OSD_KEY_ENTER) {
            detectedCode = k;
        }
    }

    if (detectedCode != -1) {
        if (m_inputAssignmentHandler) {
            m_inputAssignmentHandler(detectedCode);
        }
        m_isPolling = false;
        m_wasPolling = false;
        m_inputAssignmentHandler = nullptr;
    }
}







// ----------------------------------------------------------------------
// First-Run Notice
// ----------------------------------------------------------------------
// Drawn from video_loop() on top of everything else, so it lands over the
// GUI frontend or over a game started from the command line without either
// of them needing to know it exists. See menu.h for the contract.

namespace {

    const char* const NOTICE_BODY =
        "A.A.E. is built using M.A.M.E source code and information collected "
        "over the last two decades by the dedicated and hard working people "
        "that sacrificed their time and used their knowledge to create "
        "something truly special. Thank you to everyone who has contributed "
        "over the years especially the vector teams. Please see credit.txt for "
        "more information.";

    const char* const NOTICE_PROMPT = "PRESS ANY BUTTON";

    constexpr float NOTICE_SCALE      = 2.0f;
    constexpr float NOTICE_LINE_H     = 30.0f;
    constexpr float NOTICE_TEXT_W     = 720.0f;  // wrap width in VF units
    constexpr float NOTICE_PAD_X      = 40.0f;
    constexpr float NOTICE_PAD_TOP    = 34.0f;
    constexpr float NOTICE_PAD_BOTTOM = 22.0f;
    constexpr float NOTICE_CENTER_X   = 512.0f;  // VF space is always 1024x768
    constexpr float NOTICE_CENTER_Y   = 384.0f;

    // Greedy word wrap measured with the real proportional glyph widths, so
    // the panel is sized from what actually gets drawn rather than from a
    // character count. Built once on first use -- VF's font metrics come from
    // its constructor, so this is safe before the renderer is up.
    const std::vector<std::string>& NoticeLines() {
        static std::vector<std::string> lines;
        if (!lines.empty()) return lines;

        const std::string src(NOTICE_BODY);
        std::string cur;
        size_t i = 0;
        while (i < src.size()) {
            const size_t sp = src.find(' ', i);
            const std::string word = (sp == std::string::npos)
                ? src.substr(i)
                : src.substr(i, sp - i);
            i = (sp == std::string::npos) ? src.size() : sp + 1;
            if (word.empty()) continue;

            const std::string trial = cur.empty() ? word : cur + " " + word;
            if (!cur.empty() &&
                VF.GetStringPitch(trial.c_str(), NOTICE_SCALE, 0) > NOTICE_TEXT_W)
            {
                lines.push_back(cur);
                cur = word;
            }
            else {
                cur = trial;
            }
        }
        if (!cur.empty()) lines.push_back(cur);
        return lines;
    }

}  // namespace

// True while any key or any joystick fire button is physically down.
// key[] is the raw Allegro-style keystate both backends fill; only the
// aggregate JOYn_FIRE codes are polled so a drifting analog stick can
// never dismiss a panel on its own. Shared by the first-run notice and
// the controller guide (see menu.h).
int ui_any_input_down() {
    for (int k = 1; k <= AAEKEY_MAX; ++k) {
        if (key[k]) return 1;
    }
    return (osd_joy_pressed(OSD_JOY_FIRE)  || osd_joy_pressed(OSD_JOY2_FIRE) ||
            osd_joy_pressed(OSD_JOY3_FIRE) || osd_joy_pressed(OSD_JOY4_FIRE)) ? 1 : 0;
}

int first_run_notice_active() { return config.first_run ? 1 : 0; }

void do_the_first_run_notice() {
    if (!config.first_run) return;

    // ---- Dismissal ----
    // Arm only once nothing is held. A game started from a shell still has
    // the launching ENTER down on the first frame, and the GUI can reach
    // here with a button held; without this the panel would vanish before
    // it was ever readable.
    static bool s_armed = false;
    const bool anyDown = ui_any_input_down() != 0;

    if (!s_armed) {
        if (!anyDown) s_armed = true;
    }
    else if (anyDown) {
        config.first_run = 0;
        my_set_config_int("main", "first_run", 0, 0);  // path 0 = aae.ini
        LOG_INFO("First-run notice dismissed");
        return;
    }

    // ---- Layout ----
    const std::vector<std::string>& lines = NoticeLines();

    // Body lines, then a blank spacer, then the prompt.
    const int totalLines = (int)lines.size() + 2;

    const float blockH = (totalLines - 1) * NOTICE_LINE_H;
    const float firstY = NOTICE_CENTER_Y +
        ((blockH + NOTICE_PAD_BOTTOM - NOTICE_PAD_TOP) * 0.5f);

    const float panelTop    = firstY + NOTICE_PAD_TOP;
    const float panelBottom = firstY - blockH - NOTICE_PAD_BOTTOM;
    const float panelW      = NOTICE_TEXT_W + (NOTICE_PAD_X * 2.0f);
    const float panelH      = panelTop - panelBottom;

    const float textLeftX = NOTICE_CENTER_X - (NOTICE_TEXT_W * 0.5f);

    // ---- Draw ----
    // Same backdrop and outline as the menu.
    (void)panelH;
    menu_draw_panel(NOTICE_CENTER_X - panelW * 0.5f, panelBottom,
        NOTICE_CENTER_X + panelW * 0.5f, panelTop);

    float y = firstY;
    for (const std::string& line : lines) {
        VF.Print(textLeftX, (int)y, RGB_WHITE, NOTICE_SCALE, "%s", line.c_str());
        y -= NOTICE_LINE_H;
    }

    y -= NOTICE_LINE_H;  // blank spacer line
    VF.PrintCentered((int)y, RGB_YELLOW, NOTICE_SCALE, NOTICE_PROMPT);
}

// ----------------------------------------------------------------------
// Legacy Free-Function Interface
// ----------------------------------------------------------------------

int  get_menu_status()        { return MenuManager::Instance().GetStatus(); }
void set_menu_status(int on)  { MenuManager::Instance().SetStatus(on);      }
int  get_menu_level()         { return MenuManager::Instance().GetLevel();   }
void set_menu_level_top()     { MenuManager::Instance().SetLevelTop();       }
void menu_navigate_back()     { MenuManager::Instance().NavigateBack();      }
bool menu_is_polling()        { return MenuManager::Instance().IsPolling();  }
bool menu_mouse_page_open()   { return MenuManager::Instance().MousePageOpen(); }

void menu_change_tab(int dir) { MenuManager::Instance().ChangeTab(dir); }
bool menu_live_strip_active() { return MenuManager::Instance().StripActive(); }

// Ends a find-this-pad rumble when its time is up. do_the_menu only runs while the menu is
// showing, so this is called on its own, every frame, from the overlay stage (acommon.cpp):
// closing the menu mid-rumble cannot leave a pad running.
void menu_rumble_tick() { DeviceRumbleTick(); }

void do_the_menu() {
    // Service a pending key/joy assignment first. Called every frame, capture
    // or not: PollInput also notices the moment one starts, for its timeout.
    MenuManager::Instance().PollInput();
    MenuManager::Instance().CheckStickTestDevices();
    MenuManager::Instance().Draw();
}

void change_menu_level(int dir) {
    // dir != 0 means "go deeper" (was used to push submenu); 0 means "back".
    MenuManager::Instance().Navigate(dir ? 1 : -1);
}

void change_menu_item(int dir) {
    MenuManager::Instance().Adjust(dir ? 1 : -1);
}

void select_menu_item() {
    MenuManager::Instance().Select();
}

void set_points_lines() {
   // glLineWidth(config.linewidth);
   // glPointSize(config.pointsize);
}
