// FILE: /home/zero_rom/zero2np/src/system/pad/pad.c
//
// Controller pad subsystem.  The host build feeds the same button counters,
// action tables, and key_now/key_bak mapping that the reconstructed game code
// expects, while the raw controller report comes from the SDK scePad shim.
//
// Reconstructed from the Feb 6 2004 prototype (SLES_523.84).

#include "pad.h"

#include "../../common/variable.h"
#include "../../sdk/libpad.h"
#include "../../miopan/os/miopan_redraw.h" // PORT: MioPan_Redrawing
#include "../../miopan/os/miopan_step.h"   // PORT: MioPan_StepFrame
#include "../../miopan/replay/miopan_replay.h" // PORT: MioPan_ReplayActive

#include <mathf.h>
#include <string.h>

u_short sce_pad[16] = {
    0x1000, 0x4000, 0x8000, 0x2000,
    0x0010, 0x0040, 0x0080, 0x0020,
    0x0004, 0x0001, 0x0008, 0x0002,
    0x0800, 0x0100, 0x0200, 0x0400,
};

typedef struct
{
    u_char rpt_flg[4];
    int    analog_timer[4];
} ANALOG_PAD_CTRL;

ANALOG_PAD_CTRL analog_pad_ctrl;

u_short **paddat = paddat_m[0];
u_char  **pushdat = pushdat_m[0];

#define PAD_ANALOG_CENTER    0x80
#define PAD_ANALOG_THRESHOLD 60

static int PadAbs(int x)
{
    return x < 0 ? -x : x;
}

int InitPad(void)
{
    PAD_STRUCT *psp;
    int i;
    int j;
    int loop;
    int port_slot[2][2] = {
        { 0, 0 },
        { 1, 0 },
    };

    scePadInit(0);

    for (i = 0, psp = pad; i < 2; i++, psp++)
    {
        psp->port = port_slot[i][0];
        psp->slot = port_slot[i][1];
        psp->now = 0;
        psp->old = 0;
        psp->one = 0;
        psp->rpt = 0;
        psp->rpt_time = 0;
        psp->flags = 2;
        psp->step = 99;
        psp->id = 0x79;

        for (loop = 0; loop < 6; loop++)
        {
            psp->pad_direct[loop] = 0;
        }

        scePadPortOpen(psp->port, psp->slot, psp->pad_dma_buf);
    }

    for (i = 0; i < 2; i++)
    {
        PadClearCount(i);

        for (j = 0; j < 16; j++)
        {
            pad[i].cnt[j] = 0;
            pad[i].cnt_bak[j] = 0;
        }
    }

    return 0;
}

int padIsConnected(int iId)
{
    if (iId < 0 || iId >= 2)
    {
        return 0;
    }

    return (pad[iId].flags & 1) != 0;
}

int GetPadDUALSHOCK2(int iId)
{
    if (iId < 0 || iId >= 2)
    {
        return 0;
    }

    return pad[iId].id == 0x79 ? 1 : 0;
}

int GetPadStateStable(int iId)
{
    int state;

    if (iId < 0 || iId >= 2)
    {
        return 0;
    }

    state = scePadGetState(pad[iId].port, pad[iId].slot);
    return state == scePadStateStable || state == scePadStateFindCTP1;
}

int PadSyncCallback(void)
{
    int state;
    int p_id;
    int pad_type;
    PAD_STRUCT *psp;

    pad_type = opt_wrk.pad_type;
    if (pad_type < 0 || pad_type >= 3)
    {
        pad_type = 0;
    }
    paddat = paddat_m[pad_type];
    pushdat = pushdat_m[pad_type];

    for (psp = pad, p_id = 0; p_id < 2; psp++, p_id++)
    {
        state = scePadGetState(psp->port, psp->slot);

        if (state == scePadStateDiscon)
        {
            psp->step = 0;
            psp->flags &= (char)0xfe;
            PadClearCount(p_id);
            continue;
        }

        psp->flags |= 1;

        if (state == scePadStateStable || state == scePadStateFindCTP1)
        {
            psp->step = 99;
            PadReadFunc(psp, p_id);

            if ((psp->pad_direct[0] & 0x80) != 0)
            {
                psp->pad_direct[0] &= 1;
                scePadSetActDirect(psp->port, psp->slot, psp->pad_direct);
            }
        }
    }

    return 0;
}

