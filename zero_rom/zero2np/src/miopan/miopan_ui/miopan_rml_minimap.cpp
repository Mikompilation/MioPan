#include "miopan_rml_minimap.h"
#include "miopan_rml_menu_art.h"
#include "miopan_rml_sprite.h"

#include "../io/miopan_fileload.h"
#include "../miopan_config.h"

#include "../../graphics/graph2d/fade.h"
#include "../../ingame/menu/ghost_seal_door.h"
#include "../../ingame/menu/menu_map.h"
#include "../../ingame/menu/plyr_room_info.h"
#include "../../ingame/menu/tim_dat/door_point_dat.h"
#include "../../ingame/menu/tim_dat/ghost_seal_door_dat.h"
#include "../../ingame/menu/tim_dat/map_room_dat.h"
#include "../../ingame/menu/tim_dat/map_size_dat.h"
#include "../../ingame/menu/tim_dat/menu_map_dat.h"
#include "../../ingame/menu/tim_dat/menu_map_mapdata_dat.h"
#include "../../ingame/menu/tim_dat/save_point_dat.h"
#include "../../ingame/plyr/player.h"
#include "../../system/eeiop/cddat.h"
#include "../../system/os/system.h"

#include <RmlUi/Core.h>

#include <SDL3/SDL_log.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

namespace
{
constexpr const char *kDocumentPath = "resources/rml/minimap.rml";

using MioPanRmlMenuArt::ArtIn;
using MioPanRmlMenuArt::Scale;

/* The window, as minimap.rcss sizes it, and how many dp one unit of a sheet
 * takes in it.  The Map page shows a sheet at 1.25 or 1.5, and at twice that. */
constexpr float kWindowW = 132.0f;
constexpr float kWindowH = 104.0f;
constexpr float kZoom    = 1.15f;

/* Mio's arrow, against its size on the Map page: the page's would cover half
 * the window.  It turns about (24, 44) of the sprite, as MenuMapPlyrPosDisp()
 * turns it. */
constexpr float kArrowSize   = 0.6f;
constexpr float kArrowPivotX = 24.0f;
constexpr float kArrowPivotY = 44.0f;

/* menu_map_tex[]: the marks menu_map.c takes from it. */
constexpr int kTexPlayer   = 0x19;
constexpr int kTexSave     = 0x1c;
constexpr int kTexSealMark = 0x2c;
/* A door's sprite by its door_type_label, 5 and up being pairs of the first
 * four, and what a ghost's seal makes of it. */
constexpr int kTexDoor[5]   = {0x27, 0x26, 0x29, 0x2b, 0x2d};
constexpr int kTexSealed[4] = {0x25, 0x24, 0x28, 0x2a};

/* A file of the game's, kept once read: the images made from it are looked up
 * by its address. */
using Pak = std::vector<unsigned char>;

struct MinimapState
{
    Rml::ElementDocument *document = nullptr;
    Rml::Element *window = nullptr;
    Rml::Element *sheet = nullptr;
    Rml::Element *player = nullptr;

    std::map<int, Pak> paks;

    /* What the sheet was last built from. */
    unsigned long long shown = 0;
    int map_label = -1;
    int room = -1;
    int marks_file = -1;

    float x = 0.0f;
    float y = 0.0f;
    float turn = 0.0f;
    float opacity = -1.0f;
    bool placed = false;

