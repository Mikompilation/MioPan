/* ==========================================================================
 *  miopan_replay.cpp  (record and replay -- see miopan_replay.h)
 *
 *  The file is a header, then one block per original frame (miopan_step.h).
 *  A recording is always made at the original rate, one tick a frame; a replay
 *  may take several, and they all read that frame's block:
 *
 *      "MIOREPL1"  int32 chapter
 *      { uint32 entries  { uint16 channel  uint16 size  bytes } ... } ...
 * ======================================================================== */

#include "miopan_replay.h"

#include "../miopan_ui/miopan_event_jump.h"
#include "../os/miopan_step.h"
#include "../../main/gphase.h"

#include <SDL3/SDL.h>

#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace
{

enum class Mode
{
    Off,
    Record,
    Replay
};

struct Entry
{
    uint16_t channel = 0;
    bool used = false;
    std::vector<unsigned char> bytes;
};

struct ScriptLine
{
    bool play = false;      /* from the first tick of normal play, not boot */
    unsigned int from = 0;
    unsigned int to = 0;
    unsigned int tap = 0;   /* held two ticks in every `tap`, 0 = held      */
    unsigned int turn = 0;  /* the left stick goes round once in `turn`     */
    unsigned short buttons = 0;
    int stick[4] = {-1, -1, -1, -1}; /* lx ly rx ry, -1 = leave alone       */
};

/* Nobody is watching a scripted run; a screen its script cannot leave must
 * not fill the disk. */
const unsigned int kLongestBoot = 20000;

const char kMagic[8] = {'M', 'I', 'O', 'R', 'E', 'P', 'L', '1'};

Mode g_mode = Mode::Off;
bool g_fast = false;
FILE *g_file = nullptr;
int32_t g_chapter = -1;
bool g_chapter_started = false;
bool g_quitting = false;
unsigned int g_tick = 0;
unsigned int g_play_tick = 0;   /* ticks since normal play first ran */
bool g_in_play = false;
unsigned int g_stop_after = 0;
std::vector<Entry> g_entries;
std::vector<ScriptLine> g_script;
unsigned int g_missing = 0;

/* How much of the frame's mouse and gyro travel is due: the shares of the
 * ticks that have gone by without anyone asking. */
float g_look_due[2] = {0.0f, 0.0f};

/* The loader's gate. */
/* Never destroyed: the loader may still be waiting here at exit(). */
std::mutex &g_gate_lock = *new std::mutex;
std::condition_variable &g_gate = *new std::condition_variable;
bool g_gate_open = false;
bool g_loader_busy = false;
unsigned int g_loader_served = 0;

const char *Env(const char *name)
{
    const char *value = SDL_getenv(name);
    return value != nullptr && value[0] != '\0' ? value : nullptr;
}

FILE *OpenFile(const char *path, const char *mode)
{
#ifdef _WIN32
    /* SDL's environment is UTF-8; the C runtime's fopen() is not. */
    char *wide = SDL_iconv_string("UTF-16LE", "UTF-8", path, SDL_strlen(path) + 1);
    const std::wstring wide_mode(mode, mode + std::strlen(mode));
    FILE *file = wide != nullptr
        ? _wfopen(reinterpret_cast<const wchar_t *>(wide), wide_mode.c_str())
        : nullptr;
    SDL_free(wide);
    return file;
#else
    return std::fopen(path, mode);
#endif
}

void Quit(const char *why)
{
    if (g_quitting)
    {
        return;
    }
    g_quitting = true;
    MioPan_DrawCheckEnd();
    SDL_Log("MioPan replay: %s after %u ticks (%u of normal play), %u values missing",
            why, g_tick, g_play_tick, g_missing);

    SDL_Event event;
    SDL_zero(event);
    event.type = SDL_EVENT_QUIT;
    SDL_PushEvent(&event);
}

/* A tool that cannot do what it was asked must not look like it did. */
void Fail(const char *what, const char *path)
{
    SDL_Log("MioPan replay: %s %s", what, path);
    Quit("stopped");
}

/* ---- the script -------------------------------------------------------- */

unsigned short ButtonBit(const std::string &name)
{
    /* PAD_STRUCT::now's bits, which are the report's bytes 2 and 3. */
    static const struct
    {
        const char *name;
        unsigned short bit;
    } kButtons[] = {
        {"up", 0x1000},     {"down", 0x4000},   {"left", 0x8000},
        {"right", 0x2000},  {"triangle", 0x10}, {"cross", 0x40},
        {"square", 0x80},   {"circle", 0x20},   {"l1", 0x04},
        {"l2", 0x01},       {"r1", 0x08},       {"r2", 0x02},
        {"start", 0x0800},  {"select", 0x0100}, {"l3", 0x0200},
        {"r3", 0x0400},
    };
    for (const auto &button : kButtons)
    {
        if (name == button.name)
        {
            return button.bit;
        }
    }
    return 0;
}

/* "<boot|play> <from> <to> <word>...", a word being a button, tap=<ticks>,
 * turn=<ticks>, or lx= / ly= / rx= / ry= with a 0..255 stick value. */
bool ParseScriptLine(const std::string &text, ScriptLine *line)
{
    std::vector<std::string> words;
    size_t at = 0;
    while (at < text.size())
    {
        const size_t start = text.find_first_not_of(" \t\r\n", at);
        if (start == std::string::npos)
        {
            break;
        }
        const size_t end = text.find_first_of(" \t\r\n", start);
        words.push_back(text.substr(start, end - start));
        at = end == std::string::npos ? text.size() : end;
    }
    if (words.size() < 4 || (words[0] != "boot" && words[0] != "play"))
    {
        return false;
    }

    line->play = words[0] == "play";
    line->from = (unsigned int)std::strtoul(words[1].c_str(), nullptr, 10);
    line->to = (unsigned int)std::strtoul(words[2].c_str(), nullptr, 10);

    static const char *const kSticks[4] = {"lx", "ly", "rx", "ry"};
    for (size_t i = 3; i < words.size(); i++)
    {
        const size_t equals = words[i].find('=');
        if (equals == std::string::npos)
        {
            const unsigned short bit = ButtonBit(words[i]);
            if (bit == 0)
            {
                return false;
            }
            line->buttons |= bit;
            continue;
        }

        const std::string key = words[i].substr(0, equals);
        const int value = std::atoi(words[i].c_str() + equals + 1);
        if (key == "tap")
        {
            line->tap = value > 0 ? (unsigned int)value : 0;
        }
        else if (key == "turn")
        {
            line->turn = value > 0 ? (unsigned int)value : 0;
        }
        else
        {
            int stick = 0;
            while (stick < 4 && key != kSticks[stick])
            {
                stick++;
            }
            if (stick == 4)
            {
                return false;
            }
            line->stick[stick] = SDL_clamp(value, 0, 255);
        }
    }
    return true;
}

bool LoadScript(const char *path)
{
    FILE *file = OpenFile(path, "rb");
    if (file == nullptr)
    {
        return false;
    }

    char buffer[512];
    int number = 0;
    bool ok = true;
    while (std::fgets(buffer, sizeof(buffer), file) != nullptr)
    {
        number++;
        std::string text = buffer;
        text = text.substr(0, text.find('#'));
        if (text.find_first_not_of(" \t\r\n") == std::string::npos)
        {
            continue;
        }

        ScriptLine line;
        if (!ParseScriptLine(text, &line))
        {
            SDL_Log("MioPan replay: script line %d not understood", number);
            ok = false;
            continue;
        }
        g_script.push_back(line);
    }
    std::fclose(file);
    return ok;
}

/* ---- the file ---------------------------------------------------------- */

void WriteTick()
{
    const uint32_t count = (uint32_t)g_entries.size();
    bool ok = std::fwrite(&count, sizeof(count), 1, g_file) == 1;
    for (const Entry &entry : g_entries)
    {
        const uint16_t size = (uint16_t)entry.bytes.size();
        ok = ok && std::fwrite(&entry.channel, sizeof(entry.channel), 1, g_file) == 1;
        ok = ok && std::fwrite(&size, sizeof(size), 1, g_file) == 1;
        ok = ok && std::fwrite(entry.bytes.data(), 1, size, g_file) == size;
    }
    if (!ok)
    {
        Fail("could not write", "the recording");
    }
}

bool ReadTick()
{
    uint32_t count = 0;
    g_entries.clear();
    if (std::fread(&count, sizeof(count), 1, g_file) != 1 || count > 65536u)
    {
        return false;
    }
    for (uint32_t i = 0; i < count; i++)
    {
        Entry entry;
        uint16_t size = 0;
        if (std::fread(&entry.channel, sizeof(entry.channel), 1, g_file) != 1 ||
            std::fread(&size, sizeof(size), 1, g_file) != 1)
        {
            return false;
        }
        entry.bytes.resize(size);
        if (std::fread(entry.bytes.data(), 1, size, g_file) != size)
        {
            return false;
        }
        g_entries.push_back(std::move(entry));
    }
    return true;
}

void Start()
{
    static bool started = false;
    if (started)
    {
        return;
    }
    started = true;

    const char *record = Env("MIOPAN_RECORD");
    const char *replay = Env("MIOPAN_REPLAY");
    if (record == nullptr && replay == nullptr)
    {
        return;
    }
    g_fast = Env("MIOPAN_REPLAY_FAST") != nullptr;

    if (replay != nullptr)
    {
        char magic[sizeof(kMagic)];
        g_mode = Mode::Replay;
        g_file = OpenFile(replay, "rb");
        if (g_file == nullptr ||
            std::fread(magic, sizeof(magic), 1, g_file) != 1 ||
            std::memcmp(magic, kMagic, sizeof(magic)) != 0 ||
            std::fread(&g_chapter, sizeof(g_chapter), 1, g_file) != 1)
        {
            Fail("cannot play back", replay);
            return;
        }
        SDL_Log("MioPan replay: playing %s", replay);
        return;
    }

    g_mode = Mode::Record;
    if (MioPan_StepGetDivisions() != 1)
    {
        SDL_Log("MioPan replay: recording at the original rate");
        MioPan_StepSetDivisions(1);
    }
    if (const char *chapter = Env("MIOPAN_RECORD_CHAPTER"))
    {
        g_chapter = std::atoi(chapter);
    }
    if (const char *ticks = Env("MIOPAN_RECORD_TICKS"))
    {
        g_stop_after = (unsigned int)std::strtoul(ticks, nullptr, 10);
    }
    if (const char *script = Env("MIOPAN_RECORD_SCRIPT"))
    {
        if (!LoadScript(script))
        {
            Fail("cannot use the script", script);
            return;
        }
    }
    g_file = OpenFile(record, "wb");
    if (g_file == nullptr ||
        std::fwrite(kMagic, sizeof(kMagic), 1, g_file) != 1 ||
        std::fwrite(&g_chapter, sizeof(g_chapter), 1, g_file) != 1)
    {
        Fail("cannot record to", record);
        return;
    }
    SDL_Log("MioPan replay: recording to %s", record);
}

} // namespace