/* --------------------------------------------------------------------------
 *  PORT: more than one tick to an original frame (miopan/os/miopan_step.h)
 *
 *  Everything counted here -- how long a button has been down, when it repeats,
 *  that it was not down a frame ago -- is counted in original frames, so the
 *  ROM's code below runs in the ticks that complete one and finds its state as
 *  it left it.  What was pressed in between is added to what it reads: a tap
 *  shorter than the frame is seen, once.
 *
 *  The ticks in between get the sticks and what is held as they are now, and no
 *  presses: `one` and `rpt` are 0 and no count reads 1.
 * ------------------------------------------------------------------------ */
static PAD_STRUCT pad_at_frame[2];  /* as the last whole frame left it       */
static u_short    pad_pressed[2];   /* down at any tick since                */
static u_char     pad_between[2];   /* a tick has been taken since           */

/* How much of the frame had passed when the shutter was pressed, 1 if it was not.
 * The shot is taken when the frame completes, where it was aimed when the button
 * went down: what the player turns in the rest of the frame is not its business.
 * A replay's buttons are down for the whole of a frame, so it has no such moment. */
static float pad_shutter_at = 1.0f;

static void PadNoteShutter(const PAD_STRUCT *psp)
{
    static const int shutter[] = {13, 14, 16};      /* see PlyrPhotoChk2() */

    if (psp != &pad[0] || pad_shutter_at < 1.0f || plyr_wrk.cmn_wrk.mode != 6 ||
        MioPan_ReplayActive() != 0)
    {
        return;
    }
    for (int n : shutter)
    {
        const ptrdiff_t button = paddat[n] - pad[0].cnt;

        if (button >= 0 && button < 16 && (sce_pad[button] & psp->now) != 0 &&
            pad_at_frame[0].cnt[button] == 0)
        {
            pad_shutter_at = MioPan_StepProgress();
        }
    }
}

float PadShutterShare(float share)
{
    return share < pad_shutter_at ? share : pad_shutter_at;
}

static int PadReadBetweenFrames(PAD_STRUCT *psp, int p_id)
{
    u_char r_data[32];
    int    i;

    if (pad_between[p_id] == 0)
    {
        pad_at_frame[p_id] = *psp;
        pad_pressed[p_id]  = 0;
        pad_between[p_id]  = 1;
        pad_shutter_at     = p_id == 0 ? 1.0f : pad_shutter_at;
    }

    psp->one = 0;
    psp->rpt = 0;

    if (scePadRead(psp->port, psp->slot, r_data) == 0 || r_data[0] != 0 ||
        psp->id != r_data[1])
    {
        /* The whole frame's read is the one that deals with it. */
        return 0;
    }

    psp->now = 0xffff ^ ((u_short)((r_data[2] << 8) | r_data[3]));
    pad_pressed[p_id] |= psp->now;
    PadNoteShutter(psp);

    for (i = 0; i < 16; i++)
    {
        if ((sce_pad[i] & psp->now) == 0)
        {
            psp->cnt[i] = 0;
        }
        else if (psp->cnt[i] < 2)
        {
            psp->cnt[i] = 2;
        }
    }

    if (psp->id == 0x79)
    {
        memcpy(psp->analog, &r_data[4], 4);
        memcpy(psp->push, &r_data[8], 12);
        SetAnlgInfo(psp, p_id);
    }
    return 0;
}

/* Back to the last whole frame, but for the rumble, which the game asks for
 * whenever it likes.  Answers what has been down since. */
static u_short PadResumeFrame(PAD_STRUCT *psp, int p_id)
{
    u_char direct[sizeof(psp->pad_direct)];

    if (pad_between[p_id] == 0)
    {
        pad_shutter_at = p_id == 0 ? 1.0f : pad_shutter_at;
        return 0;
    }
    pad_between[p_id] = 0;

    memcpy(direct, psp->pad_direct, sizeof(direct));
    *psp = pad_at_frame[p_id];
    memcpy(psp->pad_direct, direct, sizeof(direct));
    return pad_pressed[p_id];
}

