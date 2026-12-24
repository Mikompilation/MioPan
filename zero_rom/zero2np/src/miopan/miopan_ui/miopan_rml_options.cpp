#include "miopan_rml_options.h"
#include "miopan_rml_common.h"
#include "miopan_rmlui.h"
#include "miopan_ui.h"
#include "../io/miopan_input.h"
#include "../io/miopan_undub.h"
#include "../io/miopan_xbox_assets.h"
#include "../miopan_config.h"
#include "../rendering/miopan_renderer.h"
#include "iop_voice.h"

#include "../../outgame/option.h"
#include "../../system/eeiop/snd.h"
#include "../../system/pad/pad.h"

#include <RmlUi/Core.h>

#include <SDL3/SDL_dialog.h>
#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_log.h>
#include <SDL3/SDL_mouse.h>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_timer.h>
#include <SDL3/SDL_touch.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
constexpr const char *kDocumentPath = "resources/rml/options.rml";

/* How long switching vibration on buzzes the pad, as outgame/option.c does. */
constexpr int kVibrationTestFrames = 20;

/* UTF-8 for the step arrows either side of a value. */
constexpr const char *kArrowLeft = "\xE2\x80\xB9";
constexpr const char *kArrowRight = "\xE2\x80\xBA";

using Text = std::function<std::string()>;

enum class RowKind
{
    Heading,
    Choice,
    Slider,
    Action,
    /* One of the game's buttons or stick directions, with a cell for the
     * keyboard and mouse and one for the controller. */
    Binding,
};

/* A binding row's two cells. */
enum BindingCell
{
    kCellKeyboard = 0, /* the mouse's buttons and wheel too */
    kCellController = 1,
    kCellCount = 2,
};

struct Row
{
    RowKind kind = RowKind::Heading;
    std::string label;
    Text help;
    /* Greyed and passed over by the cursor while this says no. */
    std::function<bool()> enabled;
    /* A setting miopan_input owns, which has to arm the save itself. */
    bool input_setting = false;

    /* Choice: an index into names (or name_of / count_of when the choices
     * depend on the hardware or on another setting).  A heading's names title
     * its columns. */
    std::vector<std::string> names;
    std::function<std::string(int)> name_of;
    std::function<int()> count_of;
    std::function<int()> get;
    std::function<void(int)> set;

    /* Slider.  `step` is added -- or, logarithmic, multiplied. */
    std::function<float()> get_value;
    std::function<void(float)> set_value;
    float min = 0.0f;
    float max = 1.0f;
    float step = 0.05f;
    bool logarithmic = false;
    std::function<std::string(float)> format;

    /* Action.  action_text, when set, is shown in place of `action` and
     * follows whatever it reports. */
    std::string action;
    Text action_text;
    std::function<void()> run;

    /* Binding: one of miopan_input's buttons, or one way of one of its stick
     * axes (side -1 toward 0, +1 toward 255); the name it goes by outside its
     * section. */
    int bind_button = -1;
    int bind_stick = -1;
    int bind_side = 0;
    std::string full_label;

    /* Built elements, and what they show, so a refresh only touches what
     * changed. */
    Rml::Element *element = nullptr;
    Rml::Element *value = nullptr;
    Rml::Element *track = nullptr;
    Rml::Element *fill = nullptr;
    Rml::Element *cells[kCellCount] = {};
    std::string shown_value;
    float shown_fill = -1.0f;
    int shown_enabled = -1;
    std::string shown_cells[kCellCount];
    int shown_cell_state[kCellCount] = {-1, -1};

    bool Selectable() const
    {
        return kind != RowKind::Heading && IsEnabled();
    }
    bool IsEnabled() const
    {
        return !enabled || enabled();
    }
    int Count() const
    {
        return count_of ? count_of() : (int)names.size();
    }
    std::string NameOf(int index) const
    {
        if (name_of)
        {
            return name_of(index);
        }
        return index >= 0 && index < (int)names.size() ? names[index] : "";
    }
};

struct Page
{
    const char *id;
    const char *name;
    std::vector<Row> rows;
    Rml::Element *element = nullptr;
    Rml::Element *tab = nullptr;
    int selected = -1;
};

struct RowRef
{
    int page;
    int row;
};

class Listener final : public Rml::EventListener
{
public:
    void ProcessEvent(Rml::Event &event) override;
};

/* A binding cell waiting for its key, button or stick. */
struct Capture
{
    bool active = false;
    RowRef row = {-1, -1};
    int cell = kCellKeyboard;
};

/* The key, button or axis that ended a capture, kept from the menu until it
 * is let go: a MIOPAN_SRC_* kind and its code. */
struct Held
{
    int kind = MIOPAN_SRC_NONE;
    int code = 0;
    /* A wheel is never let go: the flick that was bound is over once nothing
     * has come from it until this time (SDL_GetTicks). */
    Uint64 until = 0;
};

/* Something a control answers to, and the control: a button (0..15) or a
 * stick direction (100 + stick * 2 + side), and its name. */
struct Use
{
    int owner;
    std::string label;
    MioPan_InputSource src;
};

struct OptionsState
{
    Rml::Context *context = nullptr;
    Rml::ElementDocument *document = nullptr;
    Rml::Element *tabs = nullptr;
    Rml::Element *pages_root = nullptr;
    Rml::Element *help = nullptr;
    Rml::Element *prompts = nullptr;
    std::vector<Page> pages;
    std::unordered_map<Rml::Element *, RowRef> row_of;
    int page = 0;
    int from = MIOPAN_RML_OPTIONS_FROM_OVERLAY;
    bool open = false;
    bool hidden = false;
    int request = MIOPAN_RML_OPTIONS_REQ_NONE;
    int vibration_frames = 0;
    RowRef dragging = {-1, -1};
    std::string shown_help;
    std::string shown_prompts;
    MioPanRmlCommon::ConfirmDialog confirm;
    Capture capture;
    Held held;
    /* Which cell of a binding row the cursor is on; up and down keep it. */
    int cell = kCellKeyboard;
    /* Every binding's sources this frame, to find the ones two controls
     * share, and the pad they are named for. */
    std::vector<Use> uses;
    SDL_GamepadType pad_type = SDL_GAMEPAD_TYPE_UNKNOWN;
};

OptionsState g_opt;
Listener g_listener;

/* ---------------------------------------------------------------------------
 *  Rows.
 * ------------------------------------------------------------------------ */

Text Fixed(const char *text)
{
    return [text] { return std::string(text); };
}

Row Heading(const char *label)
{
    Row row;
    row.kind = RowKind::Heading;
    row.label = label;
    return row;
}

Row Choice(const char *label, Text help, std::vector<std::string> names,
           std::function<int()> get, std::function<void(int)> set)
{
    Row row;
    row.kind = RowKind::Choice;
    row.label = label;
    row.help = std::move(help);
    row.names = std::move(names);
    row.get = std::move(get);
    row.set = std::move(set);
    return row;
}

Row Toggle(const char *label, Text help, std::function<bool()> get,
           std::function<void(bool)> set, const char *off = "Off",
           const char *on = "On")
{
    return Choice(label, std::move(help), {off, on},
                  [get] { return get() ? 1 : 0; },
                  [set](int value) { set(value != 0); });
}

Row Slider(const char *label, Text help, float min, float max, float step,
           std::function<float()> get, std::function<void(float)> set,
           std::function<std::string(float)> format)
{
    Row row;
    row.kind = RowKind::Slider;
    row.label = label;
    row.help = std::move(help);
    row.min = min;
    row.max = max;
    row.step = step;
    row.get_value = std::move(get);
    row.set_value = std::move(set);
    row.format = std::move(format);
    return row;
}

Row Action(const char *label, Text help, const char *action,
           std::function<void()> run)
{
    Row row;
    row.kind = RowKind::Action;
    row.label = label;
    row.help = std::move(help);
    row.action = action;
    row.run = std::move(run);
    return row;
}

Row &When(Row &&row, std::function<bool()> enabled)
{
    row.enabled = std::move(enabled);
    return row;
}

std::string Printf(const char *format, double value)
{
    char text[64];
    SDL_snprintf(text, sizeof(text), format, value);
    return text;
}

std::function<std::string(float)> Format(const char *format)
{
    return [format](float value) { return Printf(format, value); };
}

std::function<std::string(float)> Percent(float scale)
{
    return [scale](float value) {
        return Printf("%.0f%%", (double)(value * scale));
    };
}

/* ---------------------------------------------------------------------------
 *  The game's own options.
 *
 *  opt_wrk is what the game reads; optm is the option screen's working copy,
 *  which OptionEnd() writes back over opt_wrk whenever the two differ.  Every
 *  edit goes to both, so it is live at once and OptionEnd() has nothing to
 *  undo.  Sound output and volume reach the driver straight away, as they do
 *  from the original screen's pad handler.
 * ------------------------------------------------------------------------ */

void SetGameVibration(bool on)
{
    const bool was = opt_wrk.pad_vib != 0;
    opt_wrk.pad_vib = optm.pad_vib = on ? 1 : 0;
    /* Switching it on buzzes the pad, so the setting can be felt. */
    g_opt.vibration_frames = (on && !was) ? kVibrationTestFrames : 0;
}

void SetGameSoundOutput(int mono)
{
    opt_wrk.snd_output = optm.snd_output = (u_char)mono;
    if (mono != 0)
    {
        SndSetMono();
    }
    else
    {
        SndSetStereo();
    }
}

void SetGameVolume(float volume)
{
    const int value = std::clamp((int)std::lround(volume), 0, 0x100);
    opt_wrk.snd_volume = optm.snd_volume = value;
    SndSetGroupVolume(1, value);
    SndSetGroupVolume(0, value);
}

void RestoreGameDefaults()
{
    InitOptionSetup(&optm);
    const bool vibration_was = opt_wrk.pad_vib != 0;
    opt_wrk = optm;
    OptSoundSetupRef(&opt_wrk);
    miopan_config.game.minimap = 0;
    if (!vibration_was && opt_wrk.pad_vib != 0)
    {
        g_opt.vibration_frames = kVibrationTestFrames;
    }
}

Page GamePage()
{
    Page page{"game", "Game", {}};
    std::vector<Row> &rows = page.rows;

    rows.push_back(Toggle(
        "Use HD Fonts when available",
        Fixed("Use matching HD font textures when installed; otherwise use the original fonts."),
        [] { return miopan_config.renderer.hd_fonts != 0; },
        [](bool on) {
            miopan_config.renderer.hd_fonts = on ? 1 : 0;
            MioPan_ConfigSave();
        }));
    rows.push_back(Toggle(
        "Vibration", Fixed("Let the controller shake when the game calls for it."),
        [] { return opt_wrk.pad_vib != 0; }, SetGameVibration));
    rows.push_back(Toggle(
        "Subtitles", Fixed("Captions under the spoken lines of the movies."),
        [] { return opt_wrk.credits != 0; },
        [](bool on) { opt_wrk.credits = optm.credits = on ? 1 : 0; }));
    rows.push_back(Toggle(
        "Minimap",
        Fixed("A small map of the rooms around Mio in the corner of the "
              "screen. Rooms you have not been in are not on it."),
        [] { return miopan_config.game.minimap != 0; },
        [](bool on) { miopan_config.game.minimap = on ? 1 : 0; }));
    rows.push_back(Choice(
        "Sound", Fixed("Stereo, or both speakers carrying the same mix."),
        {"Stereo", "Mono"}, [] { return opt_wrk.snd_output != 0 ? 1 : 0; },
        SetGameSoundOutput));
    rows.push_back(Slider(
        "Volume", Fixed("The game's own level for music, voices and effects."),
        0.0f, 256.0f, 8.0f, [] { return (float)opt_wrk.snd_volume; },
        SetGameVolume, Percent(100.0f / 256.0f)));
    rows.push_back(Slider(
        "Brightness",
        Fixed("The game's brightness filter. Raise it until the darkest "
              "corners of a room just show."),
        16.0f, 144.0f, 4.0f, [] { return (float)opt_wrk.brightness; },
        [](float value) {
            opt_wrk.brightness = optm.brightness =
                std::clamp((int)std::lround(value), 0x10, 0x90);
        },
        [](float value) {
            return Printf("%.0f", (double)((value - 16.0f) / 4.0f + 1.0f));
        }));

    rows.push_back(Heading("Controls"));
    rows.push_back(Choice(
        "Movement",
        Fixed("Camera-relative: Mio heads where you push, as the camera sees "
              "it. Tank: left and right turn her and up walks forward."),
        {"Camera-relative", "Tank"},
        [] { return opt_wrk.move_operate != 0 ? 1 : 0; },
        [](int value) {
            opt_wrk.move_operate = optm.move_operate = (u_char)value;
        }));
    rows.push_back(Choice(
        "Viewfinder vertical", Fixed("Which way up and down turn the Camera Obscura."),
        {"Normal", "Inverted"}, [] { return opt_wrk.view_vertical != 0 ? 1 : 0; },
        [](int value) {
            opt_wrk.view_vertical = optm.view_vertical = (u_char)value;
        }));
    rows.push_back(Choice(
        "Viewfinder aim",
        Fixed("The stick that aims the Camera Obscura; the other one "
              "sidesteps."),
        {"Left stick", "Right stick"},
        [] { return opt_wrk.ana_replace != 0 ? 1 : 0; },
        [](int value) {
            opt_wrk.ana_replace = optm.ana_replace = (u_char)value;
        }));
    rows.push_back(Choice(
        "Button layout", Fixed("The game's three DUALSHOCK 2 button arrangements."),
        {"Type A", "Type B", "Type C"},
        [] { return std::clamp((int)opt_wrk.pad_type, 0, 2); },
        [](int value) { opt_wrk.pad_type = optm.pad_type = (u_char)value; }));

    rows.push_back(Heading(""));
    rows.push_back(Action(
        "Restore defaults", Fixed("Put every setting on this page back as it was."),
        "Restore", [] {
            g_opt.confirm.Open("Restore the game's default settings?", "",
                               RestoreGameDefaults);
        }));
    if (g_opt.from == MIOPAN_RML_OPTIONS_FROM_TITLE)
    {
        rows.push_back(Action(
            "Save to memory card",
            Fixed("Write these settings to the system file, so the game "
                  "starts with them."),
            "Save", [] { g_opt.request = MIOPAN_RML_OPTIONS_REQ_SAVE; }));
    }
    return page;
}

/* ---------------------------------------------------------------------------
 *  The port's settings -- the overlay's Settings menu.
 * ------------------------------------------------------------------------ */

bool HdrActive()
{
    return MioPan_RendererGetHdrActive() != 0;
}

