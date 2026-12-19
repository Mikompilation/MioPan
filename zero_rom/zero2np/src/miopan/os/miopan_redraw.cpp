/* ==========================================================================
 *  miopan_redraw.cpp  (drawing an original frame more than once)
 * ======================================================================== */

#include "miopan_redraw.h"

#include "miopan_step.h"

#include <cstring>
#include <vector>

namespace
{

struct Block
{
    void *data = nullptr;           /* the block, or ...                */
    void *const *pointer = nullptr; /* ... where to find its address    */
    unsigned int size = 0;
    bool pose = false;              /* somebody's pose, not drawing     */
    std::vector<unsigned char> saved;   /* before the frame was drawn        */
    std::vector<unsigned char> drawn;   /* as its drawing left it            */
    std::vector<unsigned char> after;   /* now, at the tick drawing it again */
    void *saved_from = nullptr;

    void *Where() const { return pointer != nullptr ? *pointer : data; }

    void Save()
    {
        saved_from = Where();
        if (saved_from != nullptr)
        {
            saved.resize(size);
            std::memcpy(saved.data(), saved_from, size);
        }
        drawn.clear();
    }

    void NoteDrawn()
    {
        if (saved_from != nullptr)
        {
            const unsigned char *now = static_cast<const unsigned char *>(saved_from);
            drawn.assign(now, now + size);
        }
    }
};

/* Blocks are named from static initialisers all over the program, so the list
 * has to exist whenever the first of them runs. */
std::vector<Block> &Blocks()
{
    static std::vector<Block> blocks;
    return blocks;
}

/* The ones that come and go, good for one frame.  Kept for their storage. */
std::vector<Block> g_listed;
size_t g_listed_count = 0;
std::vector<Block> g_listed_before;     /* the whole frame's, while it is asked again */

struct Lister
{
    void (*list)(void);
    bool pose;
};
std::vector<Lister> &Lists()
{
    static std::vector<Lister> lists;
    return lists;
}
bool g_listing_poses = false;

template <class Action>
void ForEach(Action action)
{
    for (Block &block : Blocks())
    {
        action(block);
    }
    for (size_t i = 0; i < g_listed_count; i++)
    {
        action(g_listed[i]);
    }
}

/* Ask for the ones there are now. */
void List()
{
    g_listed_count = 0;
    for (const Lister &lister : Lists())
    {
        g_listing_poses = lister.pose;
        lister.list();
    }
}

bool g_saving = false;  /* a whole frame that may be drawn again is drawing */
bool g_redrawing = false;
bool g_ahead = false;
bool g_saved = false;   /* the last whole frame's state was saved */

int Add(void *data, void *const *pointer, unsigned int size, bool pose)
{
    Block block;
    block.data = data;
    block.pointer = pointer;
    block.size = size;
    block.pose = pose;
    if (g_saving || g_redrawing)
    {
        /* Named by a function that is running for the first time: what it is
         * about to change is still as the frame found it. */
        block.Save();
        block.after = block.saved;
    }
    Blocks().push_back(std::move(block));
    return 1;
}

} // namespace

extern "C" {

int MioPan_RedrawKeep(void *data, unsigned int size)
{
    return Add(data, nullptr, size, false);
}

int MioPan_RedrawKeepHeap(void *const *data, unsigned int size)
{
    return Add(nullptr, data, size, false);
}

int MioPan_RedrawKeepList(void (*list)(void))
{
    Lists().push_back({list, false});
    return 1;
}

int MioPan_RedrawKeepPose(void *data, unsigned int size)
{
    return Add(data, nullptr, size, true);
}

int MioPan_RedrawKeepPoseList(void (*list)(void))
{
    Lists().push_back({list, true});
    return 1;
}

void MioPan_RedrawKeepNow(void *data, unsigned int size)
{
    /* Named twice it would be put back to the wrong side of the drawing. */
    for (size_t i = 0; i < g_listed_count; i++)
    {
        if (g_listed[i].data == data)
        {
            g_listed[i].size = size > g_listed[i].size ? size : g_listed[i].size;
            return;
        }
    }
    if (g_listed_count == g_listed.size())
    {
        g_listed.emplace_back();
    }
    g_listed[g_listed_count].data = data;
    g_listed[g_listed_count].size = size;
    g_listed[g_listed_count].pose = g_listing_poses;
    g_listed_count++;
}

void MioPan_RedrawBegin(int may_redraw)
{
    if (MioPan_StepFrame() != 0)
    {
        g_redrawing = false;
        g_saving = may_redraw != 0;
        g_saved = g_saving;
        if (g_saving)
        {
            List();
            ForEach([](Block &block) { block.Save(); });
        }
        return;
    }

    g_saving = false;
    g_redrawing = true;
    if (!g_saved)
    {
        /* The rate was raised since the last whole frame drew.  There is
         * nothing to go back to, and what was saved some other time must not be
         * put back: draw on from here, and return here. */
        List();
        ForEach([](Block &block) { block.Save(); });
        g_saved = true;
    }
    /* Some phases run logic after they draw, and it may have let a model go.  A
     * block that is not listed any more is somebody else's memory by now. */
    g_listed_before.swap(g_listed);
    const size_t before = g_listed_count;
    List();
    for (size_t i = 0; i < g_listed_count; i++)
    {
        Block &block = g_listed[i];
        block.saved_from = nullptr;
        block.drawn.clear();
        for (size_t k = 0; k < before; k++)
        {
            Block &old = g_listed_before[k];
            if (old.data == block.data && old.size == block.size)
            {
                block.saved.swap(old.saved);
                block.drawn.swap(old.drawn);
                block.saved_from = old.saved_from;
                break;
            }
        }
    }

    ForEach([](Block &block) {
        /* One that has moved since is not the block that was drawn, and what
         * logic has changed since is as it wants it: those stay as they are. */
        const bool same = block.saved_from != nullptr && block.saved_from == block.Where();
        block.saved_from = block.Where();
        if (block.saved_from == nullptr)
        {
            return;
        }
        const unsigned char *now = static_cast<const unsigned char *>(block.saved_from);
        block.after.assign(now, now + block.size);
        if (same && block.drawn.size() == block.size &&
            std::memcmp(block.drawn.data(), now, block.size) == 0)
        {
            std::memcpy(block.saved_from, block.saved.data(), block.size);
        }
    });
}

void MioPan_RedrawEnd(void)
{
    if (g_saving)
    {
        ForEach([](Block &block) { block.NoteDrawn(); });
    }
    g_saving = false;
    if (!g_redrawing)
    {
        return;
    }
    g_redrawing = false;
    g_ahead = false;
    ForEach([](Block &block) {
        if (block.saved_from != nullptr)
        {
            std::memcpy(block.saved_from, block.after.data(), block.size);
        }
    });
}

void MioPan_RedrawAhead(void)
{
    if (!g_redrawing)
    {
        return;
    }
    g_ahead = true;
    ForEach([](Block &block) {
        if (!block.pose && block.saved_from != nullptr)
        {
            std::memcpy(block.saved_from, block.after.data(), block.size);
        }
    });
}

int MioPan_DrawingAhead(void)
{
    return g_ahead ? 1 : 0;
}

int MioPan_Redrawing(void)
{
    return g_redrawing ? 1 : 0;
}

} // extern "C"