int PadReadFunc(PAD_STRUCT *psp, int p_id)
{
    u_short pressed;                                                /* PORT */
    char r_data[32];
    int i;
    int j;

    if (psp == 0 || p_id < 0 || p_id >= 2)
    {
        return 0;
    }

    if (MioPan_StepFrame() == 0)                                    /* PORT */
    {
        return PadReadBetweenFrames(psp, p_id);
    }
    pressed = PadResumeFrame(psp, p_id);

    psp->old = psp->now;

    if (scePadRead(psp->port, psp->slot, (u_char *)r_data) == 0)
    {
        psp->now = 0;
        PadClearCount(p_id);
        return 0;
    }

    if (r_data[0] != 0)
    {
        psp->now = 0;
        PadClearCount(p_id);
        return 0;
    }

    if (psp->id != 0 && psp->id != r_data[1])
    {
        psp->step = 0;
        return 0;
    }

    psp->now = 0xffff ^ ((u_short)(((u_char)r_data[2] << 8) | (u_char)r_data[3]));
    psp->now |= pressed;                                            /* PORT */
    psp->one = psp->now & (psp->now ^ psp->old);
    psp->rpt = psp->one;
    psp->id = r_data[1];

    if (psp->now == psp->old)
    {
        psp->rpt_time++;
        if (psp->rpt_time > 9)
        {
            psp->rpt = psp->now;
            psp->rpt_time = 5;
        }
    }
    else
    {
        psp->rpt_time = 0;
    }

    for (i = 0; i < 16; i++)
    {
        pad[p_id].cnt_bak[i] = pad[p_id].cnt[i];

        if ((sce_pad[i] & psp->now) != 0)
        {
            if (pad[p_id].cnt[i] != 0xffff)
            {
                pad[p_id].cnt[i]++;
            }
        }
        else
        {
            pad[p_id].cnt[i] = 0;
        }
    }

    if ((psp->id & 0xf0) == 0x70)
    {
        for (j = 0; j < 4; j++)
        {
            psp->analog[j] = (u_char)r_data[j + 4];
        }
    }

    if (psp->id == 0x79)
    {
        for (j = 0; j < 12; j++)
        {
            psp->push[j] = (u_char)r_data[j + 8];
        }

        SetAnlgInfo(psp, p_id);
    }
    return 0;
}

void SetAnlgInfo(PAD_STRUCT *psp, int p_id)
{
    float rot;
    short int pad_x;
    short int pad_y;
    u_char i;
    u_char dir_old;

    if (psp == 0 || p_id < 0 || p_id >= 2)
    {
        return;
    }

    for (i = 0; i < 2; i++)
    {
        dir_old = psp->an_dir[i];
        psp->an_cnt_bak[i] = psp->an_cnt[i];
        psp->an_dir_bak[i] = psp->an_dir[i];
        psp->an_rot_bak[i] = psp->an_rot[i];

        if (i == 0)
        {
            pad_y = (short int)(pad[p_id].analog[2] - PAD_ANALOG_CENTER);
            pad_x = (short int)(PAD_ANALOG_CENTER - pad[p_id].analog[3]);
        }
        else
        {
            pad_y = (short int)(pad[p_id].analog[0] - PAD_ANALOG_CENTER);
            pad_x = (short int)(PAD_ANALOG_CENTER - pad[p_id].analog[1]);
        }

        if (PadAbs(pad_y) >= PAD_ANALOG_THRESHOLD ||
            PadAbs(pad_x) >= PAD_ANALOG_THRESHOLD)
        {
            rot = atan2f((float)pad_y, (float)pad_x);
            psp->an_dir[i] = (u_char)(((int)((rot + 3.1415927f + 0.39269909f) /
                                             0.78539819f) % 8) + 4);

            if (psp->an_dir[i] > 7)
            {
                psp->an_dir[i] -= 8;
            }

            psp->an_rot[i] = rot;

            if (psp->an_dir[i] == dir_old)
            {
                psp->an_cnt[i]++;
            }
            else
            {
                psp->an_cnt[i] = 0;
            }
        }
        else
        {
            psp->an_dir[i] = 0xff;
            psp->an_cnt[i] = 0;
        }
    }
}

u_short VibrateRequest(u_short p_id, u_short act1, u_short act2)
{
    PAD_STRUCT *psp;

    if (p_id >= 2 || MioPan_Redrawing() != 0)   /* PORT: asked once a frame */
    {
        return 0;
    }

    psp = &pad[p_id];
    psp->pad_direct[0] = (u_char)(act1 | 0x80);
    psp->pad_direct[1] = (u_char)act2;
    return 0;
}