extern "C" {

void *MioPan_ReplayOpenFile(const char *path, const char *mode)
{
    return OpenFile(path, mode);
}

int MioPan_ReplayActive(void)
{
    return g_mode != Mode::Off ? 1 : 0;
}

int MioPan_ReplayPlaying(void)
{
    return g_mode == Mode::Replay ? 1 : 0;
}

int MioPan_ReplayUnpaced(void)
{
    return g_mode != Mode::Off && g_fast ? 1 : 0;
}

int MioPan_ReplayTicks(void)
{
    static const char *const ticks = Env("MIOPAN_REPLAY_TICKS");

    if (g_mode == Mode::Off)
    {
        return MIOPAN_REPLAY_TICKS_LIVE;
    }
    if (g_mode == Mode::Record || ticks == nullptr)
    {
        return MIOPAN_REPLAY_TICKS_EVEN;
    }
    return std::strcmp(ticks, "live") == 0     ? MIOPAN_REPLAY_TICKS_LIVE
           : std::strcmp(ticks, "random") == 0 ? MIOPAN_REPLAY_TICKS_RANDOM
                                               : MIOPAN_REPLAY_TICKS_EVEN;
}

int MioPan_ReplayDice(int below)
{
    static unsigned int state = 12345u;
    state = state * 1103515245u + 12345u;
    return below > 0 ? (int)((state >> 16) % (unsigned int)below) : 0;
}

void MioPan_ReplayValue(int channel, void *value, int size)
{
    if (g_mode == Mode::Off || g_quitting)
    {
        return;
    }

    if (g_mode == Mode::Record)
    {
        Entry entry;
        entry.channel = (uint16_t)channel;
        entry.bytes.assign((unsigned char *)value, (unsigned char *)value + size);
        g_entries.push_back(std::move(entry));
        return;
    }

    for (Entry &entry : g_entries)
    {
        if (entry.channel == channel && !entry.used &&
            entry.bytes.size() == (size_t)size)
        {
            entry.used = true;
            std::memcpy(value, entry.bytes.data(), (size_t)size);
            /* A mouse or a gyro reports how far it went in the frame: each
             * tick gets its share, and what earlier ones left. */
            if (channel == MIOPAN_REPLAY_MOUSE_LOOK || channel == MIOPAN_REPLAY_AIM_LOOK)
            {
                float *look = static_cast<float *>(value);
                float &due = g_look_due[channel == MIOPAN_REPLAY_AIM_LOOK];
                look[0] *= due;
                look[1] *= due;
                due = 0.0f;
            }
            return;
        }
    }

    /* The run asked for something the recorded one did not: it has already
     * gone another way.  The state log says where.  In a view the recording was
     * not made in it asks for the look every tick, and the mouse on this desk is
     * not the answer. */
    if (channel == MIOPAN_REPLAY_MOUSE_LOOK || channel == MIOPAN_REPLAY_AIM_LOOK)
    {
        std::memset(value, 0, (size_t)size);
    }
    if (g_missing++ == 0)
    {
        SDL_Log("MioPan replay: no recorded value for channel %d at tick %u",
                channel, g_tick);
    }
}

void MioPan_ReplayBeginTick(void)
{
    Start();
    for (float &due : g_look_due)
    {
        due = (MioPan_StepStartsFrame() != 0 ? 0.0f : due) + MioPan_StepDelta();
    }
    if (MioPan_StepStartsFrame() == 0)
    {
        /* Still in the same original frame: the same block again. */
        for (Entry &entry : g_entries)
        {
            entry.used = false;
        }
        return;
    }
    g_tick++;
    if (g_mode == Mode::Off || g_quitting)
    {
        return;
    }

    if (!g_in_play && GPhaseIsActive(GID_STORY_NORMAL) != 0)
    {
        g_in_play = true;
    }
    if (g_in_play)
    {
        g_play_tick++;
    }

    if (g_mode == Mode::Replay)
    {
        if (!ReadTick())
        {
            Quit("end of the recording");
            return;
        }
    }
    else
    {
        g_entries.clear();
    }

    /* Driven by the game's own state, so it lands on the same tick. */
    if (g_chapter >= 0 && !g_chapter_started && GPhaseIsSettled() != 0 &&
        (GPhaseIsActive(GID_TITLE_TOP) != 0 || GPhaseIsActive(GID_TITLE_MENU) != 0) &&
        MioPanEvents::CanStartChapter(nullptr))
    {
        g_chapter_started = true;
        MioPanEvents::StartChapter(g_chapter);
    }
}

void MioPan_ReplayEndTick(void)
{
    MioPan_DrawCheckTick();
    if (g_quitting || MioPan_StepFrame() == 0)
    {
        return;
    }
    MioPan_StateLogTick(g_tick);

    if (g_mode == Mode::Record)
    {
        WriteTick();
        if (g_stop_after != 0 && g_play_tick >= g_stop_after)
        {
            std::fclose(g_file);
            g_file = nullptr;
            Quit("recorded");
        }
        else if (!g_in_play && !g_script.empty() && g_tick >= kLongestBoot)
        {
            Quit("the script never reached normal play: stopped");
        }
    }
}

void MioPan_ReplayScriptPad(unsigned char *rdata)
{
    if (g_mode != Mode::Record || g_script.empty())
    {
        return;
    }

    /* A scripted recording is the script and nothing else. */
    unsigned short held = 0;
    int stick[4] = {127, 127, 127, 127};
    for (const ScriptLine &line : g_script)
    {
        if (line.play != g_in_play)
        {
            continue;
        }
        const unsigned int now = line.play ? g_play_tick : g_tick;
        if (now < line.from || now >= line.to)
        {
            continue;
        }
        const unsigned int at = now - line.from;
        if (line.tap == 0 || at % line.tap < 2)
        {
            held |= line.buttons;
        }
        for (int i = 0; i < 4; i++)
        {
            if (line.stick[i] >= 0)
            {
                stick[i] = line.stick[i];
            }
        }
        if (line.turn != 0)
        {
            const double angle = 6.283185307179586 * (double)(at % line.turn) /
                                 (double)line.turn;
            stick[0] = 127 + (int)(127.0 * SDL_sin(angle));
            stick[1] = 127 - (int)(127.0 * SDL_cos(angle));
        }
    }

    const unsigned short released = (unsigned short)~held;
    rdata[2] = (unsigned char)(released >> 8);
    rdata[3] = (unsigned char)released;
    /* libpad.cpp's layout: right stick in 4 and 5, left in 6 and 7. */
    rdata[4] = (unsigned char)stick[2];
    rdata[5] = (unsigned char)stick[3];
    rdata[6] = (unsigned char)stick[0];
    rdata[7] = (unsigned char)stick[1];

    /* The pressure bytes, in the DualShock 2's order. */
    static const unsigned short kPressure[12] = {
        0x2000, 0x8000, 0x1000, 0x4000, 0x10, 0x20,
        0x40,   0x80,   0x04,   0x08,   0x01, 0x02,
    };
    for (int i = 0; i < 12; i++)
    {
        rdata[8 + i] = (held & kPressure[i]) != 0 ? 0xff : 0;
    }
}

/* ---- the loader's gate ------------------------------------------------- */

void MioPan_ReplayLoaderEnter(void)
{
    if (g_mode == Mode::Off)
    {
        return;
    }
    std::unique_lock<std::mutex> lock(g_gate_lock);
    g_gate.wait(lock, [] { return g_gate_open; });
    g_loader_busy = true;
    g_loader_served++;
}

void MioPan_ReplayLoaderLeave(void)
{
    const std::lock_guard<std::mutex> lock(g_gate_lock);
    g_loader_busy = false;
}

void MioPan_ReplayGateOpen(void)
{
    {
        const std::lock_guard<std::mutex> lock(g_gate_lock);
        g_gate_open = true;
    }
    g_gate.notify_all();
}

void MioPan_ReplayGateClose(void)
{
    const std::lock_guard<std::mutex> lock(g_gate_lock);
    g_gate_open = false;
}

int MioPan_ReplayLoaderBusy(void)
{
    const std::lock_guard<std::mutex> lock(g_gate_lock);
    return g_loader_busy ? 1 : 0;
}

unsigned int MioPan_ReplayLoaderServed(void)
{
    const std::lock_guard<std::mutex> lock(g_gate_lock);
    return g_loader_served;
}

} // extern "C"