    bool visible = false;
    bool requested = false;
};

MinimapState g_minimap;

bool ReadFile(int file, Pak &data)
{
    if (file < 0 || file >= GetFileNum())
    {
        return false;
    }
    const unsigned int raw_size = GetFileSize(file);
    const bool compressed = cddatIsCmpFile(file) != 0;
    const unsigned int stored_size = compressed ? GetFileCmpSize(file) : raw_size;
    if (raw_size == 0 || stored_size == 0 || raw_size > 16 * 1024 * 1024 ||
        stored_size > 16 * 1024 * 1024)
    {
        return false;
    }
    /* The names a loose copy of the file has: X.PK2, and X_PK2.cmp packed. */
    char raw_name[256];
    GetFileNameBuffer(file, raw_name);
    std::string stored_name = raw_name;
    if (compressed)
    {
        const auto dot = stored_name.find_last_of('.');
        if (dot != std::string::npos)
        {
            stored_name[dot] = '_';
        }
        stored_name += ".cmp";
    }
    data.resize(std::max(raw_size, stored_size));
    MioPan_FileLoadReq req{};
    req.request_size = req.wrk_size = (int)stored_size;
    req.start_sector = GetFileStartSector(file);
    req.cmp_file_name = stored_name.c_str();
    req.raw_file_name = raw_name;
    req.raw_size = raw_size;
    req.is_cmp = compressed;
    req.file_no = file;
    return MioPan_FileLoadReadData(&req, data.data(), nullptr) != 0;
}

/* The file, read the first time it is asked for.  One that cannot be read is
 * remembered as empty rather than tried again every tick. */
const Pak &GetPak(int file)
{
    const auto known = g_minimap.paks.find(file);
    if (known != g_minimap.paks.end())
    {
        return known->second;
    }
    Pak &pak = g_minimap.paks[file];
    if (!ReadFile(file, pak))
    {
        SDL_Log("MioPan minimap: could not read file %d", file);
        pak.clear();
    }
    return pak;
}

/* `sprite` at x, y of the sheet, in the sheet's own units. */
std::string OnSheet(const Pak &pak, const SPRT_DAT &sprite, float x, float y,
                    MioPanRmlSprite::Look look = {})
{
    if (pak.empty())
    {
        return std::string();
    }
    look.size = pak.size();
    return ArtIn(Scale{kZoom, kZoom}, (uintptr_t)pak.data(), sprite, x, y, sprite.w,
                 sprite.h, look);
}

/* The sheet she is on, or -1.  GetPlyrMapLabel() reports a place without one --
 * the forest path -- on every call, which is every tick here, so the same
 * table is walked here instead. */
int PlayerSheet()
{
    for (int i = 0; area_map_tbl[i].area_label != -1; i++)
    {
        if (area_map_tbl[i].area_label == GetPlyrAreaNo() &&
            (GetPlyrAreaNo() < 13 || area_map_tbl[i].floor_label == GetPlyrFloor()))
        {
            return area_map_tbl[i].map_label;
        }
    }
    return -1;
}

bool Seen(int room)
{
    return room >= 0 && GetRoomInfo(room) == 1;
}

/* MenuMapMapDisp()'s test: on the grounds' sheet a building also waits for
 * Mio to have been inside. */
bool Drawn(const ROOM_INFO_DAT &room, int map_label)
{
    return room.map_label == map_label && Seen(room.room_label) &&
           (map_label != 0 || MenuMapCheckHouseCondition(room.room_label) != 0);
}

/* The room she is in, and those the page lights with it. */
std::string Rooms(const Pak &pak, int map_label, int current)
{
    int group = 0;
    for (int i = 0; room_info_dat[i].map_label != -1; i++)
    {
        if (room_info_dat[i].room_label == current)
        {
            group = room_info_dat[i].room_group_label;
            break;
        }
    }

    std::string dark;
    std::string lit;
    for (int i = 0; room_info_dat[i].map_label != -1; i++)
    {
        const ROOM_INFO_DAT &room = room_info_dat[i];
        if (!Drawn(room, map_label))
        {
            continue;
        }
        const SPRT_DAT &sprite = menu_map_mapdata_tex[room.room_tex_label];
        MioPanRmlSprite::Look look;
        if (room.room_label == current || (group != 0 && room.room_group_label == group))
        {
            look.r = 0xf2;
            look.g = 0x96;
            look.b = 0x58;
            lit += OnSheet(pak, sprite, sprite.x, sprite.y, look);
        }
        else
        {
            look.r = look.g = look.b = 0;
            dark += OnSheet(pak, sprite, sprite.x, sprite.y, look);
        }
    }
    /* The lit ones over every silhouette. */
    return dark + lit;
}

std::string SavePoints(const Pak &marks, int map_label)
{
    std::string rml;
    for (int i = 0; map_save_point[i].map_label != -1; i++)
    {
        const MAP_SAVE_POINT &point = map_save_point[i];
        if (point.map_label == map_label && Seen(point.room_label))
        {
            rml += OnSheet(marks, menu_map_tex[kTexSave], point.x, point.y);
        }
    }
    return rml;
}

/* A door as MenuMapDoorDisp() draws it: one leaf, or two of the same sprite
 * side by side; sealed by a ghost, in the sealed sprite, with the mark over
 * it until the seal is known. */
std::string Doors(const Pak &marks, int map_label)
{
    std::string rml;
    std::string seals;
    const MAP_DOOR_POINT *door = menu_map_door_data[map_label];
    if (door == nullptr)
    {
        return rml;
    }
    MioPanRmlSprite::Look look;
    look.additive = true;
    for (; door->room_label1 != -1 || door->room_label2 != -1; door++)
    {
        const int type = door->door_type_label;
        /* 9 is a door the map leaves out. */
        if (type < 0 || type > 8 || (!Seen(door->room_label1) && !Seen(door->room_label2)))
        {
            continue;
        }
        const bool two = type >= 5;
        const int shape = two ? type - 5 : type;
        const int seal = door->ghost_seal_door_label;
        const int state = seal != -1 ? GetGhostSealDoorState(seal) : 0;
        const bool sealed = state != 0 && state != 3 && shape < 4;
        const SPRT_DAT &leaf = menu_map_tex[sealed ? kTexSealed[shape] : kTexDoor[shape]];
        const float w = leaf.w;
        const float h = leaf.h;
        /* The second leaf runs on from the first: across, down, or along
         * either diagonal. */
        const float first_x = two && shape == 2 ? w : 0.0f;
        rml += OnSheet(marks, leaf, door->x + first_x, door->y, look);
        if (two)
        {
            rml += OnSheet(marks, leaf, door->x + (shape == 0 || shape == 3 ? w : 0.0f),
                           door->y + (shape != 0 ? h : 0.0f), look);
        }
        if (sealed && state == 1)
        {
            seals += OnSheet(marks, menu_map_tex[kTexSealMark],
                             ghost_seal_door_data[seal].pos_x,
                             ghost_seal_door_data[seal].pos_y);
        }
    }
    return rml + seals;
}

/* Everything the sheet's look hangs on, so it is only built again when some of
 * it changed: a room seen, a door unsealed, another room or sheet. */
unsigned long long Fingerprint(int map_label, int room, int marks_file)
{
    unsigned long long hash = 1469598103934665603ull;
    auto mix = [&hash](int value) {
        hash ^= (unsigned)value;
        hash *= 1099511628211ull;
    };
    mix(map_label);
    mix(room);
    mix(marks_file);
    for (int i = 0; room_info_dat[i].map_label != -1; i++)
    {
        mix(Seen(room_info_dat[i].room_label) ? 1 : 0);
    }
    for (int i = 0; i < GHOST_SEAL_DOOR_MAX_NUM; i++)
    {
        mix(GetGhostSealDoorState(i));
    }
    return hash;
}

void BuildPlayer(const Pak &marks)
{
    const SPRT_DAT &arrow = menu_map_tex[kTexPlayer];
    MioPanRmlSprite::Look look;
    look.size = marks.size();
    g_minimap.player->SetInnerRML(
        marks.empty() ? std::string()
                      : ArtIn(Scale{kArrowSize, kArrowSize}, (uintptr_t)marks.data(),
                              arrow, -kArrowPivotX, -kArrowPivotY, arrow.w, arrow.h, look));
}

/* The sheet moves under the window's middle, where the arrow turns. */
void Place(float x, float y, float turn)
{
    if (!g_minimap.placed || x != g_minimap.x || y != g_minimap.y)
    {
        char value[80];
        std::snprintf(value, sizeof(value), "translate(%.2fdp, %.2fdp)",
                      kWindowW * 0.5f - x * kZoom, kWindowH * 0.5f - y * kZoom);
        g_minimap.sheet->SetProperty("transform", value);
    }
    if (!g_minimap.placed || turn != g_minimap.turn)
    {
        char value[48];
        std::snprintf(value, sizeof(value), "rotate(%.2fdeg)", turn);
        g_minimap.player->SetProperty("transform", value);
    }
    g_minimap.x = x;
    g_minimap.y = y;
    g_minimap.turn = turn;
    g_minimap.placed = true;
}

/* The game's fades cover its own picture, and this is over it: go with them. */
void FollowFade()
{
    const float opacity = 1.0f - (float)std::min<int>(fade_ctrl.alpha, 0x80) / 128.0f;
    if (opacity != g_minimap.opacity)
    {
        char value[24];
        std::snprintf(value, sizeof(value), "%.3f", opacity);
        g_minimap.window->SetProperty("opacity", value);
        g_minimap.opacity = opacity;
    }
}
}