u_short VibrateRequest1(u_short p_id, u_short act_1)
{
    PAD_STRUCT *psp;

    if (p_id >= 2 || MioPan_Redrawing() != 0)   /* PORT: asked once a frame */
    {
        return 0;
    }

    psp = &pad[p_id];
    psp->pad_direct[0] = (u_char)(act_1 | 0x80);
    return 0;
}

u_short VibrateRequest2(u_short p_id, u_short act_2)
{
    PAD_STRUCT *psp;

    if (p_id >= 2 || MioPan_Redrawing() != 0)   /* PORT: asked once a frame */
    {
        return 0;
    }

    psp = &pad[p_id];
    psp->pad_direct[1] = (u_char)act_2;
    psp->pad_direct[0] = 0x80;
    return 0;
}

void PadClearCount(int p_id)
{
    u_int i;

    if (p_id < 0 || p_id >= 2)
    {
        return;
    }

    pad_between[p_id] = 0;                                          /* PORT */
    pad[p_id].now = 0;
    pad[p_id].old = 0;
    pad[p_id].one = 0;
    pad[p_id].rpt = 0;
    pad[p_id].rpt_time = 0;

    for (i = 0; i < 16; i++)
    {
        pad[p_id].cnt_bak[i] = 0;
        pad[p_id].cnt[i] = 0;
    }

    for (i = 0; i < 2; i++)
    {
        pad[p_id].an_cnt_bak[i] = 0;
        pad[p_id].an_cnt[i] = 0;
        pad[p_id].an_dir_bak[i] = 0xff;
        pad[p_id].an_dir[i] = 0xff;
        pad[p_id].an_rot_bak[i] = 0.0f;
        pad[p_id].an_rot[i] = 0.0f;
    }

    for (i = 0; i < 4; i++)
    {
        pad[p_id].analog[i] = PAD_ANALOG_CENTER;
    }
}

void PadAnalogInit(void)
{
    int i;

    for (i = 0; i < 4; i++)
    {
        analog_pad_ctrl.rpt_flg[i] = 0;
        analog_pad_ctrl.analog_timer[i] = 0;
    }
}

static void PadAnalogRptCtrl(int pad_label)
{
    int timer;

    if (pad_label < 0 || pad_label >= 4)
    {
        return;
    }

    timer = analog_pad_ctrl.analog_timer[pad_label];
    analog_pad_ctrl.rpt_flg[pad_label] =
        (timer == 0 || timer == 10 || (timer >= 11 && (timer % 5) == 0)) ? 1 : 0;
}

void PadAnalogMain(void)
{
    if (MioPan_StepFrame() == 0)
    {
        /* PORT: the stick repeats by the original frame too. */
        for (int i = 0; i < 4; i++)
        {
            analog_pad_ctrl.rpt_flg[i] = 0;
        }
        return;
    }

    if ((pad[0].now & 0xf000) != 0)
    {
        PadAnalogInit();
        return;
    }

    if (pad[0].id == 0x79 && pad[0].analog[3] < 0x3b)
    {
        PadAnalogRptCtrl(0);
        analog_pad_ctrl.analog_timer[0]++;
    }
    else
    {
        analog_pad_ctrl.rpt_flg[0] = 0;
        analog_pad_ctrl.analog_timer[0] = 0;
    }

    if (pad[0].id == 0x79 && pad[0].analog[3] > 0xbb)
    {
        PadAnalogRptCtrl(1);
        analog_pad_ctrl.analog_timer[1]++;
    }
    else
    {
        analog_pad_ctrl.rpt_flg[1] = 0;
        analog_pad_ctrl.analog_timer[1] = 0;
    }

    if (pad[0].id == 0x79 && pad[0].analog[2] < 0x3b)
    {
        PadAnalogRptCtrl(2);
        analog_pad_ctrl.analog_timer[2]++;
    }
    else
    {
        analog_pad_ctrl.rpt_flg[2] = 0;
        analog_pad_ctrl.analog_timer[2] = 0;
    }

    if (pad[0].id == 0x79 && pad[0].analog[2] > 0xbb)
    {
        PadAnalogRptCtrl(3);
        analog_pad_ctrl.analog_timer[3]++;
    }
    else
    {
        analog_pad_ctrl.rpt_flg[3] = 0;
        analog_pad_ctrl.analog_timer[3] = 0;
    }
}

int GetPadAnalogRpt(int pad_label)
{
    if (pad_label < 0 || pad_label >= 4)
    {
        return 0;
    }

    return analog_pad_ctrl.rpt_flg[pad_label];
}
