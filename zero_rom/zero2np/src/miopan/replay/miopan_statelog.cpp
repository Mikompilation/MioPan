/* ==========================================================================
 *  miopan_statelog.cpp  (the game state, one row a tick -- miopan_replay.h)
 *
 *  Two kinds of column.  The named ones are values a person can read and a
 *  comparison at another tick rate can allow a tolerance on: where everybody
 *  stands, what they are doing, the camera.  The `save.*` ones are a hash each
 *  of the blocks save_game_data[] lists -- the game's own inventory of the
 *  state that matters -- so a difference nobody thought to log still shows,
 *  under the name of the module it is in.
 * ======================================================================== */

#include "miopan_replay.h"

#include "../miopan_memory.h"
#include "../os/miopan_rand.h"
#include "../../common/variable.h"
#include "../../graphics/graph3d/gra3d.h"
#include "../../ingame/enemy/enemy.h"
#include "../../ingame/event/prg/ev_main.h"
#include "../../main/gphase.h"
#include "../../system/mc/dat/save_data.h"
#include "../../system/pad/pad.h"

#include <SDL3/SDL.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#ifdef _WIN32
extern "C" char __ImageBase;
#endif

namespace
{

const char *const kSaveNames[49] = {
    "IngameWrk", "PlyrWrk", "SisWrk", "SisTrace", "SisAlgoWrk", "SisMotion",
    "PlyrItem", "PlyrFile", "PlyrCrystal", "PlyrLevelGem", "PlyrMemo",
    "PlyrSoulList", "ListCompDispFlg", "EvWrk", "EvCtrlCenter", "EvExeCtrl",
    "EvTalkTbl", "EvTimerCtrl", "EvChangeCtrl", "EvSaveStream",
    "EvSaveObjStream", "EvSavePosStream", "EvSaveEffDither",
    "EvSaveScreenEffect", "DoorCtrl", "PlayData", "PlayTimer", "RoomInInfo",
    "GhostSealDoor", "ev_se", "ev_sis", "ev_ene", "EquipTray", "PowerUp",
    "Filament", "FilmType", "sis_mdl", "photo_dat", "release_J", "release_A",
    "movie_projecter", "ClearPuzzle", "MapSave", "plyr_mdl", "map_bgm",
    "ev_gaze", "MissionSel", "fene_entry", "Costume",
};

FILE *g_log = nullptr;
std::string g_row;
bool g_header = false;

void Put(const char *name, const char *format, ...)
{
    char text[64];
    if (g_header)
    {
        SDL_strlcpy(text, name, sizeof(text));
    }
    else
    {
        va_list args;
        va_start(args, format);
        SDL_vsnprintf(text, sizeof(text), format, args);
        va_end(args);
    }
    if (!g_row.empty())
    {
        g_row += '\t';
    }
    g_row += text;
}

/* Nine digits bring a float back exactly. */
void PutFloat(const char *name, float value)
{
    Put(name, "%.9g", (double)value);
}

void PutVector(const char *prefix, const float *v)
{
    static const char *const kAxes[3] = {".x", ".y", ".z"};
    for (int i = 0; i < 3; i++)
    {
        PutFloat((std::string(prefix) + kAxes[i]).c_str(), v[i]);
    }
}

/* FNV-1a, a word at a time.  Some blocks hold pointers, and where the
 * emulated RAM and the program are loaded changes every run.  One into the RAM
 * goes in as the place it points to; one into the program only as that, since
 * the place is another after every build and builds are what gets compared. */
uint64_t HashBlock(const unsigned char *data, int size)
{
    const uintptr_t ram = (uintptr_t)MioPan_GetHostPointer(0x00400000);
    const uintptr_t ram_size = 0x05000000u - 0x00400000u;
#ifdef _WIN32
    const uintptr_t image = (uintptr_t)&__ImageBase;
#else
    const uintptr_t image = (uintptr_t)&g_log & ~(uintptr_t)0xffffffu;
#endif
    const uintptr_t image_size = 0x20000000u;

    uint64_t hash = 1469598103934665603ull;
    for (int at = 0; at < size; at += 8)
    {
        uint64_t word = 0;
        std::memcpy(&word, data + at, (size_t)SDL_min(8, size - at));
        if (word - ram < ram_size)
        {
            word = 0x1000000000000000ull | (word - ram);
        }
        else if (word - image < image_size)
        {
            word = 0x2000000000000000ull;
        }
        hash = (hash ^ word) * 1099511628211ull;
        hash ^= hash >> 32;
    }
    return hash;
}

const char *PhaseName()
{
    /* The phases the comparison cares to tell apart; the rest are "other". */
    static const struct
    {
        GPHASE_ID_ENUM id;
        const char *name;
    } kPhases[] = {
        {GID_STORY_NORMAL, "normal"},   {GID_STORY_DAMAGE, "damage"},
        {GID_STORY_DOOR_OPEN, "door"},  {GID_STORY_SCENE, "scene"},
        {GID_STORY_MOVIE, "movie"},     {GID_STORY_PHOTO, "photo"},
        {GID_STORY_MENU, "menu"},       {GID_STORY_MAP, "map"},
        {GID_STORY_PAUSE, "pause"},     {GID_EVENTMSG_DISP, "message"},
        {GID_EVENTFILE_DISP, "file"},   {GID_STORY_ENE_DEAD, "ghostdead"},
        {GID_STORY_NOWLOADING, "load"}, {GID_STORY_PUZZLE, "puzzle"},
        {GID_STORY_EFFECT, "effect"},   {GID_TITLE_MODE, "title"},
    };
    for (const auto &phase : kPhases)
    {
        if (GPhaseIsActive(phase.id) != 0)
        {
            return phase.name;
        }
    }
    return "other";
}

void PutUnit(const std::string &who, const PLCMN_WRK &unit)
{
    PutVector((who + ".pos").c_str(), unit.mbox.pos);
    PutFloat((who + ".rot").c_str(), unit.mbox.rot[1]);
    Put((who + ".mode").c_str(), "%d", unit.mode);
    Put((who + ".hp").c_str(), "%d", unit.st.hp);
    Put((who + ".mvsta").c_str(), "%llx", (unsigned long long)unit.st.mvsta);
    Put((who + ".room").c_str(), "%d", unit.pr_info.room_id);
}

void PutGhost(int i)
{
    const ENE_WRK &ghost = ene_wrk[i];
    const std::string who = "ene" + std::to_string(i);
    Put((who + ".status").c_str(), "%d", ghost.status);
    Put((who + ".type").c_str(), "%d", ghost.type); /* 2 = cannot attack */
    Put((who + ".no").c_str(), "%d", ghost.dat_no);
    Put((who + ".act").c_str(), "%d", ghost.act_no);
    Put((who + ".anime").c_str(), "%d", ghost.anime_no);
    Put((who + ".hp").c_str(), "%d", ghost.st.hp);
    Put((who + ".sta").c_str(), "%llx", (unsigned long long)ghost.st.sta);
    Put((who + ".job").c_str(), "%d", ghost.alg.job_no);
    Put((who + ".script").c_str(), "%lld",
        ghost.status == ENE_STATUS_ACT
            ? (long long)(ghost.alg.comm_add.wrk - ghost.alg.comm_add_top) : 0ll);
    Put((who + ".atk").c_str(), "%d", ghost.atk_tm);
    Put((who + ".alpha").c_str(), "%d", ghost.tr_rate);
    PutFloat((who + ".wait").c_str(), ghost.alg.wait_time);
    PutVector((who + ".pos").c_str(), ghost.mbox.pos);
    PutFloat((who + ".rot").c_str(), ghost.mbox.rot[1]);
}

void BuildRow(unsigned int tick)
{
    g_row.clear();
    Put("tick", "%u", tick);
    Put("phase", "%s", PhaseName());
    Put("rand", "%llx", MioPan_RandState());
    Put("pad", "%x", pad[0].now);
    /* What code that counts presses and holds is told. */
    Put("pad.one", "%x", pad[0].one);
    Put("pad.rpt", "%x", pad[0].rpt);
    Put("pad.stick", "%d%d%d%d", GetPadAnalogRpt(0), GetPadAnalogRpt(1),
        GetPadAnalogRpt(2), GetPadAnalogRpt(3));
    Put("pad.held", "%016llx",
        (unsigned long long)HashBlock((const unsigned char *)pad[0].cnt, sizeof(pad[0].cnt)));
    Put("pad.dir", "%d,%d,%d", pad[0].an_dir[0], pad[0].an_cnt[0], pad[0].rpt_time);

    PutUnit("mio", plyr_wrk.cmn_wrk);
    Put("mio.anime", "%d", plyr_wrk.anime_no);
    PutFloat("mio.pitch", plyr_wrk.frot_x);
    PutFloat("mio.charge", plyr_wrk.charge_rate);
    PutUnit("mayu", sis_wrk.cmn_wrk);
    Put("mayu.on", "%d", sis_wrk.on);
    Put("mayu.anime", "%d", sis_wrk.anime_no);

    PutVector("cam.eye", gra3dcamGetPosition());
    PutVector("cam.at", gra3dcamGetTarget());
    PutFloat("cam.fov", gra3dcamGetFov());

    Put("ev.step", "%d", ev_wrk.step);
    Put("ev.no", "%d", ev_wrk.ev_no);
    Put("ev.wait", "%d", ev_wrk.wait_flg);

    for (int i = 0; i < ENE_WRK_MAX; i++)
    {
        PutGhost(i);
    }

    for (int i = 0; i < 49 && save_game_data[i] != nullptr; i++)
    {
        const std::string name = std::string("save.") + kSaveNames[i];
        if (g_header)
        {
            Put(name.c_str(), "");
            continue;
        }
        MC_SAVE_DATA block = {};
        save_game_data[i](&block);
        Put(name.c_str(), "%016llx",
            block.addr != nullptr && block.size > 0
                ? (unsigned long long)HashBlock(block.addr, block.size) : 0ull);
    }
    g_row += '\n';
}

} // namespace

extern "C" void MioPan_StateLogTick(unsigned int tick)
{
    static bool opened = false;
    if (!opened)
    {
        opened = true;
        const char *path = SDL_getenv("MIOPAN_STATE_LOG");
        if (path == nullptr || path[0] == '\0')
        {
            return;
        }
        g_log = static_cast<FILE *>(MioPan_ReplayOpenFile(path, "wb"));
        if (g_log == nullptr)
        {
            SDL_Log("MioPan replay: cannot write the state log %s", path);
            return;
        }
        g_header = true;
        BuildRow(tick);
        std::fwrite(g_row.data(), 1, g_row.size(), g_log);
        g_header = false;
    }
    if (g_log == nullptr)
    {
        return;
    }
    BuildRow(tick);
    std::fwrite(g_row.data(), 1, g_row.size(), g_log);
    std::fflush(g_log);
}