namespace MioPanRmlMinimap
{
bool Init(Rml::Context *context)
{
    if (context == nullptr)
    {
        return false;
    }
    g_minimap.document = context->LoadDocument(kDocumentPath);
    if (g_minimap.document == nullptr)
    {
        SDL_Log("MioPan RmlUi: could not load %s", kDocumentPath);
        return false;
    }
    g_minimap.window = g_minimap.document->GetElementById("window");
    g_minimap.sheet = g_minimap.document->GetElementById("sheet");
    g_minimap.player = g_minimap.document->GetElementById("player");
    if (g_minimap.window == nullptr || g_minimap.sheet == nullptr ||
        g_minimap.player == nullptr)
    {
        SDL_Log("MioPan RmlUi: %s is missing its elements", kDocumentPath);
        g_minimap.document->Close();
        g_minimap = MinimapState();
        return false;
    }
    return true;
}

void Shutdown()
{
    g_minimap = MinimapState();
}

void Frame()
{
    if (g_minimap.visible && !g_minimap.requested)
    {
        g_minimap.document->Hide();
        g_minimap.visible = false;
    }
    g_minimap.requested = false;
}
}

extern "C" void MioPan_RmlMinimapShow(void)
{
    /* With the Camera Obscura up the picture is the viewfinder's. */
    if (g_minimap.document == nullptr || miopan_config.game.minimap == 0 ||
        PlayerModeIsFinder() != 0)
    {
        return;
    }
    const int map_label = PlayerSheet();
    if (map_label < 0 || map_label >= (int)(sizeof(map_info_dat) / sizeof(map_info_dat[0])))
    {
        return;     /* nowhere the game has a map of */
    }

    /* Between two rooms, in a doorway, she is in neither: keep the last. */
    int room = GetPlyrRoomLabel();
    if (room == -1 && map_label == g_minimap.map_label)
    {
        room = g_minimap.room;
    }

    const int marks_file = MENU_MAP_PK2 + GetLanguage();
    const unsigned long long look = Fingerprint(map_label, room, marks_file);
    if (look != g_minimap.shown)
    {
        const Pak &sheet = GetPak(map_info_dat[map_label].map_tex_id);
        const Pak &marks = GetPak(marks_file);
        g_minimap.sheet->SetInnerRML(Rooms(sheet, map_label, room) +
                                     SavePoints(marks, map_label) + Doors(marks, map_label));
        if (marks_file != g_minimap.marks_file)
        {
            BuildPlayer(marks);
        }
        g_minimap.shown = look;
        g_minimap.map_label = map_label;
        g_minimap.room = room;
        g_minimap.marks_file = marks_file;
    }

    float x = 0.0f;
    float y = 0.0f;
    ChangeWorldPosToWinPos(&x, &y, map_label, plyr_wrk.cmn_wrk.mbox.pos, 0);
    const float normal = map_scall_dat[map_label].normal;
    Place(x / normal, y / normal, plyr_wrk.cmn_wrk.mbox.rot[1] * 180.0f / 3.1415925f);
    FollowFade();

    g_minimap.requested = true;
    if (!g_minimap.visible)
    {
        g_minimap.document->Show(Rml::ModalFlag::None, Rml::FocusFlag::None);
        g_minimap.visible = true;
    }
}