void SetGrade(int which, float value)
{
    float grade[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    MioPan_RendererGetGrade(&grade[0], &grade[1], &grade[2], &grade[3]);
    grade[which] = value;
    MioPan_RendererSetGrade(grade[0], grade[1], grade[2], grade[3]);
}

float GetGrade(int which)
{
    float grade[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    MioPan_RendererGetGrade(&grade[0], &grade[1], &grade[2], &grade[3]);
    return grade[which];
}

std::string HdrHelp()
{
    float white = 0.0f;
    float peak = 0.0f;
    MioPan_RendererGetHdrDisplayInfo(&white, &peak);
    std::string text = HdrActive() ? "Presenting in HDR." : "Presenting in SDR.";
    if (white > 0.0f)
    {
        char note[96];
        SDL_snprintf(note, sizeof(note),
                     " The display reports SDR white at %.0f nits and a "
                     "%.0f nit peak.",
                     (double)white, (double)peak);
        text += note;
    }
    return text;
}

/* What the Graphics backend row steps through: Auto, every backend that
 * starts on this machine, and the one chosen even when it does not, so the
 * row never shows something other than what miopan.ini says. */
std::vector<int> GpuBackendChoices()
{
    std::vector<int> list{MIOPAN_GPU_BACKEND_AUTO};
    const int chosen = MioPan_RendererGetGpuBackend();
    for (int backend = MIOPAN_GPU_BACKEND_AUTO + 1;
         backend < MIOPAN_GPU_BACKEND_COUNT; backend++)
    {
        if (backend == chosen || MioPan_RendererGpuBackendAvailable(backend) != 0)
        {
            list.push_back(backend);
        }
    }
    return list;
}

std::string GpuBackendHelp()
{
    std::string text = "The graphics API the game is drawn with; Auto lets SDL "
                       "choose. Applies the next time MioPan starts. Running ";
    text += MioPan_RendererGpuBackendName(MioPan_RendererGetGpuBackendActive());
    text += MioPan_RendererGpuBackendRestartPending() != 0
                ? " now; restart to switch."
                : ".";
    return text;
}

bool Smoothing()
{
    return MioPan_RendererGetSmoothingMode() == MIOPAN_SMOOTHING_DISPLAY ||
           MioPan_RendererGetExtraPresents() != 0;
}

/* The one frame-rate choice the menu offers.  Unlocked presents once per
 * monitor refresh with the camera and the world blended between the game's
 * ticks; Original presents each tick once, as the PS2 did.  The separate
 * knobs stay in the menu bar's Frame smoothing menu. */
bool FramerateUnlocked()
{
    return Smoothing() && MioPan_RendererGetPresentInterpolation() != 0;
}

void SetFramerateUnlocked(bool unlocked)
{
    if (unlocked)
    {
        MioPan_RendererSetSmoothingMode(MIOPAN_SMOOTHING_DISPLAY);
        MioPan_RendererSetPresentInterpolation(1);
        MioPan_RendererSetGeometryInterpolation(1);
    }
    else
    {
        MioPan_RendererSetSmoothingMode(MIOPAN_SMOOTHING_FIELD);
        MioPan_RendererSetExtraPresents(0);
    }
}

Page DisplayPage()
{
    Page page{"display", "Display", {}};
    std::vector<Row> &rows = page.rows;

    rows.push_back(Choice(
        "Window", Fixed("A window on the desktop, or the whole screen. Alt+Enter "
                        "switches too."),
        {"Windowed", "Borderless fullscreen"},
        [] { return MioPan_RendererGetWindowMode(); },
        [](int mode) { MioPan_RendererSetWindowMode(mode); }));
    {
        static const int kModes[] = {MIOPAN_VSYNC_ON, MIOPAN_VSYNC_OFF,
                                     MIOPAN_VSYNC_MAILBOX};
        rows.push_back(Choice(
            "Vertical sync",
            Fixed("On never tears. Off never waits, and tears. Mailbox shows "
                  "the newest frame without either, where the driver has it."),
            {"On", "Off", "Mailbox"},
            [] {
                const int mode = MioPan_RendererGetVsync();
                for (int i = 0; i < 3; i++)
                {
                    if (kModes[i] == mode)
                    {
                        return i;
                    }
                }
                return 0;
            },
            [](int index) { MioPan_RendererSetVsync(kModes[index]); }));
    }
    rows.push_back(Choice(
        "Framerate",
        Fixed("Original keeps the PS2's frame rate. Unlocked draws a frame at "
              "every refresh of your monitor; the game itself still runs at "
              "its own speed."),
        {"Original", "Unlocked"}, [] { return FramerateUnlocked() ? 1 : 0; },
        [](int unlocked) { SetFramerateUnlocked(unlocked != 0); }));
    {
        Row backend = Choice("Graphics backend", GpuBackendHelp, {},
                             [] {
                                 const std::vector<int> list = GpuBackendChoices();
                                 const int chosen = MioPan_RendererGetGpuBackend();
                                 for (int i = 0; i < (int)list.size(); i++)
                                 {
                                     if (list[i] == chosen)
                                     {
                                         return i;
                                     }
                                 }
                                 return 0;
                             },
                             [](int index) {
                                 const std::vector<int> list = GpuBackendChoices();
                                 if (index >= 0 && index < (int)list.size())
                                 {
                                     MioPan_ConfigSetGpuBackend(list[index]);
                                 }
                             });
        backend.count_of = [] { return (int)GpuBackendChoices().size(); };
        backend.name_of = [](int index) -> std::string {
            const std::vector<int> list = GpuBackendChoices();
            if (index < 0 || index >= (int)list.size())
            {
                return "";
            }
            std::string name = MioPan_RendererGpuBackendName(list[index]);
            if (MioPan_RendererGpuBackendAvailable(list[index]) == 0)
            {
                name += " (unavailable)";
            }
            return name;
        };
        rows.push_back(std::move(backend));
    }
    rows.push_back(Choice(
        "Aspect ratio",
        Fixed("Auto fills the window and shows more of the world at the "
              "sides. Original keeps the PS2's 640x448 framing."),
        {"Auto", "Original (PS2)", "4:3", "16:9", "16:10", "Custom"},
        [] {
            int mode = MIOPAN_ASPECT_AUTO;
            MioPan_RendererGetAspectMode(&mode, nullptr);
            return mode;
        },
        [](int mode) {
            float custom = 16.0f / 9.0f;
            MioPan_RendererGetAspectMode(nullptr, &custom);
            MioPan_RendererSetAspectMode(mode, custom);
        }));
    rows.push_back(When(
        Slider("Custom ratio", Fixed("Width over height, for Custom."), 1.0f,
               3.0f, 0.05f,
               [] {
                   float custom = 16.0f / 9.0f;
                   MioPan_RendererGetAspectMode(nullptr, &custom);
                   return custom;
               },
               [](float ratio) {
                   MioPan_RendererSetAspectMode(MIOPAN_ASPECT_CUSTOM, ratio);
               },
               Format("%.2f : 1")),
        [] {
            int mode = MIOPAN_ASPECT_AUTO;
            MioPan_RendererGetAspectMode(&mode, nullptr);
            return mode == MIOPAN_ASPECT_CUSTOM;
        }));

    rows.push_back(Heading("Picture"));
    static const char *const kGradeNames[] = {"Brightness", "Contrast",
                                              "Gamma", "Saturation"};
    static const float kGradeRange[4][2] = {
        {0.25f, 2.0f}, {0.5f, 2.0f}, {0.5f, 2.5f}, {0.0f, 2.0f}};
    static const char *const kGradeHelp[] = {
        "Brightness of the finished picture, after the game's own filter.",
        "Spread between the darkest and lightest tones.",
        "Lifts or deepens the mid-tones without touching black or white.",
        "Strength of colour; 0 is black and white."};
    for (int i = 0; i < 4; i++)
    {
        rows.push_back(Slider(
            kGradeNames[i], Fixed(kGradeHelp[i]), kGradeRange[i][0],
            kGradeRange[i][1], 0.05f, [i] { return GetGrade(i); },
            [i](float value) { SetGrade(i, value); }, Format("%.2f")));
    }
    rows.push_back(Action(
        "Reset picture", Fixed("All four back to 1.00, which skips the pass."),
        "Reset", [] { MioPan_RendererSetGrade(1.0f, 1.0f, 1.0f, 1.0f); }));

    rows.push_back(Heading("HDR"));
    rows.push_back(Choice(
        "HDR output", HdrHelp, {"Off", "Auto", "scRGB", "HDR10"},
        [] { return MioPan_RendererGetHdrMode(); },
        [](int mode) { MioPan_RendererSetHdrMode(mode); }));
    rows.push_back(When(
        Choice("Paper white",
               Fixed("How bright the game's white is in HDR: the system's SDR "
                     "white, or a level of your own."),
               {"Follow system", "Manual"},
               [] { return MioPan_RendererGetHdrPaperWhite() > 0.0f ? 1 : 0; },
               [](int manual) {
                   float paper = 0.0f;
                   MioPan_RendererGetHdrEffective(&paper, nullptr);
                   MioPan_RendererSetHdrPaperWhite(
                       manual != 0 ? (paper > 0.0f ? paper : 200.0f) : 0.0f);
               }),
        HdrActive));
    rows.push_back(When(
        Slider("Paper white level", Fixed("Nits for the game's white."), 50.0f,
               1000.0f, 10.0f,
               [] {
                   float paper = 0.0f;
                   MioPan_RendererGetHdrEffective(&paper, nullptr);
                   return paper;
               },
               [](float nits) { MioPan_RendererSetHdrPaperWhite(nits); },
               Format("%.0f nits")),
        [] { return HdrActive() && MioPan_RendererGetHdrPaperWhite() > 0.0f; }));
    rows.push_back(When(
        Choice("Peak brightness",
               Fixed("The brightest the picture may go: what the display "
                     "reports, or a level of your own."),
               {"Follow display", "Manual"},
               [] { return MioPan_RendererGetHdrPeak() > 0.0f ? 1 : 0; },
               [](int manual) {
                   float peak = 0.0f;
                   MioPan_RendererGetHdrEffective(nullptr, &peak);
                   MioPan_RendererSetHdrPeak(
                       manual != 0 ? (peak > 0.0f ? peak : 1000.0f) : 0.0f);
               }),
        HdrActive));
    rows.push_back(When(
        Slider("Peak level", Fixed("Nits at the top of the range."), 100.0f,
               4000.0f, 50.0f,
               [] {
                   float peak = 0.0f;
                   MioPan_RendererGetHdrEffective(nullptr, &peak);
                   return peak;
               },
               [](float nits) { MioPan_RendererSetHdrPeak(nits); },
               Format("%.0f nits")),
        [] { return HdrActive() && MioPan_RendererGetHdrPeak() > 0.0f; }));
    rows.push_back(When(
        Slider("Highlight expansion",
               Fixed("Stretches the brightest tones into the HDR headroom. "
                     "0 invents nothing -- the faithful setting."),
               0.0f, 1.0f, 0.05f,
               [] {
                   float strength = 0.0f;
                   float knee = 0.0f;
                   MioPan_RendererGetHdrExpansion(&strength, &knee);
                   return strength;
               },
               [](float strength) {
                   float old_strength = 0.0f;
                   float knee = 0.0f;
                   MioPan_RendererGetHdrExpansion(&old_strength, &knee);
                   MioPan_RendererSetHdrExpansion(strength, knee);
               },
               Format("%.2f")),
        HdrActive));
    rows.push_back(When(
        Slider("Expansion knee", Fixed("Where in the range the stretch begins."),
               0.5f, 1.0f, 0.05f,
               [] {
                   float strength = 0.0f;
                   float knee = 0.0f;
                   MioPan_RendererGetHdrExpansion(&strength, &knee);
                   return knee;
               },
               [](float knee) {
                   float strength = 0.0f;
                   float old_knee = 0.0f;
                   MioPan_RendererGetHdrExpansion(&strength, &old_knee);
                   MioPan_RendererSetHdrExpansion(strength, knee);
               },
               Format("%.2f")),
        HdrActive));
    return page;
}

int Log2(int value)
{
    int bits = 0;
    while (value > 1)
    {
        value >>= 1;
        bits++;
    }
    return bits;
}

void GetFinder(int *enable, float values[4])
{
    MioPan_RendererGetFinderMask(enable, &values[0], &values[1], &values[2],
                                 &values[3]);
}

void SetFinderValue(int which, float value)
{
    int enable = 0;
    float values[4] = {};
    GetFinder(&enable, values);
    values[which] = value;
    MioPan_RendererSetFinderMask(enable, values[0], values[1], values[2],
                                 values[3]);
}

bool FinderOn()
{
    int enable = 0;
    float values[4] = {};
    GetFinder(&enable, values);
    return enable != 0;
}

Page GraphicsPage()
{
    Page page{"graphics", "Graphics", {}};
    std::vector<Row> &rows = page.rows;

    rows.push_back(Choice(
        "Render resolution",
        Fixed("Match the window, the PS2's own 640x448 times a scale, or the "
              "window times a scale."),
        {"Match window", "Native PS2", "Window scale"},
        [] {
            int mode = MIOPAN_RENDER_RES_MATCH_WINDOW;
            MioPan_RendererGetRenderResolution(&mode, nullptr);
            return mode;
        },
        [](int mode) {
            float scale = 1.0f;
            MioPan_RendererGetRenderResolution(nullptr, &scale);
            MioPan_RendererSetRenderResolution(mode, scale);
        }));
    rows.push_back(When(
        Slider("Resolution scale",
               [] {
                   int width = 0;
                   int height = 0;
                   MioPan_RendererGetRenderSize(&width, &height);
                   char text[96];
                   SDL_snprintf(text, sizeof(text),
                                "The multiplier for the mode above. The game "
                                "is drawn at %dx%d now.",
                                width, height);
                   return std::string(text);
               },
               0.25f, 4.0f, 0.25f,
               [] {
                   float scale = 1.0f;
                   MioPan_RendererGetRenderResolution(nullptr, &scale);
                   return scale;
               },
               [](float scale) {
                   int mode = MIOPAN_RENDER_RES_MATCH_WINDOW;
                   MioPan_RendererGetRenderResolution(&mode, nullptr);
                   MioPan_RendererSetRenderResolution(mode, scale);
               },
               Format("%.2fx")),
        [] {
            int mode = MIOPAN_RENDER_RES_MATCH_WINDOW;
            MioPan_RendererGetRenderResolution(&mode, nullptr);
            return mode != MIOPAN_RENDER_RES_MATCH_WINDOW;
        }));
    rows.push_back(Choice(
        "Upscaling", Fixed("How a smaller picture is enlarged to the window."),
        {"Sharp", "Smooth"}, [] { return MioPan_RendererGetUpscaleFilter(); },
        [](int filter) { MioPan_RendererSetUpscaleFilter(filter); }));
    rows.push_back(Toggle(
        "Smooth sprites",
        Fixed("Bilinear filtering on text, sprites and effects. Off samples "
              "them as the PS2 did."),
        [] { return MioPan_RendererGetSmooth2d() != 0; },
        [](bool on) { MioPan_RendererSetSmooth2d(on ? 1 : 0); }));
    {
        Row msaa = Choice(
            "Anti-aliasing",
            Fixed("Multisampling smooths the edges of the world. Costly in "
                  "scenes full of effects, and the depth read-back that "
                  "stops a ghost being shot through a wall is off with it."),
            {"Off", "2x", "4x", "8x"},
            [] { return Log2(MioPan_RendererGetMsaaSamples()); },
            [](int index) { MioPan_RendererSetMsaaSamples(1 << index); });
        msaa.count_of = [] {
            return std::clamp(Log2(MioPan_RendererGetMsaaMaxSamples()) + 1, 1, 4);
        };
        rows.push_back(std::move(msaa));
    }
    rows.push_back(Choice(
        "Anisotropic filtering (AF)",
        Fixed("Anisotropic filtering keeps floors sharp at grazing angles. "
              "Close to free."),
        {"Off", "2x", "4x", "8x", "16x"},
        [] { return std::clamp(Log2(MioPan_RendererGetAnisotropy()), 0, 4); },
        [](int index) { MioPan_RendererSetAnisotropy(1 << index); }));

    rows.push_back(Heading("Lighting and effects"));
    rows.push_back(Choice(
        "Lighting",
        Fixed("Vertex lights every vertex on the CPU, as the PS2 did. The "
              "per-pixel modes light spotlights, or everything, per pixel."),
        {"Vertex (PS2)", "Per-pixel spotlights", "Per-pixel, all lights"},
        [] { return MioPan_RendererGetLightingMode(); },
        [](int mode) { MioPan_RendererSetLightingMode(mode); }));
    rows.push_back(Choice(
        "Shadows", Fixed("Hard is the PS2's one-tap edge; soft averages it."),
        {"Hard (PS2)", "Soft"}, [] { return MioPan_RendererGetShadowFilter(); },
        [](int filter) { MioPan_RendererSetShadowFilter(filter); }));
    rows.push_back(Choice(
        "Film grain",
        Fixed("The grain over the picture: off, the PS2's sheet at its own "
              "size, or one grain per screen pixel."),
        {"Off", "PS2", "Native resolution"},
        [] { return MioPan_RendererGetFilmGrain(); },
        [](int mode) { MioPan_RendererSetFilmGrain(mode); }));

    rows.push_back(Heading("Viewfinder surround"));
    rows.push_back(Toggle(
        "Surround",
        Fixed("Treat the world beyond the PS2's 640x448 while the Camera "
              "Obscura is raised -- a port addition."),
        FinderOn, [](bool on) {
            int enable = 0;
            float values[4] = {};
            GetFinder(&enable, values);
            MioPan_RendererSetFinderMask(on ? 1 : 0, values[0], values[1],
                                         values[2], values[3]);
        }));
    static const char *const kFinderNames[] = {"Blur", "Darken", "Crimson",
                                               "Frame size"};
    static const char *const kFinderHelp[] = {
        "How far out of focus the surround falls.",
        "How dark it is; full with no blur is plain black.",
        "How much of the Camera Obscura's red it takes on.",
        "1.00 is the original frame; smaller covers part of the picture."};
    for (int i = 0; i < 4; i++)
    {
        const bool frame = i == 3;
        rows.push_back(When(
            Slider(kFinderNames[i], Fixed(kFinderHelp[i]),
                   frame ? 0.25f : 0.0f, frame ? 2.0f : 1.0f, 0.05f,
                   [i] {
                       int enable = 0;
                       float values[4] = {};
                       GetFinder(&enable, values);
                       return values[i];
                   },
                   [i](float value) { SetFinderValue(i, value); },
                   Format("%.2f")),
            FinderOn));
    }
    return page;
}

/* The device's channel count is read live: it changes when Windows (or the
 * player) moves the output to another device. */
std::string MixingHelp()
{
    std::string text =
        "Original is the game's own stereo mix, exactly as it always was. "
        "Surround puts 3D sounds where they are around you, centred sounds in "
        "the centre speaker and the room's echo behind you too.";

    const int channels = MioPan_VoiceGetDeviceChannels();
    if (channels > 0)
    {
        text += " Your audio output has " + std::to_string(channels) +
                (channels >= 6 ? " channels."
                               : " channels, so surround would be folded back "
                                 "into them.");
    }
    return text;
}

Page AudioPage()
{
    Page page{"audio", "Audio", {}};
    std::vector<Row> &rows = page.rows;

    rows.push_back(Slider(
        "Master volume",
        Fixed("Everything, movies included, on top of the game's own Volume "
              "on the Game page."),
        0.0f, 1.0f, 0.05f, [] { return MioPan_VoiceGetOutputVolume(); },
        [](float volume) { MioPan_VoiceSetOutputVolume(volume); },
        Percent(100.0f)));
    rows.push_back(Choice(
        "Mixing", MixingHelp, {"Original", "5.1 surround", "7.1 surround"},
        [] { return MioPan_VoiceGetMixing(); },
        [](int mode) { MioPan_VoiceSetMixing(mode); }));

    rows.push_back(Heading("In the background"));
    rows.push_back(Toggle(
        "Mute",
        Fixed("Silence the game while the window is minimised or another "
              "window has the focus."),
        [] { return MioPan_RendererGetMuteInBackground() != 0; },
        [](bool on) { MioPan_RendererSetMuteInBackground(on ? 1 : 0); }));
    rows.push_back(Toggle(
        "Pause",
        Fixed("Hold the whole game -- sound and movies too -- and carry on "
              "from the same frame when the window comes back."),
        [] { return MioPan_RendererGetPauseInBackground() != 0; },
        [](bool on) { MioPan_RendererSetPauseInBackground(on ? 1 : 0); }));
    return page;
}

Row InputChoice(const char *label, Text help, std::vector<std::string> names,
                std::function<int()> get, std::function<void(int)> set)
{
    Row row = Choice(label, std::move(help), std::move(names), std::move(get),
                     std::move(set));
    row.input_setting = true;
    return row;
}

Row InputToggle(const char *label, Text help, std::function<bool()> get,
                std::function<void(bool)> set)
{
    Row row = Toggle(label, std::move(help), std::move(get), std::move(set));
    row.input_setting = true;
    return row;
}

Row InputSlider(const char *label, Text help, float min, float max,
                std::function<float()> get, std::function<void(float)> set)
{
    /* Sensitivities span two orders of magnitude, so each step multiplies. */
    Row row = Slider(label, std::move(help), min, max, 1.1f, std::move(get),
                     std::move(set), Format("%.2fx"));
    row.logarithmic = true;
    row.input_setting = true;
    return row;
}

Row InputAction(const char *label, Text help, const char *action,
                std::function<void()> run)
{
    Row row = Action(label, std::move(help), action, std::move(run));
    row.input_setting = true;
    return row;
}

std::string GameSchemeName(int index, const char *game_label)
{
    if (index == 0)
    {
        return std::string("Game setting (") + game_label + ")";
    }
    return index == 1 ? "Camera-relative" : "Tank";
}

std::string GyroHelp()
{
    MioPan_InputGyroStatus status;
    MioPan_InputGetGyroStatus(&status);
    std::string text = "Aim the raised Camera Obscura by moving the "
                       "controller, alongside the stick. ";
    if (status.has_gamepad == 0)
    {
        text += "No controller is connected.";
    }
    else if (status.has_gyro == 0)
    {
        text += "This controller has no gyro.";
    }
    else if (status.active != 0 && status.calibration < 1.0f)
    {
        text += "Learning its drift: set it down and keep it still.";
    }
    else
    {
        text += "Its drift is learned whenever it lies still.";
    }
    return text;
}

Page ControlsPage()
{
    Page page{"controls", "Controls", {}};
    std::vector<Row> &rows = page.rows;

    Row stick = InputChoice(
        "Stick steering",
        Fixed("Overrides the game's Movement for the left stick alone. "
              "Whichever control is pushing steers."),
        {}, [] { return MioPan_InputGetStickMoveScheme(); },
        [](int scheme) { MioPan_InputSetStickMoveScheme(scheme); });
    stick.count_of = [] { return 3; };
    stick.name_of = [](int index) {
        return GameSchemeName(index, opt_wrk.move_operate != 0 ? "tank"
                                                               : "camera-relative");
    };
    rows.push_back(std::move(stick));

    Row dpad = InputChoice(
        "D-pad steering",
        Fixed("Overrides the game's Movement for the d-pad alone. In the "
              "game's camera-relative mode the d-pad does not walk."),
        {}, [] { return MioPan_InputGetDpadMoveScheme(); },
        [](int scheme) { MioPan_InputSetDpadMoveScheme(scheme); });
    dpad.count_of = [] { return 3; };
    dpad.name_of = [](int index) {
        return GameSchemeName(index, opt_wrk.move_operate != 0 ? "tank"
                                                               : "does not walk");
    };
    rows.push_back(std::move(dpad));

    Row aim = InputChoice(
        "Viewfinder sticks",
        Fixed("Overrides the game's Viewfinder aim: which stick aims and "
              "which sidesteps."),
        {}, [] { return MioPan_InputGetFinderAimStick(); },
        [](int stick_choice) { MioPan_InputSetFinderAimStick(stick_choice); });
    aim.count_of = [] { return 3; };
    aim.name_of = [](int index) -> std::string {
        if (index == 0)
        {
            return opt_wrk.ana_replace != 0 ? "Game setting (right aims)"
                                            : "Game setting (left aims)";
        }
        return index == 1 ? "Left aims" : "Right aims";
    };
    rows.push_back(std::move(aim));
    rows.push_back(When(
        InputAction("Reset steering", Fixed("All three back to the game's setting."),
                    "Reset", [] { MioPan_InputResetMoveSettings(); }),
        [] { return MioPan_InputMoveSettingsAreDefault() == 0; }));

    rows.push_back(Heading("Mouse"));
    rows.push_back(Choice(
        "Camera Obscura buttons",
        Fixed("Right raises the Camera Obscura, left takes the picture, middle "
              "is the power shot and the wheel changes film. Hold keeps it up "
              "while the right button is down; Toggle takes a click each way. "
              "A button set under Bindings does only what it is set to."),
        {"Off", "Hold", "Toggle"},
        [] { return miopan_config.game.finder_mouse; },
        [](int value) { miopan_config.game.finder_mouse = value; }));
    rows.push_back(InputToggle(
        "Mouse aiming",
        Fixed("The cursor is captured while the Camera Obscura is raised, or "
              "while walking in the first-person or over-the-shoulder view, and "
              "the mouse turns it."),
        [] { return MioPan_InputGetMouseLook() != 0; },
        [](bool on) { MioPan_InputSetMouseLook(on ? 1 : 0); }));
    const auto mouse_on = [] { return MioPan_InputGetMouseLook() != 0; };
    rows.push_back(When(
        InputSlider("Mouse sensitivity", Fixed("How far one movement turns the view."),
                    MIOPAN_MOUSE_SENSITIVITY_MIN, MIOPAN_MOUSE_SENSITIVITY_MAX,
                    [] { return MioPan_InputGetMouseSensitivity(); },
                    [](float value) { MioPan_InputSetMouseSensitivity(value); }),
        mouse_on));
    rows.push_back(When(
        InputToggle("Invert mouse X", Fixed("Swap left and right."),
                    [] { return MioPan_InputGetMouseInvertX() != 0; },
                    [](bool on) { MioPan_InputSetMouseInvertX(on ? 1 : 0); }),
        mouse_on));
    rows.push_back(When(
        InputToggle("Invert mouse Y", Fixed("Swap up and down."),
                    [] { return MioPan_InputGetMouseInvertY() != 0; },
                    [](bool on) { MioPan_InputSetMouseInvertY(on ? 1 : 0); }),
        mouse_on));
    rows.push_back(When(
        InputAction("Reset mouse", Fixed("Mouse aiming back to its defaults."),
                    "Reset", [] { MioPan_InputResetMouseSettings(); }),
        [] { return MioPan_InputMouseSettingsAreDefault() == 0; }));

    rows.push_back(Heading("Gyro"));
    rows.push_back(InputToggle("Gyro aiming", GyroHelp,
                               [] { return MioPan_InputGetGyroLook() != 0; },
                               [](bool on) { MioPan_InputSetGyroLook(on ? 1 : 0); }));
    const auto gyro_on = [] { return MioPan_InputGetGyroLook() != 0; };
    rows.push_back(When(
        InputSlider("Gyro sensitivity",
                    Fixed("1.00x turns the view as far as the controller turns."),
                    MIOPAN_GYRO_SENSITIVITY_MIN, MIOPAN_GYRO_SENSITIVITY_MAX,
                    [] { return MioPan_InputGetGyroSensitivity(); },
                    [](float value) { MioPan_InputSetGyroSensitivity(value); }),
        gyro_on));
    rows.push_back(When(
        InputChoice("Turn with",
                    Fixed("Yaw: point the controller left and right. Roll: tip "
                          "it sideways like a wheel."),
                    {"Yaw", "Roll"}, [] { return MioPan_InputGetGyroTurnAxis(); },
                    [](int axis) { MioPan_InputSetGyroTurnAxis(axis); }),
        gyro_on));
    rows.push_back(When(
        InputToggle("Invert gyro X", Fixed("Swap left and right."),
                    [] { return MioPan_InputGetGyroInvertX() != 0; },
                    [](bool on) { MioPan_InputSetGyroInvertX(on ? 1 : 0); }),
        gyro_on));
    rows.push_back(When(
        InputToggle("Invert gyro Y", Fixed("Swap up and down."),
                    [] { return MioPan_InputGetGyroInvertY() != 0; },
                    [](bool on) { MioPan_InputSetGyroInvertY(on ? 1 : 0); }),
        gyro_on));
    rows.push_back(When(
        Action("Recalibrate gyro",
               Fixed("Forget the learned drift; set the controller down and "
                     "keep it still to learn it again."),
               "Recalibrate", [] { MioPan_InputGyroRecalibrate(); }),
        gyro_on));
    rows.push_back(When(
        InputAction("Reset gyro", Fixed("Gyro aiming back to its defaults."),
                    "Reset", [] { MioPan_InputResetGyroSettings(); }),
        [] { return MioPan_InputGyroSettingsAreDefault() == 0; }));
    return page;
}

/* ---------------------------------------------------------------------------
 *  Bindings -- the overlay's Settings > Controls window, as rows.
 *
 *  The game's 16 buttons and its sticks' four axes are all it reads
 *  (io/miopan_input.h), so a binding changed here moves that control
 *  everywhere at once: play, the game's menus and its raw pad tests alike.
 *  A row is one of them, with a cell for the keyboard and mouse and one for
 *  the controller.  Choosing a cell waits for the key, the mouse button or
 *  wheel, the pad's button or trigger, or the stick, taken from the raw events
 *  (TakeEvent) before the backend makes menu keys of them.  Escape gives up and Backspace leaves the cell unbound,
 *  as in the overlay; Delete or Square on a cell clears it too.  A source two
 *  controls answer to is allowed -- both fire -- and is pointed out, because
 *  it is almost always a mistake.  The menus' own keys and buttons do not go
 *  through the bindings, so no binding can lock the player out of them.
 * ------------------------------------------------------------------------ */

/* Half a stick's or a trigger's travel before a push counts as the one being
 * waited for, so a stick resting off-centre or a trigger brushed on the way
 * to a button does not bind itself; and where it counts as let go. */
constexpr int kCaptureTravel = 16000;
constexpr int kReleaseTravel = 8000;
/* The threshold the input layer gives an axis source by default
 * (MIOPAN_TRIGGER_THRESHOLD), so the settings file need not spell it out. */
constexpr int kAxisThreshold = 8000;
constexpr int kMaxRampFrames = 30;
/* How long after its last notch a bound flick of the wheel counts as over. */
constexpr Uint64 kWheelRestMs = 250;

/* What an unbound cell shows: an em dash. */
constexpr const char *kUnbound = "\xE2\x80\x94";

/* The game's buttons, by miopan_input's index, as the DUALSHOCK names them. */
const char *const kButtonNames[MIOPAN_PAD_BUTTON_COUNT] = {
    "D-pad up", "D-pad down", "D-pad left", "D-pad right",
    "Triangle", "Cross",      "Square",     "Circle",
    "L1",       "L2",         "R1",         "R2",
    "START",    "SELECT",     "L3",         "R3",
};

/* ---- names --------------------------------------------------------------- */

enum class Lettering
{
    DualShock,
    Xbox,
    Nintendo,
};

/* No pad open is the game's own DUALSHOCK. */
Lettering PadLettering()
{
    switch (g_opt.pad_type)
    {
    case SDL_GAMEPAD_TYPE_UNKNOWN:
    case SDL_GAMEPAD_TYPE_PS3:
    case SDL_GAMEPAD_TYPE_PS4:
    case SDL_GAMEPAD_TYPE_PS5: return Lettering::DualShock;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR: return Lettering::Nintendo;
    default: return Lettering::Xbox;
    }
}

const char *Lettered(const char *dualshock, const char *xbox, const char *nintendo)
{
    switch (PadLettering())
    {
    case Lettering::Xbox: return xbox;
    case Lettering::Nintendo: return nintendo;
    default: return dualshock;
    }
}

/* The key on the player's own layout -- a scancode is a place on the
 * keyboard, and the binding stays there whatever the layout prints on it. */
std::string KeyText(int scancode)
{
    const SDL_Keycode key =
        SDL_GetKeyFromScancode((SDL_Scancode)scancode, SDL_KMOD_NONE, false);
    std::string name = key != SDLK_UNKNOWN ? SDL_GetKeyName(key) : "";
    if (name.empty())
    {
        const char *code_name = SDL_GetScancodeName((SDL_Scancode)scancode);
        name = code_name != nullptr ? code_name : "";
    }
    return name.empty() ? "Key " + std::to_string(scancode) : name;
}

/* A pad button as the pad in use letters it. */
std::string PadButtonText(int button)
{
    const SDL_GamepadType type = g_opt.pad_type;
    switch (button)
    {
    case SDL_GAMEPAD_BUTTON_SOUTH:
    case SDL_GAMEPAD_BUTTON_EAST:
    case SDL_GAMEPAD_BUTTON_WEST:
    case SDL_GAMEPAD_BUTTON_NORTH:
        return MioPanRml::PadButtonName((SDL_GamepadButton)button);
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return Lettered("L1", "LB", "L");
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return Lettered("R1", "RB", "R");
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: return Lettered("L3", "LS", "LS");
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return Lettered("R3", "RS", "RS");
    case SDL_GAMEPAD_BUTTON_START:
        if (type == SDL_GAMEPAD_TYPE_PS4 || type == SDL_GAMEPAD_TYPE_PS5)
        {
            return "Options";
        }
        return Lettered("START", "Menu", "+");
    case SDL_GAMEPAD_BUTTON_BACK:
        if (type == SDL_GAMEPAD_TYPE_PS4)
        {
            return "Share";
        }
        if (type == SDL_GAMEPAD_TYPE_PS5)
        {
            return "Create";
        }
        return Lettered("SELECT", "View", "-");
    case SDL_GAMEPAD_BUTTON_GUIDE: return Lettered("PS button", "Guide", "Home");
    case SDL_GAMEPAD_BUTTON_MISC1: return Lettered("Mute", "Share", "Capture");
    case SDL_GAMEPAD_BUTTON_TOUCHPAD: return "Touchpad";
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return "D-pad up";
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return "D-pad down";
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return "D-pad left";
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return "D-pad right";
    /* The Elite's P1 to P4. */
    case SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1: return "P1";
    case SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2: return "P2";
    case SDL_GAMEPAD_BUTTON_LEFT_PADDLE1: return "P3";
    case SDL_GAMEPAD_BUTTON_LEFT_PADDLE2: return "P4";
    default:
    {
        const char *name = SDL_GetGamepadStringForButton((SDL_GamepadButton)button);
        return name != nullptr ? name : "Button " + std::to_string(button);
    }
    }
}

/* One way of a stick, or a trigger. */
std::string PadAxisText(int axis, int dir)
{
    const bool back = dir < 0;
    switch (axis)
    {
    case SDL_GAMEPAD_AXIS_LEFTX: return back ? "Left stick left" : "Left stick right";
    case SDL_GAMEPAD_AXIS_LEFTY: return back ? "Left stick up" : "Left stick down";
    case SDL_GAMEPAD_AXIS_RIGHTX: return back ? "Right stick left" : "Right stick right";
    case SDL_GAMEPAD_AXIS_RIGHTY: return back ? "Right stick up" : "Right stick down";
    case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: return Lettered("L2", "LT", "ZL");
    case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: return Lettered("R2", "RT", "ZR");
    default:
    {
        const char *name = SDL_GetGamepadStringForAxis((SDL_GamepadAxis)axis);
        return (name != nullptr ? std::string(name) : "Axis " + std::to_string(axis)) +
               (back ? " -" : " +");
    }
    }
}

std::string MouseButtonText(int button)
{
    switch (button)
    {
    case SDL_BUTTON_LEFT: return "Left click";
    case SDL_BUTTON_RIGHT: return "Right click";
    case SDL_BUTTON_MIDDLE: return "Middle click";
    default: return "Mouse " + std::to_string(button);
    }
}

std::string MouseWheelText(int direction)
{
    switch (direction)
    {
    case MIOPAN_WHEEL_UP: return "Wheel up";
    case MIOPAN_WHEEL_DOWN: return "Wheel down";
    case MIOPAN_WHEEL_LEFT: return "Wheel left";
    default: return "Wheel right";
    }
}

std::string SourceText(const MioPan_InputSource &src)
{
    switch (src.kind)
    {
    case MIOPAN_SRC_KEY: return KeyText(src.code);
    case MIOPAN_SRC_PAD_BUTTON: return PadButtonText(src.code);
    case MIOPAN_SRC_PAD_AXIS: return PadAxisText(src.code, src.dir);
    case MIOPAN_SRC_MOUSE_BUTTON: return MouseButtonText(src.code);
    case MIOPAN_SRC_MOUSE_WHEEL: return MouseWheelText(src.code);
    default: return "";
    }
}

/* ---- what a cell holds --------------------------------------------------- */

bool IsKeyboard(const MioPan_InputSource &src)
{
    return src.kind == MIOPAN_SRC_KEY || src.kind == MIOPAN_SRC_MOUSE_BUTTON ||
           src.kind == MIOPAN_SRC_MOUSE_WHEEL;
}

bool IsController(const MioPan_InputSource &src)
{
    return src.kind == MIOPAN_SRC_PAD_BUTTON || src.kind == MIOPAN_SRC_PAD_AXIS;
}

bool InCell(const MioPan_InputSource &src, int cell)
{
    return cell == kCellKeyboard ? IsKeyboard(src) : IsController(src);
}

bool IsStick(const Row &row)
{
    return row.bind_stick >= 0;
}

/* The half of a stick's analog axis that pushes it toward `side`: the axis
 * is read through the binding's sign (MioPan_InputStickValue). */
MioPan_InputSource AnalogHalf(const MioPan_InputSource &analog, int side)
{
    MioPan_InputSource half = analog;
    half.dir = side * (analog.dir < 0 ? -1 : 1);
    return half;
}

/* A stick direction's keyboard cell is its digital source when that is a key
 * or the mouse's; its controller cell is its half of the analog axis, and the digital
 * source when that is a pad's. */
std::vector<MioPan_InputSource> CellSources(const Row &row, int cell)
{
    std::vector<MioPan_InputSource> sources;
    if (!IsStick(row))
    {
        MioPan_InputButtonBinding binding;
        if (MioPan_InputGetButtonBinding(row.bind_button, &binding))
        {
            for (const MioPan_InputSource &src : binding.src)
            {
                if (InCell(src, cell))
                {
                    sources.push_back(src);
                }
            }
        }
        return sources;
    }

    MioPan_InputStickBinding binding;
    if (MioPan_InputGetStickBinding(row.bind_stick, &binding))
    {
        if (cell == kCellController && binding.analog.kind == MIOPAN_SRC_PAD_AXIS)
        {
            sources.push_back(AnalogHalf(binding.analog, row.bind_side));
        }
        const MioPan_InputSource &digital =
            row.bind_side < 0 ? binding.neg : binding.pos;
        if (InCell(digital, cell))
        {
            sources.push_back(digital);
        }
    }
    return sources;
}

/* What the cell shows, as RML: each source in a run of its own, so its name
 * is translated as it is.  Empty when nothing is bound. */
std::string CellRml(const Row &row, int cell)
{
    std::string rml;
    for (const MioPan_InputSource &src : CellSources(row, cell))
    {
        if (!rml.empty())
        {
            rml += " / ";
        }
        rml += "<span>" + MioPanRmlCommon::Escape(SourceText(src)) + "</span>";
    }
    return rml;
}

int OwnerOf(const Row &row)
{
    return IsStick(row) ? 100 + row.bind_stick * 2 + (row.bind_side > 0 ? 1 : 0)
                        : row.bind_button;
}

bool SameSource(const MioPan_InputSource &a, const MioPan_InputSource &b)
{
    return a.kind != MIOPAN_SRC_NONE && a.kind == b.kind && a.code == b.code &&
           (a.kind != MIOPAN_SRC_PAD_AXIS || (a.dir < 0) == (b.dir < 0));
}

/* What every binding row answers to, gathered once a frame, and the pad the
 * names are for. */
void RefreshBindingState()
{
    g_opt.pad_type = MioPanRml::PadType();
    g_opt.uses.clear();
    for (const Page &page : g_opt.pages)
    {
        for (const Row &row : page.rows)
        {
            if (row.kind != RowKind::Binding)
            {
                continue;
            }
            for (int cell = 0; cell < kCellCount; cell++)
            {
                for (const MioPan_InputSource &src : CellSources(row, cell))
                {
                    g_opt.uses.push_back({OwnerOf(row), row.full_label, src});
                }
            }
        }
    }
}

/* A source in this cell that another control answers to as well: false, or
 * true with the source's name and the other control's. */
bool FindShared(const Row &row, int cell, std::string *source, std::string *other)
{
    const int owner = OwnerOf(row);
    for (const MioPan_InputSource &src : CellSources(row, cell))
    {
        for (const Use &use : g_opt.uses)
        {
            if (use.owner != owner && SameSource(use.src, src))
            {
                if (source != nullptr)
                {
                    *source = SourceText(src);
                }
                if (other != nullptr)
                {
                    *other = use.label;
                }
                return true;
            }
        }
    }
    return false;
}

/* ---- changing a cell ----------------------------------------------------- */

/* `src` in place of what the cell holds, or null to leave it unbound. */
void SetCell(const Row &row, int cell, const MioPan_InputSource *src)
{
    if (!IsStick(row))
    {
        MioPan_InputButtonBinding binding;
        if (!MioPan_InputGetButtonBinding(row.bind_button, &binding))
        {
            return;
        }
        /* The new source takes the first slot the cell's old ones had, so a
         * key put back where it was leaves the binding as it was. */
        int slot = -1;
        for (int s = 0; s < MIOPAN_INPUT_MAX_SOURCES; s++)
        {
            if (InCell(binding.src[s], cell))
            {
                if (slot < 0)
                {
                    slot = s;
                }
                binding.src[s] = MioPan_InputSource{};
            }
        }
        if (src != nullptr)
        {
            for (int s = 0; slot < 0 && s < MIOPAN_INPUT_MAX_SOURCES; s++)
            {
                if (binding.src[s].kind == MIOPAN_SRC_NONE)
                {
                    slot = s;
                }
            }
            /* Every slot the other device's: the last one gives way. */
            binding.src[slot >= 0 ? slot : MIOPAN_INPUT_MAX_SOURCES - 1] = *src;
        }
        MioPan_InputSetButtonBinding(row.bind_button, &binding);
    }
    else
    {
        MioPan_InputStickBinding binding;
        if (!MioPan_InputGetStickBinding(row.bind_stick, &binding))
        {
            return;
        }
        MioPan_InputSource &digital = row.bind_side < 0 ? binding.neg : binding.pos;
        if (cell == kCellKeyboard)
        {
            if (src != nullptr)
            {
                digital = *src;
            }
            else if (IsKeyboard(digital))
            {
                digital = MioPan_InputSource{};
            }
        }
        else
        {
            binding.analog = src != nullptr ? *src : MioPan_InputSource{};
            if (src == nullptr && IsController(digital))
            {
                digital = MioPan_InputSource{};
            }
        }
        MioPan_InputSetStickBinding(row.bind_stick, &binding);
    }
    /* miopan_input owns the bindings, so the save has to be told. */
    MioPanUi::NoteSettingsChanged();
}

void ClearCell(const Row &row, int cell)
{
    SetCell(row, cell, nullptr);
    MioPanRmlCommon::PlayCancel();
}

bool HasAncestorClass(Rml::Element *element, const char *name, Rml::Element **found)
{
    for (; element != nullptr; element = element->GetParentNode())
    {
        if (element->IsClassSet(name))
        {
            if (found != nullptr)
            {
                *found = element;
            }
            return true;
        }
    }
    return false;
}

/* ---- waiting for the key, the button or the stick ------------------------ */

Row *CaptureRow()
{
    const RowRef ref = g_opt.capture.row;
    if (!g_opt.capture.active || ref.page < 0 || ref.page >= (int)g_opt.pages.size() ||
        ref.row < 0 || ref.row >= (int)g_opt.pages[ref.page].rows.size())
    {
        return nullptr;
    }
    return &g_opt.pages[ref.page].rows[ref.row];
}

bool Capturing(const Row &row, int cell)
{
    return CaptureRow() == &row && g_opt.capture.cell == cell;
}

void BeginCapture(const Row &row, int cell)
{
    const auto found = g_opt.row_of.find(row.element);
    if (found == g_opt.row_of.end())
    {
        return;
    }
    g_opt.cell = cell;
    g_opt.capture.active = true;
    g_opt.capture.row = found->second;
    g_opt.capture.cell = cell;
    g_opt.held = Held();
    /* From here the raw events are the capture's, so nothing the pad was
     * holding may go on repeating. */
    MioPanRml::ForgetHeldInput();
    MioPanRmlCommon::PlayDecide();
}

void CancelCapture()
{
    g_opt.capture = Capture();
}

/* The capture is over -- bound, cleared or given up -- and the press that
 * ended it stays away from the menu until it is let go. */
void EndCapture(int held_kind, int held_code)
{
    g_opt.capture = Capture();
    g_opt.held.kind = held_kind;
    g_opt.held.code = held_code;
    g_opt.held.until = SDL_GetTicks() + kWheelRestMs;
}

void Bind(const Row &row, int cell, const MioPan_InputSource &src)
{
    SetCell(row, cell, &src);
    MioPanRmlCommon::PlayDecide();
}

/* The pointer is on one of the prompts, which stay buttons while a cell waits:
 * the mouse's way to give up, or to leave the cell unbound. */
bool PointerOnPrompt()
{
    Rml::Element *element =
        g_opt.context != nullptr ? g_opt.context->GetHoverElement() : nullptr;
    return HasAncestorClass(element, "prompt", nullptr);
}

/* The way a wheel event turns, or 0 for less than half a notch -- a
 * touchpad's drift.  The finger's direction rather than the content's, as
 * miopan_input reads it. */
int WheelDirection(const SDL_MouseWheelEvent &wheel)
{
    const float sign = wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -1.0f : 1.0f;
    const float x = wheel.x * sign;
    const float y = wheel.y * sign;
    if (std::fabs(y) >= std::fabs(x) && std::fabs(y) >= 0.5f)
    {
        return y > 0.0f ? MIOPAN_WHEEL_UP : MIOPAN_WHEEL_DOWN;
    }
    if (std::fabs(x) >= 0.5f)
    {
        return x > 0.0f ? MIOPAN_WHEEL_RIGHT : MIOPAN_WHEEL_LEFT;
    }
    return 0;
}

bool TakeCaptureEvent(const SDL_Event &event)
{
    Row *row = CaptureRow();
    if (row == nullptr)
    {
        CancelCapture();
        return false;
    }
    const int cell = g_opt.capture.cell;

    switch (event.type)
    {
    case SDL_EVENT_KEY_DOWN:
    {
        if (event.key.repeat)
        {
            return true;
        }
        const int code = (int)event.key.scancode;
        if (event.key.scancode == SDL_SCANCODE_BACKSPACE)
        {
            ClearCell(*row, cell);
        }
        else if (event.key.scancode == SDL_SCANCODE_ESCAPE || cell != kCellKeyboard)
        {
            /* Escape, or any key where a controller's input is wanted. */
            MioPanRmlCommon::PlayCancel();
        }
        else
        {
            Bind(*row, cell, MioPan_InputSource{MIOPAN_SRC_KEY, code, 0, 0});
        }
        EndCapture(MIOPAN_SRC_KEY, code);
        return true;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    {
        /* Any button binds, the left one too, except on the prompts.  Where a
         * controller's input is wanted -- and for a finger -- a click is the
         * menu's, and gives up (HandlePointer). */
        const int button = event.button.button;
        if (cell != kCellKeyboard || event.button.which == SDL_TOUCH_MOUSEID ||
            (button == SDL_BUTTON_LEFT && PointerOnPrompt()))
        {
            return false;
        }
        Bind(*row, cell, MioPan_InputSource{MIOPAN_SRC_MOUSE_BUTTON, button, 0, 0});
        EndCapture(MIOPAN_SRC_MOUSE_BUTTON, button);
        return true;
    }
    case SDL_EVENT_MOUSE_WHEEL:
    {
        const int direction = WheelDirection(event.wheel);
        if (cell == kCellKeyboard && direction != 0 &&
            event.wheel.which != SDL_TOUCH_MOUSEID)
        {
            Bind(*row, cell,
                 MioPan_InputSource{MIOPAN_SRC_MOUSE_WHEEL, direction, 0, 0});
            EndCapture(MIOPAN_SRC_MOUSE_WHEEL, direction);
        }
        return true;
    }
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    {
        const int button = event.gbutton.button;
        /* A button is the way out of waiting for a key or a stick -- a pad
         * user who wandered into one has no Escape. */
        if (cell == kCellKeyboard || IsStick(*row))
        {
            MioPanRmlCommon::PlayCancel();
        }
        else
        {
            Bind(*row, cell, MioPan_InputSource{MIOPAN_SRC_PAD_BUTTON, button, 0, 0});
        }
        EndCapture(MIOPAN_SRC_PAD_BUTTON, button);
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
    {
        const int axis = event.gaxis.axis;
        const int value = event.gaxis.value;
        const bool trigger = axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER ||
                             axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
        if (cell == kCellKeyboard || (IsStick(*row) && trigger) ||
            (value > -kCaptureTravel && value < kCaptureTravel))
        {
            return true;
        }
        const int sign = value < 0 ? -1 : 1;
        /* A stick direction takes the axis read so that the way it was pushed
         * is this direction; the other way follows. */
        const int dir = IsStick(*row) ? row->bind_side * sign : sign;
        Bind(*row, cell, MioPan_InputSource{MIOPAN_SRC_PAD_AXIS, axis, dir, kAxisThreshold});
        EndCapture(MIOPAN_SRC_PAD_AXIS, axis);
        return true;
    }
    case SDL_EVENT_KEY_UP:
    case SDL_EVENT_TEXT_INPUT:
    case SDL_EVENT_GAMEPAD_BUTTON_UP:
        return true;
    default:
        return false;
    }
}

bool TakeHeldEvent(const SDL_Event &event)
{
    Held &held = g_opt.held;
    switch (held.kind)
    {
    case MIOPAN_SRC_KEY:
        if ((event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) &&
            (int)event.key.scancode == held.code)
        {
            if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat)
            {
                held = Held(); /* pressed again: the menu's */
                return false;
            }
            if (event.type == SDL_EVENT_KEY_UP)
            {
                held = Held();
            }
            return true;
        }
        break;
    case MIOPAN_SRC_PAD_BUTTON:
        if ((event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ||
             event.type == SDL_EVENT_GAMEPAD_BUTTON_UP) &&
            (int)event.gbutton.button == held.code)
        {
            held = Held();
            return event.type == SDL_EVENT_GAMEPAD_BUTTON_UP;
        }
        break;
    case MIOPAN_SRC_MOUSE_BUTTON:
        if ((event.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
             event.type == SDL_EVENT_MOUSE_BUTTON_UP) &&
            (int)event.button.button == held.code)
        {
            held = Held();
            return event.type == SDL_EVENT_MOUSE_BUTTON_UP;
        }
        break;
    case MIOPAN_SRC_MOUSE_WHEEL:
        if (event.type == SDL_EVENT_MOUSE_WHEEL)
        {
            /* The rest of the flick would scroll the page. */
            const Uint64 now = SDL_GetTicks();
            if (now < held.until)
            {
                held.until = now + kWheelRestMs;
                return true;
            }
            held = Held();
        }
        break;
    case MIOPAN_SRC_PAD_AXIS:
        if (event.type == SDL_EVENT_GAMEPAD_AXIS_MOTION &&
            (int)event.gaxis.axis == held.code)
        {
            /* The motion that lets go goes through, so the menu sees the
             * stick back in the middle. */
            if (event.gaxis.value > -kReleaseTravel && event.gaxis.value < kReleaseTravel)
            {
                held = Held();
                return false;
            }
            return true;
        }
        break;
    default:
        break;
    }
    return false;
}

/* ---- showing it ---------------------------------------------------------- */

std::string WaitingText(const Row &row, int cell)
{
    if (cell == kCellKeyboard)
    {
        return "Press a key...";
    }
    return IsStick(row) ? "Push a stick..." : "Press a button...";
}

void RefreshBindingRow(Row &row)
{
    enum
    {
        kWaiting = 1,
        kCurrent = 2,
        kShared = 4,
        kUnboundCell = 8,
    };
    for (int cell = 0; cell < kCellCount; cell++)
    {
        Rml::Element *element = row.cells[cell];
        if (element == nullptr)
        {
            continue;
        }
        std::string rml;
        int state = cell == g_opt.cell ? kCurrent : 0;
        if (Capturing(row, cell))
        {
            rml = WaitingText(row, cell);
            state |= kWaiting;
        }
        else
        {
            rml = CellRml(row, cell);
            if (rml.empty())
            {
                rml = kUnbound;
                state |= kUnboundCell;
            }
            else if (FindShared(row, cell, nullptr, nullptr))
            {
                state |= kShared;
            }
        }
        if (rml != row.shown_cells[cell])
        {
            element->SetInnerRML(rml);
            row.shown_cells[cell] = rml;
        }
        if (state != row.shown_cell_state[cell])
        {
            element->SetClass("waiting", (state & kWaiting) != 0);
            element->SetClass("current", (state & kCurrent) != 0);
            element->SetClass("shared", (state & kShared) != 0);
            element->SetClass("unbound", (state & kUnboundCell) != 0);
            row.shown_cell_state[cell] = state;
        }
    }
}

std::string LowerFirst(std::string text)
{
    if (!text.empty() && text[0] >= 'A' && text[0] <= 'Z')
    {
        text[0] = (char)(text[0] - 'A' + 'a');
    }
    return text;
}

/* Sentences that come and go are on lines of their own (HelpRml). */
std::string BindingHelp(const Row &row)
{
    if (Capturing(row, kCellKeyboard))
    {
        return "Press the key or mouse button, or turn the wheel, for " +
               row.full_label +
               ". Escape gives up; Backspace leaves it unbound.";
    }
    if (Capturing(row, kCellController))
    {
        if (IsStick(row))
        {
            return "Push a stick the way that should be " + LowerFirst(row.full_label) +
                   "; the other way follows. A button or a key gives up; "
                   "Backspace leaves it unbound.";
        }
        return "Press the button, or pull the trigger, for " + row.full_label +
               ". A key gives up; Backspace leaves it unbound.";
    }

    std::string text = IsStick(row)
                           ? "What pushes the game's " + LowerFirst(row.full_label) + "."
                           : "What presses the game's " + row.full_label + ".";
    if (IsStick(row) && g_opt.cell == kCellController)
    {
        text += "\nThe stick's other way follows it.";
    }
    std::string source;
    std::string other;
    if (FindShared(row, g_opt.cell, &source, &other))
    {
        text += "\n" + source + " is bound to " + other + " as well; both fire.";
    }
    return text;
}

/* ---- the page ------------------------------------------------------------ */

/* A section's heading, naming the cells under it. */
Row Columns(const char *label)
{
    Row row = Heading(label);
    row.names = {"Keyboard / mouse", "Controller"};
    return row;
}

Row ButtonRow(const char *label, int button)
{
    Row row;
    row.kind = RowKind::Binding;
    row.label = label;
    row.full_label = kButtonNames[button];
    row.bind_button = button;
    return row;
}

Row StickRow(const char *label, const char *full_label, int stick, int side)
{
    Row row;
    row.kind = RowKind::Binding;
    row.label = label;
    row.full_label = full_label;
    row.bind_stick = stick;
    row.bind_side = side;
    return row;
}

/* The ramp of a stick's keys, X and Y alike (`stick` is its X). */
Row KeyRampRow(int stick, const char *help)
{
    Row row = Slider(
        "Key ramp", Fixed(help), 1.0f, (float)kMaxRampFrames, 1.0f,
        [stick] {
            MioPan_InputStickBinding binding;
            return MioPan_InputGetStickBinding(stick, &binding)
                       ? (float)binding.ramp_frames
                       : 1.0f;
        },
        [stick](float value) {
            const int frames = std::clamp((int)std::lround(value), 1, kMaxRampFrames);
            for (int axis : {stick, stick + 1})
            {
                MioPan_InputStickBinding binding;
                if (MioPan_InputGetStickBinding(axis, &binding))
                {
                    binding.ramp_frames = frames;
                    MioPan_InputSetStickBinding(axis, &binding);
                }
            }
        },
        [](float value) {
            return value <= 1.0f ? std::string("Instant")
                                 : Printf("%.0f frames", (double)value);
        });
    row.input_setting = true;
    return row;
}

/* Automatic, then every pad SDL sees, then a chosen one that is not plugged
 * in -- remembered all the same, and played with once it is. */
struct PadEntry
{
    std::string name;
    std::string guid;
};

std::vector<PadEntry> PadEntries()
{
    std::vector<PadEntry> entries = {{"Automatic", ""}};
    const char *preferred = MioPan_InputGetPreferredGamepad();
    bool preferred_seen = preferred == nullptr || preferred[0] == '\0';
    const int count = MioPan_InputGetGamepadCount();
    for (int i = 0; i < count; i++)
    {
        char name[128];
        char guid[MIOPAN_GAMEPAD_GUID_LEN];
        if (!MioPan_InputGetGamepadInfo(i, name, sizeof(name), guid, sizeof(guid)))
        {
            continue;
        }
        entries.push_back({name, guid});
        if (!preferred_seen && SDL_strcasecmp(guid, preferred) == 0)
        {
            preferred_seen = true;
        }
    }
    if (!preferred_seen)
    {
        entries.push_back({"Chosen (not connected)", preferred});
    }
    return entries;
}

std::string ControllerHelp()
{
    std::string text = "Which controller plays when more than one is connected. "
                       "A chosen one is remembered, and played with whenever it "
                       "is plugged in.\n";
    char name[128];
    char guid[MIOPAN_GAMEPAD_GUID_LEN];
    if (MioPan_InputGetActiveGamepad(name, sizeof(name), guid, sizeof(guid)))
    {
        text += std::string("Playing with ") + name + ".";
    }
    else
    {
        text += "No controller is connected.";
    }
    return text;
}

Row ControllerRow()
{
    Row row = Choice(
        "Controller", ControllerHelp, {},
        [] {
            const char *preferred = MioPan_InputGetPreferredGamepad();
            if (preferred == nullptr || preferred[0] == '\0')
            {
                return 0;
            }
            const std::vector<PadEntry> entries = PadEntries();
            for (int i = 1; i < (int)entries.size(); i++)
            {
                if (SDL_strcasecmp(entries[i].guid.c_str(), preferred) == 0)
                {
                    return i;
                }
            }
            return 0;
        },
        [](int index) {
            const std::vector<PadEntry> entries = PadEntries();
            MioPan_InputSetPreferredGamepad(
                index > 0 && index < (int)entries.size() ? entries[index].guid.c_str()
                                                         : nullptr);
        });
    row.count_of = [] { return (int)PadEntries().size(); };
    row.name_of = [](int index) {
        const std::vector<PadEntry> entries = PadEntries();
        return index >= 0 && index < (int)entries.size() ? entries[index].name
                                                         : std::string();
    };
    row.input_setting = true;
    return row;
}

Page BindingsPage()
{
    Page page{"bindings", "Bindings", {}};
    std::vector<Row> &rows = page.rows;

    rows.push_back(ControllerRow());

    /* The face buttons first, then the shoulders, the stick clicks and the
     * two in the middle. */
    rows.push_back(Columns("Buttons"));
    static const int kButtons[] = {5, 7, 6, 4, 8, 10, 9, 11, 14, 15, 12, 13};
    for (int button : kButtons)
    {
        rows.push_back(ButtonRow(kButtonNames[button], button));
    }

    rows.push_back(Columns("D-pad"));
    rows.push_back(ButtonRow("Up", 0));
    rows.push_back(ButtonRow("Down", 1));
    rows.push_back(ButtonRow("Left", 2));
    rows.push_back(ButtonRow("Right", 3));

    /* miopan_input's sticks: 0 / 1 the left's X / Y, 2 / 3 the right's. */
    rows.push_back(Columns("Left stick"));
    rows.push_back(StickRow("Up", "Left stick up", 1, -1));
    rows.push_back(StickRow("Down", "Left stick down", 1, 1));
    rows.push_back(StickRow("Left", "Left stick left", 0, -1));
    rows.push_back(StickRow("Right", "Left stick right", 0, 1));
    rows.push_back(KeyRampRow(
        0, "How long a held key takes to push the left stick all the way. "
           "Instant is what walking wants."));

    rows.push_back(Columns("Right stick"));
    rows.push_back(StickRow("Up", "Right stick up", 3, -1));
    rows.push_back(StickRow("Down", "Right stick down", 3, 1));
    rows.push_back(StickRow("Left", "Right stick left", 2, -1));
    rows.push_back(StickRow("Right", "Right stick right", 2, 1));
    rows.push_back(KeyRampRow(
        2, "How long a held key takes to push the right stick all the way, so "
           "aiming from the keyboard can be steered rather than all or "
           "nothing."));

    rows.push_back(Heading(""));
    rows.push_back(When(
        Action("Reset all bindings",
               Fixed("Every key, mouse button and controller binding above "
                     "back to its default. The controller chosen stays "
                     "chosen."),
               "Reset", [] {
                   g_opt.confirm.Open("Reset every binding to its default?", "",
                                      [] {
                                          MioPan_InputResetBindings();
                                          MioPanUi::NoteSettingsChanged();
                                      });
               }),
        [] { return MioPan_InputBindingsAreDefault() == 0; }));
    return page;
}

/* ---------------------------------------------------------------------------
 *  Special -- what the port adds to the game itself.
 *
 *  The first-person view and the finder's d-pad, settings like any other
 *  (first_person_camera.h, finder_dpad.h).
 *
 *  Both imports read the player's own copy of another release of the game: a
 *  folder or file dialog, then a worker does the work while the screen reports
 *  how far it has got.
 *
 *    * The Director's Cut's extra costumes and accessories, from an Xbox copy
 *      (miopan_xbox_assets.h).  They are in the setup menu the moment it
 *      finishes.
 *    * The Japanese voices, from a Japanese copy (miopan_undub.h): its disc
 *      image, or the disc extracted into a folder.  The game speaks Japanese
 *      from the next line on, and a choice switches back.
 * ------------------------------------------------------------------------ */

/* A folder or file dialog in flight.  SDL hands the choice back on a thread of
 * its own, so it waits here for the game thread to take it. */
struct FolderPick
{
    const char *tag;            /* for the log */
    std::mutex mutex;
    std::string folder;         /* guarded by mutex: the folder or file chosen */
    std::atomic<bool> ready{false};
    std::atomic<bool> open{false};
    std::string last;           /* game thread: where the next dialog opens */
};

FolderPick g_xbox_pick{"xbox"};
FolderPick g_undub_pick{"undub"};
FolderPick g_undub_image_pick{"undub"};

void SDLCALL FolderPicked(void *userdata, const char *const *filelist, int filter)
{
    FolderPick &pick = *static_cast<FolderPick *>(userdata);
    (void)filter;
    /* A null list is an error and an empty one is a cancel. */
    if (filelist == nullptr)
    {
        SDL_Log("[port] %s: file dialog failed: %s", pick.tag, SDL_GetError());
    }
    else if (filelist[0] != nullptr)
    {
        std::lock_guard<std::mutex> lock(pick.mutex);
        pick.folder = filelist[0];
        pick.ready = true;
    }
    pick.open = false;
}

void ChooseFolder(FolderPick &pick)
{
    if (pick.open.load())
    {
        return;
    }
    pick.open = true;
    SDL_ShowOpenFolderDialog(FolderPicked, &pick, MioPanRml::GetWindow(),
                             pick.last.empty() ? nullptr : pick.last.c_str(), false);
}

/* A disc image.  "All files" too: dumps are not always named .iso. */
void ChooseImage(FolderPick &pick)
{
    static const SDL_DialogFileFilter kFilters[] = {
        {"Disc images (*.iso)", "iso"},
        {"All files", "*"},
    };
    if (pick.open.load())
    {
        return;
    }
    pick.open = true;
    SDL_ShowOpenFileDialog(FolderPicked, &pick, MioPanRml::GetWindow(), kFilters,
                           (int)SDL_arraysize(kFilters),
                           pick.last.empty() ? nullptr : pick.last.c_str(), false);
}

/* Game thread: the folder the dialog handed back, once. */
bool TakeFolder(FolderPick &pick, std::string &folder)
{
    if (!pick.ready.exchange(false))
    {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(pick.mutex);
        folder = pick.folder;
    }
    pick.last = folder;
    return true;
}

void ChooseXboxFolder()
{
    if (!MioPanXbox::ImportRunning())
    {
        ChooseFolder(g_xbox_pick);
    }
}

void ChooseUndubFolder()
{
    if (!MioPanUndub::ImportRunning())
    {
        ChooseFolder(g_undub_pick);
    }
}

void ChooseUndubImage()
{
    if (!MioPanUndub::ImportRunning())
    {
        ChooseImage(g_undub_image_pick);
    }
}

/* Game thread: start on a folder or file a dialog has handed back. */
void TakeFolderPicks()
{
    std::string folder;
    if (TakeFolder(g_xbox_pick, folder))
    {
        MioPanXbox::StartImport(folder);
    }
    if (TakeFolder(g_undub_pick, folder) || TakeFolder(g_undub_image_pick, folder))
    {
        MioPanUndub::StartImport(folder);
    }
}

/* The undub rows' button while an import or one of their dialogs is going. */
std::string UndubButton(const FolderPick &pick, const char *idle)
{
    if (MioPanUndub::ImportRunning())
    {
        return "Working...";
    }
    if (pick.open.load())
    {
        return "Choosing...";
    }
    return idle;
}

std::string XboxInstalled()
{
    const int costumes = MioPan_XboxCostumeCount();
    const int sets = MioPan_XboxAccessoryCount();
    if (costumes == 0 && sets == 0)
    {
        return "None are installed yet.";
    }
    char text[96];
    SDL_snprintf(text, sizeof(text), "Installed: %d costume%s and %d accessory set%s.",
                 costumes, costumes == 1 ? "" : "s", sets, sets == 1 ? "" : "s");
    return text;
}

Page SpecialPage()
{
    Page page{"special", "Special", {}};
    std::vector<Row> &rows = page.rows;

    /* ingame/camera/first_person_camera.h.  Written in place; the overlay's
     * settle-and-save notices and writes [game]. */
    rows.push_back(Heading("Camera"));
    rows.push_back(Choice(
        "Camera view",
        Fixed("Original: the game's own fixed angles. First person: through "
              "Mio's eyes as she walks, as the Director's Cut could. Over the "
              "shoulder: a camera that follows her from behind. In both, the "
              "right stick or the mouse looks around and the Camera Obscura "
              "comes up where she is looking. Scenes that take the controls "
              "away keep their own cameras."),
        {"Original", "First person", "Over the shoulder"},
        [] {
            return miopan_config.game.first_person != 0   ? 1
                   : miopan_config.game.third_person != 0 ? 2
                                                          : 0;
        },
        [](int value) {
            miopan_config.game.first_person = value == 1 ? 1 : 0;
            miopan_config.game.third_person = value == 2 ? 1 : 0;
        }));
    rows.push_back(When(
        Slider("Field of view",
               Fixed("How much the first-person view takes in, top to bottom. "
                     "A wide window shows more at the sides."),
               MIOPAN_FIRST_PERSON_FOV_MIN, MIOPAN_FIRST_PERSON_FOV_MAX, 5.0f,
               [] { return miopan_config.game.first_person_fov; },
               [](float value) {
                   miopan_config.game.first_person_fov =
                       std::clamp(value, MIOPAN_FIRST_PERSON_FOV_MIN,
                                  MIOPAN_FIRST_PERSON_FOV_MAX);
               },
               Format("%.0f\xC2\xB0")),
        [] { return miopan_config.game.first_person != 0; }));
    /* ingame/camera/third_person_camera.h. */
    const auto third_person = [] {
        return miopan_config.game.third_person != 0 &&
               miopan_config.game.first_person == 0;
    };
    rows.push_back(When(
        Toggle("Shoulder", Fixed("Which of her shoulders the camera looks over."),
               [] { return miopan_config.game.third_person_left != 0; },
               [](bool left) { miopan_config.game.third_person_left = left ? 1 : 0; },
               "Right", "Left"),
        third_person));
    rows.push_back(When(
        Slider("Camera distance", Fixed("How far behind her the camera stays."),
               MIOPAN_THIRD_PERSON_DISTANCE_MIN, MIOPAN_THIRD_PERSON_DISTANCE_MAX,
               50.0f, [] { return miopan_config.game.third_person_distance; },
               [](float value) {
                   miopan_config.game.third_person_distance =
                       std::clamp(value, MIOPAN_THIRD_PERSON_DISTANCE_MIN,
                                  MIOPAN_THIRD_PERSON_DISTANCE_MAX);
               },
               Format("%.0f")),
        third_person));
    rows.push_back(When(
        Slider("Camera field of view",
               Fixed("How much the over-the-shoulder view takes in, top to "
                     "bottom."),
               MIOPAN_THIRD_PERSON_FOV_MIN, MIOPAN_THIRD_PERSON_FOV_MAX, 5.0f,
               [] { return miopan_config.game.third_person_fov; },
               [](float value) {
                   miopan_config.game.third_person_fov =
                       std::clamp(value, MIOPAN_THIRD_PERSON_FOV_MIN,
                                  MIOPAN_THIRD_PERSON_FOV_MAX);
               },
               Format("%.0f\xC2\xB0")),
        third_person));

    /* ingame/photo/finder_dpad.h, written the same way. */
    rows.push_back(Heading("Camera Obscura"));
    rows.push_back(Toggle(
        "Film and items on the d-pad",
        Fixed("With the camera raised, up and down change the film, left picks "
              "a healing item and right uses it, without opening the menu. The "
              "item is shown in the viewfinder. The d-pad no longer aims; the "
              "sticks and the mouse still do."),
        [] { return miopan_config.game.finder_dpad != 0; },
        [](bool on) { miopan_config.game.finder_dpad = on ? 1 : 0; }));

    rows.push_back(Heading("Xbox Director's Cut"));
    Row import = Action(
        "Costumes and accessories",
        [] {
            if (MioPanXbox::ImportRunning())
            {
                return MioPanXbox::ImportStatus();
            }
            std::string text =
                "Bring in the Director's Cut's extra costumes (TYPE I to N) and "
                "accessories from your own Xbox copy of the game: choose its "
                "folder, the one with default.xbe in it. They join New Game's "
                "setup. ";
            const std::string last = MioPanXbox::ImportStatus();
            text += last.empty() ? XboxInstalled() : last;
            return text;
        },
        "Import", ChooseXboxFolder);
    import.action_text = [] {
        if (MioPanXbox::ImportRunning())
        {
            return std::string("Working...");
        }
        if (g_xbox_pick.open.load())
        {
            return std::string("Choosing...");
        }
        return std::string(MioPan_XboxCostumeCount() + MioPan_XboxAccessoryCount() != 0
                               ? "Re-import"
                               : "Import");
    };
    rows.push_back(std::move(import));

    rows.push_back(Heading("Japanese voices"));
    Row undub = Action(
        "Import Japanese voices",
        [] {
            if (MioPanUndub::ImportRunning())
            {
                return MioPanUndub::ImportStatus();
            }
            std::string text =
                "Hear the original Japanese cast -- every spoken line and the "
                "cutscenes' soundtracks -- from your own copy of the Japanese "
                "release, Zero ~Akai Chou~: choose its disc image (.iso). The "
                "subtitles stay in your language, retimed to the Japanese "
                "lines. ";
            const std::string last = MioPanUndub::ImportStatus();
            if (!last.empty())
            {
                text += last;
            }
            else if (MioPan_UndubAvailable() != 0)
            {
                char installed[128];
                SDL_snprintf(installed, sizeof(installed),
                             "Installed: %d voice lines, %d sets of calls and "
                             "cries and %d cutscenes.",
                             MioPan_UndubVoiceCount(), MioPan_UndubBankCount(),
                             MioPan_UndubMovieCount());
                text += installed;
            }
            else
            {
                text += "None are installed yet.";
            }
            return text;
        },
        "Import", ChooseUndubImage);
    undub.action_text = [] {
        return UndubButton(g_undub_image_pick,
                           MioPan_UndubAvailable() != 0 ? "Re-import" : "Import");
    };
    rows.push_back(std::move(undub));
    Row undub_folder = Action(
        "From an extracted disc",
        Fixed("Or, with the Japanese disc already copied out into a folder: "
              "choose its bin folder, the one with adpcm, data and movie in it, "
              "or a folder above that."),
        "Choose folder", ChooseUndubFolder);
    undub_folder.action_text = [] { return UndubButton(g_undub_pick, "Choose folder"); };
    rows.push_back(std::move(undub_folder));
    rows.push_back(When(
        Toggle("Voices",
               Fixed("Which cast speaks. Switching takes effect from the next "
                     "line; one already playing finishes as it started. Mio's "
                     "and Mayu's calls and the ghosts' cries follow the next "
                     "time they are loaded."),
               [] { return MioPan_UndubGetEnabled() != 0; },
               [](bool on) { MioPan_UndubSetEnabled(on ? 1 : 0); }, "English",
               "Japanese"),
        [] { return MioPan_UndubAvailable() != 0 && !MioPanUndub::ImportRunning(); }));
    return page;
}

/* ---------------------------------------------------------------------------
 *  Building the document.
 * ------------------------------------------------------------------------ */

std::string RowId(int page, int row)
{
    return "row-" + std::to_string(page) + "-" + std::to_string(row);
}

std::string RowRml(const Row &row, int page, int index)
{
    using MioPanRmlCommon::Escape;
    const std::string id = RowId(page, index);
    if (row.kind == RowKind::Heading && !row.names.empty())
    {
        std::string rml = "<div class=\"heading columns\" id=\"" + id +
                          "\"><span class=\"heading-label\">" + Escape(row.label) +
                          "</span><span class=\"column-titles\">";
        for (const std::string &name : row.names)
        {
            rml += "<span class=\"column\">" + Escape(name) + "</span>";
        }
        return rml + "</span></div>";
    }
    if (row.kind == RowKind::Heading)
    {
        return "<div class=\"heading\" id=\"" + id + "\">" + Escape(row.label) +
               "</div>";
    }
    if (row.kind == RowKind::Binding)
    {
        return "<div class=\"row selectable binding\" id=\"" + id +
               "\"><span class=\"row-label\">" + Escape(row.label) +
               "</span><span class=\"row-value\"><span class=\"cell keyboard\" id=\"" +
               id + "-cell0\"></span><span class=\"cell controller\" id=\"" + id +
               "-cell1\"></span></span></div>";
    }

    const char *kind = row.kind == RowKind::Choice   ? "choice"
                       : row.kind == RowKind::Slider ? "slider"
                                                     : "action";
    std::string rml = "<div class=\"row selectable " + std::string(kind) +
                      "\" id=\"" + id + "\"><span class=\"row-label\">" +
                      Escape(row.label) + "</span><span class=\"row-value\">";
    if (row.kind == RowKind::Action)
    {
        rml += "<span class=\"value action-value\" id=\"" + id + "-value\">" +
               Escape(row.action) + "</span>";
    }
    else
    {
        rml += "<span class=\"arrow left\">" + std::string(kArrowLeft) + "</span>";
        if (row.kind == RowKind::Slider)
        {
            /* The value where a choice's goes, the gauge under it. */
            rml += "<span class=\"slide\"><span class=\"value\" id=\"" + id +
                   "-value\"></span><span class=\"track\" id=\"" + id +
                   "-track\"><span class=\"fill\" id=\"" + id +
                   "-fill\"><span class=\"knob\"></span></span></span></span>";
        }
        else
        {
            rml += "<span class=\"value\" id=\"" + id + "-value\"></span>";
        }
        rml += "<span class=\"arrow right\">" + std::string(kArrowRight) + "</span>";
    }
    rml += "</span></div>";
    return rml;
}

void BuildPages()
{
    g_opt.pages.clear();
    g_opt.pages.push_back(GamePage());
    g_opt.pages.push_back(DisplayPage());
    g_opt.pages.push_back(GraphicsPage());
    g_opt.pages.push_back(AudioPage());
    g_opt.pages.push_back(ControlsPage());
    g_opt.pages.push_back(BindingsPage());
    g_opt.pages.push_back(SpecialPage());

    using MioPanRmlCommon::Escape;
    std::string tabs;
    std::string pages;
    for (int p = 0; p < (int)g_opt.pages.size(); p++)
    {
        const Page &page = g_opt.pages[p];
        tabs += "<span class=\"tab\" id=\"tab-" + std::to_string(p) + "\">" +
                Escape(page.name) + "</span>";
        pages += "<div class=\"page hidden\" id=\"page-" + std::string(page.id) +
                 "\">";
        for (int r = 0; r < (int)page.rows.size(); r++)
        {
            pages += RowRml(page.rows[r], p, r);
        }
        pages += "</div>";
    }
    g_opt.tabs->SetInnerRML(tabs);
    g_opt.pages_root->SetInnerRML(pages);

    g_opt.row_of.clear();
    for (int p = 0; p < (int)g_opt.pages.size(); p++)
    {
        Page &page = g_opt.pages[p];
        page.element = g_opt.document->GetElementById(std::string("page-") + page.id);
        page.tab = g_opt.document->GetElementById("tab-" + std::to_string(p));
        page.selected = -1;
        for (int r = 0; r < (int)page.rows.size(); r++)
        {
            Row &row = page.rows[r];
            const std::string id = RowId(p, r);
            row.element = g_opt.document->GetElementById(id);
            row.value = g_opt.document->GetElementById(id + "-value");
            row.track = g_opt.document->GetElementById(id + "-track");
            row.fill = g_opt.document->GetElementById(id + "-fill");
            row.shown_value.clear();
            row.shown_fill = -1.0f;
            row.shown_enabled = -1;
            for (int cell = 0; cell < kCellCount; cell++)
            {
                row.cells[cell] = g_opt.document->GetElementById(
                    id + "-cell" + std::to_string(cell));
                row.shown_cells[cell].clear();
                row.shown_cell_state[cell] = -1;
            }
            if (row.element != nullptr)
            {
                g_opt.row_of[row.element] = {p, r};
            }
        }
    }
}

/* ---------------------------------------------------------------------------
 *  Values.
 * ------------------------------------------------------------------------ */

float SliderFraction(const Row &row, float value)
{
    if (row.logarithmic)
    {
        return (std::log(value) - std::log(row.min)) /
               (std::log(row.max) - std::log(row.min));
    }
    return (value - row.min) / (row.max - row.min);
}

float SliderFromFraction(const Row &row, float fraction)
{
    fraction = std::clamp(fraction, 0.0f, 1.0f);
    if (row.logarithmic)
    {
        return std::exp(std::log(row.min) +
                        fraction * (std::log(row.max) - std::log(row.min)));
    }
    const float value = row.min + fraction * (row.max - row.min);
    return row.min + std::round((value - row.min) / row.step) * row.step;
}

void Changed(const Row &row)
{
    if (row.input_setting)
    {
        MioPanUi::NoteSettingsChanged();
    }
}

void SetSlider(Row &row, float value)
{
    value = std::clamp(value, row.min, row.max);
    if (value != row.get_value())
    {
        row.set_value(value);
        Changed(row);
    }
}

/* Left (-1) or right (+1).  Choices go round; sliders stop at their ends,
 * and the tick only sounds when something moved. */
void Adjust(Row &row, int direction)
{
    if (!row.IsEnabled())
    {
        return;
    }
    if (row.kind == RowKind::Binding)
    {
        /* Left and right go between the keyboard and the controller. */
        const int cell = std::clamp(g_opt.cell + direction, 0, kCellCount - 1);
        if (cell != g_opt.cell)
        {
            g_opt.cell = cell;
            MioPanRmlCommon::PlayCursor();
        }
        return;
    }
    if (row.kind == RowKind::Choice)
    {
        const int count = row.Count();
        if (count <= 1)
        {
            return;
        }
        const int current = std::clamp(row.get(), 0, count - 1);
        row.set((current + direction + count) % count);
        Changed(row);
        MioPanRmlCommon::PlayCursor();
    }
    else if (row.kind == RowKind::Slider)
    {
        const float before = row.get_value();
        float value;
        if (row.logarithmic)
        {
            value = before * std::pow(row.step, (float)direction);
        }
        else
        {
            /* On the step grid, so repeated steps do not drift. */
            const float steps = std::round((before - row.min) / row.step);
            value = row.min + (steps + (float)direction) * row.step;
        }
        SetSlider(row, value);
        if (row.get_value() != before)
        {
            MioPanRmlCommon::PlayCursor();
        }
    }
}

void Activate(Row &row)
{
    if (!row.IsEnabled())
    {
        return;
    }
    if (row.kind == RowKind::Choice)
    {
        Adjust(row, 1);
    }
    else if (row.kind == RowKind::Binding)
    {
        BeginCapture(row, g_opt.cell);
    }
    else if (row.kind == RowKind::Action)
    {
        MioPanRmlCommon::PlayDecide();
        row.run();
        Changed(row);
    }
}

std::string ValueText(const Row &row)
{
    switch (row.kind)
    {
    case RowKind::Choice:
        return row.NameOf(std::clamp(row.get(), 0, std::max(row.Count() - 1, 0)));
    case RowKind::Slider:
        return row.format(row.get_value());
    case RowKind::Action:
        return row.action_text ? row.action_text() : row.action;
    default:
        return "";
    }
}

void RefreshRow(Row &row)
{
    if (row.element == nullptr || row.kind == RowKind::Heading)
    {
        return;
    }
    const int enabled = row.IsEnabled() ? 1 : 0;
    if (enabled != row.shown_enabled)
    {
        row.element->SetClass("disabled", enabled == 0);
        row.shown_enabled = enabled;
    }
    if (row.kind == RowKind::Binding)
    {
        RefreshBindingRow(row);
        return;
    }
    const std::string text = ValueText(row);
    if (row.value != nullptr && text != row.shown_value)
    {
        row.value->SetInnerRML(MioPanRmlCommon::Escape(text));
        row.shown_value = text;
    }
    if (row.fill != nullptr)
    {
        const float fraction =
            std::clamp(SliderFraction(row, row.get_value()), 0.0f, 1.0f);
        if (std::fabs(fraction - row.shown_fill) > 0.001f)
        {
            row.fill->SetProperty("width", Printf("%.2f%%", fraction * 100.0));
            row.shown_fill = fraction;
        }
    }
}

/* ---------------------------------------------------------------------------
 *  The cursor and the sections.
 * ------------------------------------------------------------------------ */

Page &CurrentPage()
{
    return g_opt.pages[g_opt.page];
}

Row *SelectedRow()
{
    Page &page = CurrentPage();
    if (page.selected < 0 || page.selected >= (int)page.rows.size())
    {
        return nullptr;
    }
    return &page.rows[page.selected];
}

void Select(int index, bool scroll)
{
    Page &page = CurrentPage();
    if (page.selected >= 0 && page.selected < (int)page.rows.size() &&
        page.rows[page.selected].element != nullptr)
    {
        page.rows[page.selected].element->SetClass("selected", false);
    }
    page.selected = index;
    if (index >= 0 && index < (int)page.rows.size() &&
        page.rows[index].element != nullptr)
    {
        Rml::Element *element = page.rows[index].element;
        element->SetClass("selected", true);
        if (scroll)
        {
            /* The heading above a section's first row comes into view with
             * it, so the cursor never sits under an unlabelled group. */
            Rml::Element *target = element;
            if (index > 0 && page.rows[index - 1].kind == RowKind::Heading &&
                page.rows[index - 1].element != nullptr)
            {
                target = page.rows[index - 1].element;
            }
            target->ScrollIntoView(Rml::ScrollAlignment::Nearest);
            element->ScrollIntoView(Rml::ScrollAlignment::Nearest);
        }
    }
}

int NextSelectable(const Page &page, int from, int direction)
{
    for (int i = from + direction; i >= 0 && i < (int)page.rows.size();
         i += direction)
    {
        if (page.rows[i].Selectable())
        {
            return i;
        }
    }
    return -1;
}

void MoveCursor(int direction)
{
    Page &page = CurrentPage();
    const int next = NextSelectable(page, page.selected, direction);
    if (next >= 0)
    {
        Select(next, true);
        MioPanRmlCommon::PlayCursor();
    }
}

void ShowPage(int index, bool sound)
{
    const int count = (int)g_opt.pages.size();
    index = (index % count + count) % count;
    for (int p = 0; p < count; p++)
    {
        Page &page = g_opt.pages[p];
        if (page.element != nullptr)
        {
            page.element->SetClass("hidden", p != index);
        }
        if (page.tab != nullptr)
        {
            page.tab->SetClass("active", p == index);
        }
    }
    g_opt.page = index;
    Page &page = CurrentPage();
    RefreshBindingState();
    for (Row &row : page.rows)
    {
        RefreshRow(row);
    }
    int selected = page.selected;
    if (selected < 0 || !page.rows[selected].Selectable())
    {
        selected = NextSelectable(page, -1, 1);
    }
    Select(selected, true);
    if (sound)
    {
        MioPanRmlCommon::PlayCursor();
    }
}

void CloseByPlayer()
{
    MioPanRmlCommon::PlayCancel();
    g_opt.request = MIOPAN_RML_OPTIONS_REQ_CLOSE;
    MioPan_RmlOptionsClose();
}

/* ---------------------------------------------------------------------------
 *  Input.
 * ------------------------------------------------------------------------ */

void HandleKey(Rml::Event &event)
{
    const int key = event.GetParameter<int>("key_identifier", Rml::Input::KI_UNKNOWN);
    const bool shift = event.GetParameter<int>("shift_key", 0) != 0;
    if (g_opt.confirm.HandleKey(key))
    {
        event.StopPropagation();
        return;
    }
    if (g_opt.capture.active)
    {
        /* The keyboard and the pad go to the capture (TakeEvent), so what
         * reaches here is a right click's Escape while a controller's input
         * is wanted. */
        if (key == Rml::Input::KI_ESCAPE)
        {
            CancelCapture();
            MioPanRmlCommon::PlayCancel();
        }
        event.StopPropagation();
        return;
    }

    Row *row = SelectedRow();
    switch (key)
    {
    /* Delete, Backspace or Square: a binding cell left unbound. */
    case Rml::Input::KI_DELETE:
    case Rml::Input::KI_BACK:
        if (row != nullptr && row->kind == RowKind::Binding)
        {
            ClearCell(*row, g_opt.cell);
        }
        break;
    case Rml::Input::KI_UP: MoveCursor(-1); break;
    case Rml::Input::KI_DOWN: MoveCursor(1); break;
    case Rml::Input::KI_LEFT:
        if (row != nullptr)
        {
            Adjust(*row, -1);
        }
        break;
    case Rml::Input::KI_RIGHT:
        if (row != nullptr)
        {
            Adjust(*row, 1);
        }
        break;
    case Rml::Input::KI_RETURN:
    case Rml::Input::KI_NUMPADENTER:
    case Rml::Input::KI_SPACE:
        if (row != nullptr)
        {
            Activate(*row);
        }
        break;
    case Rml::Input::KI_HOME:
        Select(NextSelectable(CurrentPage(), -1, 1), true);
        break;
    case Rml::Input::KI_END:
        Select(NextSelectable(CurrentPage(), (int)CurrentPage().rows.size(), -1),
               true);
        break;
    case Rml::Input::KI_PRIOR:
    case Rml::Input::KI_Q: ShowPage(g_opt.page - 1, true); break;
    case Rml::Input::KI_NEXT:
    case Rml::Input::KI_E: ShowPage(g_opt.page + 1, true); break;
    case Rml::Input::KI_TAB: ShowPage(g_opt.page + (shift ? -1 : 1), true); break;
    case Rml::Input::KI_ESCAPE: CloseByPlayer(); break;
    default: return;
    }
    event.StopPropagation();
}

/* The row an event happened in, walking up from its target. */
Row *RowAt(Rml::Element *element, RowRef *ref_out)
{
    for (; element != nullptr; element = element->GetParentNode())
    {
        auto found = g_opt.row_of.find(element);
        if (found != g_opt.row_of.end())
        {
            if (ref_out != nullptr)
            {
                *ref_out = found->second;
            }
            return &g_opt.pages[found->second.page].rows[found->second.row];
        }
    }
    return nullptr;
}

void DragTo(Row &row, float mouse_x)
{
    if (row.track == nullptr)
    {
        return;
    }
    const float left = row.track->GetAbsoluteOffset(Rml::BoxArea::Border).x;
    const float width = row.track->GetBox().GetSize(Rml::BoxArea::Border).x;
    if (width <= 0.0f)
    {
        return;
    }
    SetSlider(row, SliderFromFraction(row, (mouse_x - left) / width));
}

void HandlePointer(Rml::Event &event)
{
    Rml::Element *target = event.GetTargetElement();
    const float mouse_x = event.GetParameter<float>("mouse_x", 0.0f);

    if (event == Rml::EventId::Mouseup)
    {
        g_opt.dragging = {-1, -1};
        return;
    }
    if (event == Rml::EventId::Mousemove)
    {
        if (g_opt.dragging.page == g_opt.page && g_opt.dragging.row >= 0)
        {
            DragTo(CurrentPage().rows[g_opt.dragging.row], mouse_x);
        }
        return;
    }
    if (g_opt.confirm.IsOpen())
    {
        return;
    }
    Rml::Element *tagged = nullptr;
    if (g_opt.capture.active)
    {
        /* The clicks the capture did not take (TakeCaptureEvent) give up
         * waiting -- on the prompt that says so, leaving the cell unbound. */
        if (event == Rml::EventId::Click)
        {
            Row *waiting = CaptureRow();
            if (waiting != nullptr && HasAncestorClass(target, "prompt", &tagged) &&
                tagged->GetId() == "prompt-clear")
            {
                ClearCell(*waiting, g_opt.capture.cell);
            }
            else
            {
                MioPanRmlCommon::PlayCancel();
            }
            CancelCapture();
        }
        return;
    }

    RowRef ref{-1, -1};
    Row *row = RowAt(target, &ref);
    if (event == Rml::EventId::Mouseover)
    {
        if (MioPanRml::PointerActive() && row != nullptr &&
            ref.page == g_opt.page && row->Selectable())
        {
            if (ref.row != CurrentPage().selected)
            {
                Select(ref.row, false);
            }
            if (row->kind == RowKind::Binding && HasAncestorClass(target, "cell", &tagged))
            {
                g_opt.cell = tagged->IsClassSet("controller") ? kCellController
                                                             : kCellKeyboard;
            }
        }
        return;
    }
    if (event == Rml::EventId::Mousedown)
    {
        if (row != nullptr && row->kind == RowKind::Slider && row->IsEnabled() &&
            HasAncestorClass(target, "slide", nullptr))
        {
            g_opt.dragging = ref;
            DragTo(*row, mouse_x);
        }
        return;
    }

    /* Click. */
    if (HasAncestorClass(target, "tab", &tagged))
    {
        const int index = std::atoi(tagged->GetId().c_str() + 4);
        if (index != g_opt.page)
        {
            ShowPage(index, true);
        }
        return;
    }
    if (HasAncestorClass(target, "prompt", &tagged))
    {
        const Rml::String &id = tagged->GetId();
        if (id == "prompt-back")
        {
            CloseByPlayer();
        }
        else if (id == "prompt-prev")
        {
            ShowPage(g_opt.page - 1, true);
        }
        else if (id == "prompt-next")
        {
            ShowPage(g_opt.page + 1, true);
        }
        else if (id == "prompt-clear")
        {
            if (Row *selected = SelectedRow();
                selected != nullptr && selected->kind == RowKind::Binding)
            {
                ClearCell(*selected, g_opt.cell);
            }
        }
        return;
    }
    if (row == nullptr || ref.page != g_opt.page)
    {
        return;
    }
    if (row->kind == RowKind::Binding)
    {
        /* A cell clicked waits for its key or button; the name beside them
         * only takes the cursor. */
        if (HasAncestorClass(target, "cell", &tagged))
        {
            if (ref.row != CurrentPage().selected)
            {
                Select(ref.row, false);
            }
            BeginCapture(*row, tagged->IsClassSet("controller") ? kCellController
                                                                : kCellKeyboard);
        }
        return;
    }
    if (HasAncestorClass(target, "arrow", &tagged))
    {
        Adjust(*row, tagged->IsClassSet("left") ? -1 : 1);
    }
    else if (row->kind != RowKind::Slider)
    {
        Activate(*row);
    }
}

void Listener::ProcessEvent(Rml::Event &event)
{
    if (!g_opt.open || g_opt.hidden)
    {
        return;
    }
    if (event == Rml::EventId::Keydown)
    {
        HandleKey(event);
    }
    else
    {
        HandlePointer(event);
    }
}

/* The help line as RML.  Each of its lines is a run of its own, side by side:
 * the language files hold whole sentences, so one that comes and goes has to
 * be looked up apart from the one before it. */
std::string HelpRml(const std::string &help)
{
    std::string rml;
    for (size_t at = 0; at <= help.size();)
    {
        const size_t end = std::min(help.find('\n', at), help.size());
        if (end > at)
        {
            /* The space goes inside: RmlUi drops one between two elements. */
            rml += (rml.empty() ? "<span>" : "<span> ") +
                   MioPanRmlCommon::Escape(help.substr(at, end - at)) + "</span>";
        }
        at = end + 1;
    }
    return rml;
}

void RefreshHelpAndPrompts()
{
    std::string help;
    const Row *selected = SelectedRow();
    if (g_opt.confirm.IsOpen())
    {
        help.clear();
    }
    else if (const Row *row = selected)
    {
        help = row->kind == RowKind::Binding ? BindingHelp(*row)
               : row->help                   ? row->help()
                                             : "";
        if (!row->IsEnabled() && !help.empty())
        {
            help += "\n(Not available with the current settings.)";
        }
    }
    if (help != g_opt.shown_help && g_opt.help != nullptr)
    {
        g_opt.help->SetInnerRML(HelpRml(help));
        g_opt.shown_help = help;
    }

    static const MioPanRmlCommon::Prompt kPrompts[] = {
        {"Q / E", SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, "Section", "prompt-next",
         SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER},
        {"Enter", SDL_GAMEPAD_BUTTON_SOUTH, "Select", nullptr},
        {"Esc", SDL_GAMEPAD_BUTTON_NORTH, "Back", "prompt-back"},
    };
    static const MioPanRmlCommon::Prompt kBindingPrompts[] = {
        {"Q / E", SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, "Section", "prompt-next",
         SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER},
        {"Enter", SDL_GAMEPAD_BUTTON_SOUTH, "Change", nullptr},
        {"Del", SDL_GAMEPAD_BUTTON_WEST, "Clear", "prompt-clear"},
        {"Esc", SDL_GAMEPAD_BUTTON_NORTH, "Back", "prompt-back"},
    };
    /* While a cell waits every button is a binding, so these are the
     * keyboard's even for the pad. */
    static const MioPanRmlCommon::Prompt kCapturePrompts[] = {
        {"Backspace", SDL_GAMEPAD_BUTTON_INVALID, "Unbind", "prompt-clear",
         SDL_GAMEPAD_BUTTON_INVALID, "Backspace"},
        {"Esc", SDL_GAMEPAD_BUTTON_INVALID, "Cancel", "prompt-cancel",
         SDL_GAMEPAD_BUTTON_INVALID, "Esc"},
    };
    std::string prompts;
    if (g_opt.capture.active)
    {
        prompts = MioPanRmlCommon::PromptsRml(kCapturePrompts, 2);
    }
    else if (selected != nullptr && selected->kind == RowKind::Binding)
    {
        prompts = MioPanRmlCommon::PromptsRml(kBindingPrompts, 4);
    }
    else
    {
        prompts = MioPanRmlCommon::PromptsRml(kPrompts, 3);
    }
    if (prompts != g_opt.shown_prompts && g_opt.prompts != nullptr)
    {
        g_opt.prompts->SetInnerRML(prompts);
        g_opt.shown_prompts = prompts;
    }
}
}

namespace MioPanRmlOptions
{
bool Init(Rml::Context *context)
{
    g_opt.context = context;
    if (context == nullptr)
    {
        return false;
    }
    g_opt.document = context->LoadDocument(kDocumentPath);
    if (g_opt.document == nullptr)
    {
        SDL_Log("MioPan RmlUi: could not load %s", kDocumentPath);
        return false;
    }
    g_opt.tabs = g_opt.document->GetElementById("tabs");
    g_opt.pages_root = g_opt.document->GetElementById("pages");
    g_opt.help = g_opt.document->GetElementById("help");
    g_opt.prompts = g_opt.document->GetElementById("prompts");
    if (g_opt.tabs == nullptr || g_opt.pages_root == nullptr)
    {
        SDL_Log("MioPan RmlUi: %s is missing #tabs or #pages", kDocumentPath);
        g_opt.document->Close();
        g_opt.document = nullptr;
        return false;
    }
    g_opt.confirm.Attach(g_opt.document, "confirm");
    for (Rml::EventId id : {Rml::EventId::Keydown, Rml::EventId::Click,
                            Rml::EventId::Mouseover, Rml::EventId::Mousedown,
                            Rml::EventId::Mousemove, Rml::EventId::Mouseup})
    {
        g_opt.document->AddEventListener(id, &g_listener);
    }
    return true;
}

void Shutdown()
{
    g_opt.confirm.Detach();
    /* The context owns the document and takes it down with it. */
    g_opt = OptionsState();
}

void Frame()
{
    /* Ahead of the early out: an import keeps going after the screen closes,
     * and its files should reach the menus whether or not this is open. */
    TakeFolderPicks();
    MioPanXbox::Poll();
    MioPanUndub::Poll();

    if (!g_opt.open)
    {
        return;
    }
    if (g_opt.vibration_frames > 0)
    {
        VibrateRequest(0, 0xb4, 0xb4);
        g_opt.vibration_frames--;
    }
    if (g_opt.hidden)
    {
        return;
    }

    /* Every frame, because a setting can move under the screen -- Alt+Enter,
     * the overlay -- and one that enables another greys or frees it. */
    Page &page = CurrentPage();
    RefreshBindingState();
    for (Row &row : page.rows)
    {
        RefreshRow(row);
    }
    if (const Row *row = SelectedRow(); row == nullptr || !row->Selectable())
    {
        const int next = NextSelectable(page, page.selected, 1);
        Select(next >= 0 ? next : NextSelectable(page, page.selected, -1), true);
    }
    RefreshHelpAndPrompts();
}

bool TakeEvent(const SDL_Event &event)
{
    if (!g_opt.open || g_opt.hidden)
    {
        return false;
    }
    return g_opt.capture.active ? TakeCaptureEvent(event) : TakeHeldEvent(event);
}
}

extern "C" {

int MioPan_RmlOptionsOpen(int from)
{
    if (g_opt.document == nullptr)
    {
        return 0;
    }
    g_opt.from = from;
    g_opt.request = MIOPAN_RML_OPTIONS_REQ_NONE;
    g_opt.hidden = false;
    g_opt.dragging = {-1, -1};
    g_opt.capture = Capture();
    g_opt.held = Held();
    g_opt.shown_help.clear();
    g_opt.shown_prompts.clear();
    g_opt.confirm.Close();
    /* Rebuilt on every open: what the pages hold depends on where the screen
     * was opened from, and on the hardware. */
    BuildPages();
    g_opt.open = true;
    g_opt.document->Show(Rml::ModalFlag::Modal, Rml::FocusFlag::Document);
    ShowPage(0, false);
    RefreshHelpAndPrompts();
    MioPanRmlCommon::PlayDecide();
    return 1;
}

void MioPan_RmlOptionsClose(void)
{
    if (g_opt.document != nullptr)
    {
        g_opt.confirm.Close();
        g_opt.document->Hide();
    }
    g_opt.open = false;
    g_opt.hidden = false;
    g_opt.dragging = {-1, -1};
    g_opt.capture = Capture();
    g_opt.held = Held();
}

int MioPan_RmlOptionsIsOpen(void)
{
    return g_opt.open ? 1 : 0;
}

int MioPan_RmlOptionsConsumeRequest(void)
{
    const int request = g_opt.request;
    g_opt.request = MIOPAN_RML_OPTIONS_REQ_NONE;
    return request;
}

void MioPan_RmlOptionsSetHidden(int hidden)
{
    if (!g_opt.open || g_opt.document == nullptr || (hidden != 0) == g_opt.hidden)
    {
        return;
    }
    g_opt.hidden = hidden != 0;
    if (g_opt.hidden)
    {
        g_opt.document->Hide();
    }
    else
    {
        g_opt.document->Show(Rml::ModalFlag::Modal, Rml::FocusFlag::Document);
        ShowPage(g_opt.page, false);
    }
}
}
