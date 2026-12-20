/* ==========================================================================
 *  iop_voice.cpp  (SPU2 voice engine — PC-port implementation)
 *
 *  See iop_voice.h for the split between this and iop_libsd.cpp, and for the
 *  ways this departs from the MikuPan implementation it started as.
 *
 *  Shape of the thing:
 *
 *    - ONE audio stream, and a mixer.  Every voice is resampled, enveloped and
 *      summed here into a single interleaved block, per core, with a dry and a
 *      wet accumulator; the wet pair goes through iop_reverb.cpp and comes back
 *      scaled by EVOL.  A block is 256 frames, and the loop tops the device up
 *      to about 42 ms every 2 ms.
 *    - The resampler is ours: a 12-bit fractional counter stepped by the voice's
 *      SD_VP_PITCH (0x1000 == 48000 Hz), with 4-point interpolation.
 *    - ADSR runs per OUTPUT sample with register-derived counters and 15-bit levels.
 *
 *  It used to be one SDL_AudioStream per voice, with SDL summing them and
 *  SDL_SetAudioStreamFrequencyRatio() doing the resampling.  That could not
 *  carry reverb, and the reason is worth keeping: reverb needs a shared send
 *  bus, a bus needs its contributors aligned in output time, and with the
 *  resampling happening inside SDL there was no way to know where a voice's
 *  samples landed.  Each voice also carried its own 0..42 ms decode backlog, so
 *  a bus fed from decode time would have put the tail ahead of its own
 *  transient by a wandering margin.  Shrinking the backlog to hide that just
 *  trades it for underruns.
 *
 *  Three earlier workarounds went away with it, which is the other half of why
 *  this shape is worth the rewrite:
 *
 *    - Channels of one stream no longer need a pairing to stay sample-aligned;
 *      every voice steps off the same block counter, so the drift that made
 *      speech flange cannot happen.  MioPan_VoiceSetStereoPair() survives only
 *      to tie the two channels' lifetimes together.
 *    - The envelope no longer runs at a pitch-dependent rate.  It used to step
 *      once per SOURCE sample, so a voice pitched up ran its ADSR fast.
 *    - There is no queue-depth pacing heuristic per voice, and so no storm of
 *      SDL_GetAudioStreamQueued() calls contending with the mixing thread.
 *
 *  Everything is guarded by one mutex.  Register writes arrive on the IOP's
 *  threads, the mixer walks the same voices, and the ROM polls NAX from a
 *  third -- so the lock is not optional.  The mixer takes the reverb's lock
 *  under it, and never the other way round.
 *
 *  Surround (MioPan_VoiceSetMixing) is a second way of summing the same voices,
 *  kept beside the original rather than in place of it.  MixBlock() hands the
 *  block to MixBlockSurround() when a surround mode is on, and the original
 *  path did not change for it: the same arithmetic, the same stream format and
 *  the same device request.  The decode, the envelopes, the reverb input and
 *  every register the ROM reads back are shared; only the last step, from
 *  voices to output channels, differs.  iop_voice.h says what goes where.
 * ======================================================================== */

#include "iop_voice.h"

#include "libsd.h"
#include "iop_reverb.h"

#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_log.h>
#include <SDL3/SDL_mutex.h>
#include <SDL3/SDL_thread.h>
#include <SDL3/SDL_timer.h>

#include <atomic>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* MioPan's scetypes.h has no signed short/int aliases (the ROM never needed
 * them).  The decode and envelope maths below is ported verbatim from MikuPan,
 * which does, so keep its spelling rather than re-typing every expression. */
typedef int16_t s16;
typedef int32_t s32;

/* An ADPCM block: one 2-byte header then 14 bytes of nibbles, 28 samples. */
#define ADPCM_BLOCK_BYTES       16
#define ADPCM_BLOCK_SAMPLES     28

#define VOICE_SAMPLE_RATE       48000

/* One mixed block.  Even, because the reverb runs at half rate and its sample
 * pairs must not straddle a block boundary. */
#define MIX_BLOCK_FRAMES        256

/* Keep about this much PCM on the device -- the same ~42 ms the per-voice
 * queues used to hold, so the lead between a voice's play position and what is
 * audible has not changed.  Counted in frames, because a frame is 4 bytes of
 * stereo but 24 or 32 of surround: a byte target would cut the lead to a sixth
 * or less there. */
#define MIX_TARGET_BLOCKS       8
#define MIX_TARGET_FRAMES       (MIX_TARGET_BLOCKS * MIX_BLOCK_FRAMES)

/* And no more than this in one pass, so a stall is made up in a couple of
 * passes rather than one enormous one.  42 ms, which is what a single voice
 * could recover per pass under the old per-voice budget.
 *
 * The correctness bound is separate and is enforced by watching
 * MioPan_SdIrqSerial() instead: a pass ends the moment an SPU2 interrupt fires.
 * The mixer holds the voice lock for a whole pass, so until it lets go the IOP
 * cannot service that interrupt and re-arm SD_A_IRQA -- and a voice that
 * crossed a second armed address in the meantime would match nothing at all and
 * simply lose that refill.  Bounding by block count alone cannot express this:
 * how far a voice travels through its buffer depends on its pitch. */
#define MIX_MAX_BLOCKS_PER_PASS 8

#define ADSR_LEVEL_BITS         15
#define ADSR_LEVEL_MAX          ((1 << ADSR_LEVEL_BITS) - 1)

/* Pitch is 12.12: 0x1000 is one source sample per output sample. */
#define PITCH_ONE               0x1000

/* Output channels in the surround modes, in SDL3's own order (SDL_audio.h):
 * 5.1 is FL FR FC LFE BL BR, and 7.1 adds SL SR. */
enum
{
    SPK_FL = 0,
    SPK_FR,
    SPK_FC,
    SPK_LFE,
    SPK_BL,
    SPK_BR,
    SPK_SL,
    SPK_SR,
    SPK_MAX
};

typedef enum
{
    VOICE_ADSR_OFF = 0,
    VOICE_ADSR_ATTACK,
    VOICE_ADSR_DECAY,
    VOICE_ADSR_SUSTAIN,
    VOICE_ADSR_RELEASE
} VOICE_ADSR_PHASE;

typedef struct
{
    int      index;                 /* core * 24 + voice */
    int      playing;

    u_int    ssa;                   /* SD_VA_SSA, bytes */
    u_int    lsa;                   /* SD_VA_LSAX, bytes */
    int      lsa_host_set;          /* a host write owns lsa; see FillAdpcmHeader */
    u_int    nax;                   /* SD_VA_NAX, bytes */
    u_short  header;                /* header halfword of the current block   */

    s32      hist1, hist2;          /* ADPCM predictor history */

    s16      block[ADPCM_BLOCK_SAMPLES];
    int      block_pos;             /* next sample; == SAMPLES means spent    */

    s16      interp[4];             /* resampler window, interp[3] newest     */
    u_int    phase;                 /* 0..0xfff between interp[1] and [2]     */

    u_short  voll, volr;
    u_short  pitch;
    u_short  adsr1, adsr2;

    s32      adsr_level;            /* 0..0x7fff */
    u_int    adsr_counter;
    VOICE_ADSR_PHASE adsr_phase;

    /* Index of the other channel of a multi-channel stream, or -1.  Armed by
     * MioPan_VoiceSetStereoPair() and consumed by the next key-on, so a pairing
     * survives exactly the playback it was declared for and an unrelated SE
     * reusing the slots later cannot inherit it. */
    int      pair;
    int      pair_armed;

    /* Surround only: the speaker gains the last block ended on, so the next
     * block ramps from them instead of stepping -- a 3D sound moving round the
     * ring would click at every block otherwise.  Not valid until the first
     * block after a key-on, which starts on its own gains. */
    float    spk_gain[SPK_MAX];
    int      spk_gain_valid;
} IopVoice;

static IopVoice        voices[IOP_VOICE_NUM];
/* Atomic because a mixing change reopens the device on the mixer thread while
 * other threads ask what it is; changed only under device_mutex, below. */
static std::atomic<SDL_AudioDeviceID> audio_dev{0};
static SDL_AudioStream *out_stream;
/* Created at static-init time and never replaced, for the reason the reverb
 * lock is (iop_reverb.cpp): created lazily in MioPan_VoiceInit(), a lock taken
 * on another thread before the create and released after it would unlock a
 * mutex it never held. */
static SDL_Mutex *const voice_mutex = SDL_CreateMutex();
static SDL_Thread     *voice_thread;
static int             voice_quit;
static int             voice_ready;
static u_short         master_voll[IOP_VOICE_CORES];
static u_short         master_volr[IOP_VOICE_CORES];

/* Host output controls -- see iop_voice.h.  Atomic because the settings are
 * applied from the game thread, possibly while sceSdInit() is still bringing
 * the device up on an IOP thread; the stream itself is only touched under the
 * voice lock. */
static std::atomic<float> output_volume{1.0f};
static std::atomic<int>   output_muted{0};

/* The background pause, remembered so a device reopened for a new mixing mode
 * comes up paused if the old one was. */
static std::atomic<int>   output_paused{0};

/* The mixer thread is up.  Key-ons are refused without it, since a voice with
 * nothing to advance it would never end.  A device is not required: between a
 * mixing change closing one and opening the next, or if none opens at all, the
 * mixer keeps the voices going by itself -- see RunWithoutDevice(). */
static std::atomic<int>   mixer_running{0};

/* Mixing (iop_voice.h).  The request is the player's choice and may arrive on
 * any thread; the mixer thread acts on it between passes.  `mixing_active` is
 * what the stream carries now and `out_frame_bytes` its frame size: both are
 * written only by the mixer thread with the voice lock held, so anyone holding
 * the lock sees them agree with the stream.  `mixing_tried` is the request the
 * mixer last acted on, so a mode the device refused is not retried every pass. */
static std::atomic<int>   mixing_request{MIOPAN_MIXING_ORIGINAL};
static int                mixing_active   = MIOPAN_MIXING_ORIGINAL;
static int                mixing_tried    = MIOPAN_MIXING_ORIGINAL;
static int                out_frame_bytes = 2 * (int)sizeof(s16);

/* The audio backend chooses the device's channel count itself, whatever is
 * asked for -- WASAPI always runs at the system's mix format.  Learned the
 * first time a device comes back with a different count than was requested,
 * and from then on a mixing change only changes the stream's format: reopening
 * cannot change the channel count, and it costs a gap (about 0.7 s on WASAPI).
 * Mixer thread and MioPan_VoiceInit() only. */
static int                device_sets_channels = 0;

/* Guards audio_dev while a mixing change closes and reopens it.  Never taken
 * with the voice lock held: SDL takes the device's own lock in open, close and
 * pause, and its device thread takes that before the stream's, which the mixer
 * takes under ours.  The order is this, then the voice lock. */
static SDL_Mutex *const device_mutex = SDL_CreateMutex();

/* Where each positioned voice is (MioPan_VoiceSetDirection), as one word so the
 * EE's every-frame write is a single store the mixer can never see half of:
 * right in the high half and front in the low, both signed Q14.  Zero means
 * "not positioned"; a real direction that packs to zero is stored as 1, a hair
 * in front of overhead, which still spreads. */
static std::atomic<uint32_t> voice_dir[IOP_VOICE_NUM];

/* SD_S_VMIXL / VMIXR / VMIXEL / VMIXER, one bit per voice.
 *
 * The dry pair defaults to every voice on.  iopSndInit() sets exactly that and
 * never changes it, so the default only matters if the write were ever missed
 * -- in which case silence would be a far worse failure than an unmodelled
 * mask.  The effect sends default off, which is also what the ROM starts from:
 * EffectMix() builds them a voice at a time out of the sound data. */
static u_int           mix_dry_l[IOP_VOICE_CORES];
static u_int           mix_dry_r[IOP_VOICE_CORES];
static u_int           mix_wet_l[IOP_VOICE_CORES];
static u_int           mix_wet_r[IOP_VOICE_CORES];

/* Per-block accumulators.  The voice loop is the outer one so a voice's gains
 * and masks can be hoisted out of the frame loop; these are what it sums into. */
static s32 acc_dry_l[IOP_VOICE_CORES][MIX_BLOCK_FRAMES];
static s32 acc_dry_r[IOP_VOICE_CORES][MIX_BLOCK_FRAMES];
static s32 acc_wet_l[IOP_VOICE_CORES][MIX_BLOCK_FRAMES];
static s32 acc_wet_r[IOP_VOICE_CORES][MIX_BLOCK_FRAMES];
static s32 acc_rvb_l[IOP_VOICE_CORES][MIX_BLOCK_FRAMES];
static s32 acc_rvb_r[IOP_VOICE_CORES][MIX_BLOCK_FRAMES];
static s16 out_block[MIX_BLOCK_FRAMES * 2];

/* Surround: the voices' share per core and speaker, the interleaved block it
 * becomes, and the delay lines that turn the reverb return into the side and
 * back speakers' share of the room. */
static float acc_spk[IOP_VOICE_CORES][SPK_MAX][MIX_BLOCK_FRAMES];
static float out_block_f[MIX_BLOCK_FRAMES * SPK_MAX];

#define RVB_DELAY_LEN   2048                /* a power of two, past every tap */
static float rvb_delay[2][RVB_DELAY_LEN];
static int   rvb_delay_pos;

static void LockVoices(void)   { if (voice_mutex) SDL_LockMutex(voice_mutex); }
static void UnlockVoices(void) { if (voice_mutex) SDL_UnlockMutex(voice_mutex); }

/* Push the host volume and mute onto the stream.  SDL applies a stream's gain
 * as the device pulls from it, so a change reaches what is already queued too
 * rather than waiting out the ~42 ms lead.  Called with the voice lock held. */
static void ApplyOutputGain(void)
{
    if (out_stream == NULL)
        return;

    const float volume = output_volume.load();
    const float gain   = output_muted.load() ? 0.0f : volume * volume;
    SDL_SetAudioStreamGain(out_stream, gain);
}

static int VoiceCore(const IopVoice *v)  { return v->index / IOP_VOICE_PER_CORE; }
static int VoiceNumber(const IopVoice *v){ return v->index % IOP_VOICE_PER_CORE; }

/* --------------------------------------------------------------------------
 *  ADPCM
 *
 *  The PlayStation ADPCM block: a 4-bit shift and a 4-bit filter index in the
 *  header, then 28 nibbles each reconstructed against the previous two output
 *  samples.  Straight from MikuPan's mikupan_audio.h.
 * ------------------------------------------------------------------------ */

static const s32 tbl_adpcm_filter[16][2] =
{
    {   0,   0},
    {  60,   0},
    { 115, -52},
    {  98, -55},
    { 122, -60}
};

static s32 ClampS32(s32 val, s32 lo, s32 hi)
{
    return val > hi ? hi : (val < lo ? lo : val);
}

static s16 ClampToS16(s32 value)
{
    if (value > 32767)  return 32767;
    if (value < -32768) return -32768;
    return (s16)value;
}

static void DecodeAdpcmBlock(s16 *out, const u_char *block, s32 *prev1, s32 *prev2)
{
    const s32 header = (s32)(u_short)(block[0] | (block[1] << 8));
    const s32 shift  = (header & 0x0f) + 16;
    const int id     = (header >> 4) & 0x0f;
    const s32 pred1  = tbl_adpcm_filter[id][0];
    const s32 pred2  = tbl_adpcm_filter[id][1];

    const signed char *p   = (const signed char *)&block[2];
    const signed char *end = p + 13;

    for (; p <= end; ++p)
    {
        s32 data = ((s32)(*p) << 28) & (s32)0xf0000000;
        s32 pcm  = (data >> shift) + (((pred1 * *prev1) + (pred2 * *prev2) + 32) >> 6);

        pcm = ClampS32(pcm, -0x8000, 0x7fff);
        *out++ = (s16)pcm;

        data = ((s32)(*p) << 24) & (s32)0xf0000000;
        s32 pcm2 = (data >> shift) + (((pred1 * pcm) + (pred2 * *prev1) + 32) >> 6);

        pcm2 = ClampS32(pcm2, -0x8000, 0x7fff);
        *out++ = (s16)pcm2;

        *prev2 = pcm;
        *prev1 = pcm2;
    }
}

/* The block header carries the loop flags.  Bit 10 (loop start) defines the
 * voice's repeat address -- but only when software has not set LSAX itself.
 *
 * SPU2 latches a host write to LSAX and stops the header bit overriding it,
 * and that latch matters enormously here: iop_stream.c drives a streamed voice
 * by rewriting LSAX every cycle to swing it between the two SPU buffers
 * (StreamVoiceThread, and again on each loop-packet transition).  The stream
 * packets themselves carry loop-start flags, so honouring bit 10 unconditionally
 * -- which is what MikuPan does, since its music streamer does not drive LSAX
 * this way -- overwrites the ROM's loop address with a block inside the buffer
 * that is already playing.  The voice then loops back into the packet it is on
 * and the stream repeats its first packet forever. */
static void FillAdpcmHeader(IopVoice *v)
{
    u_int aligned = v->nax & ~(u_int)(ADPCM_BLOCK_BYTES - 1);
    const u_char *p = (const u_char *)MioPan_SpuRamPointer(aligned, 2);

    if (p == NULL)
    {
        v->header = 0;
        return;
    }

    v->header = (u_short)(p[0] | (p[1] << 8));

    if ((v->header & (1 << 10)) && !v->lsa_host_set)
        v->lsa = aligned;
}

/* --------------------------------------------------------------------------
 *  ADSR: register-derived steps, clocked at the output sample rate.
 * ------------------------------------------------------------------------ */

static void BeginVoiceEnd(IopVoice *v);

static void AdvanceVoiceAdsr(IopVoice *v)
{
    int shift = 0;
    int step = 0;
    int target = 0;
    bool decreasing = false;
    bool exponential = false;
    switch (v->adsr_phase)
    {
    case VOICE_ADSR_ATTACK:
        shift = (v->adsr1 >> 10) & 31;
        step = 7 - ((v->adsr1 >> 8) & 3);
        target = ADSR_LEVEL_MAX;
        exponential = (v->adsr1 & 0x8000) != 0;
        break;
    case VOICE_ADSR_DECAY:
        shift = (v->adsr1 >> 4) & 15;
        step = -8;
        target = ((v->adsr1 & 15) + 1) * 2048;
        decreasing = exponential = true;
        break;
    case VOICE_ADSR_SUSTAIN:
        shift = (v->adsr2 >> 8) & 31;
        decreasing = (v->adsr2 & 0x4000) != 0;
        step = 7 - ((v->adsr2 >> 6) & 3);
        if (decreasing) step = -step - 1;
        exponential = (v->adsr2 & 0x8000) != 0;
        break;
    case VOICE_ADSR_RELEASE:
        shift = v->adsr2 & 31;
        step = -8;
        decreasing = true;
        exponential = (v->adsr2 & 0x20) != 0;
        break;
    case VOICE_ADSR_OFF:
    default:
        v->adsr_level = 0;
        return;
    }

    u_int increment = 0x8000u >> (shift > 11 ? shift - 11 : 0);
    step *= 1 << (shift < 11 ? 11 - shift : 0);
    if (exponential && decreasing)
        step = (step * v->adsr_level) >> 15;
    else if (exponential && v->adsr_level > 0x6000)
        increment >>= 2;

    // Even the slowest rate must eventually advance the hardware counter.
    v->adsr_counter += increment == 0 ? 1 : increment;
    if (v->adsr_counter >= 0x8000)
    {
        v->adsr_counter = 0;
        const int level = v->adsr_level + step;
        v->adsr_level = level < 0 ? 0 : (level > ADSR_LEVEL_MAX ? ADSR_LEVEL_MAX : level);
    }

    if (v->adsr_phase == VOICE_ADSR_SUSTAIN)
    {
        if (v->adsr_level > 0) return;
    }
    else if (decreasing ? v->adsr_level > target : v->adsr_level < target)
    {
        return;
    }
    else if (v->adsr_phase != VOICE_ADSR_RELEASE)
    {
        v->adsr_phase = (VOICE_ADSR_PHASE)(v->adsr_phase + 1);
        return;
    }

    v->adsr_phase = VOICE_ADSR_OFF;
    BeginVoiceEnd(v);
}

/* Envelopes follow output samples, regardless of a voice's playback pitch. */
static s32 GetVoiceAdsrLevel(IopVoice *v)
{
    AdvanceVoiceAdsr(v);
    return v->adsr_level;
}

/* --------------------------------------------------------------------------
 *  Volume
 * ------------------------------------------------------------------------ */

/* An SPU2 volume word with bit 15 set is a sweep, not a level; the ROM only
 * ever writes plain levels, so treat a sweep as silence rather than reading
 * the sweep parameters as an amplitude. */
static s32 DecodeVolume(u_short val)
{
    if (val & 0x8000)
        return 0;

    // Fixed levels are signed 15-bit values; the mixer uses Q15.
    const int level = val & 0x7fff;
    return (level < 0x4000 ? level : level - 0x8000) * 2;
}

static s32 ApplyEnvelope(s32 volume, s32 envelope)
{
    return (s32)(((long long)volume * envelope) >> 15);
}

static s32 ApplyVolume(s32 sample, s32 vol)
{
    return (s32)(((long long)sample * vol) >> 15);
}

/* --------------------------------------------------------------------------
 *  Lifetime
 * ------------------------------------------------------------------------ */

static void StopVoicePlayback(IopVoice *v)
{
    if (!v->playing && v->block_pos >= ADPCM_BLOCK_SAMPLES)
        return;

    v->playing   = 0;
    v->block_pos = ADPCM_BLOCK_SAMPLES;     /* drop the rest of the block too */

    /* Channels of one stream share a lifetime.  The alignment reason for
     * pairing is gone -- the mixer steps every voice off the same counter --
     * but this half still matters: a channel left sounding after its partner
     * stopped keeps MioPan_VoiceIsPlaying() answering yes, which pins
     * SD_VA_NAX to a frozen position instead of the loop address.  The ROM then
     * waits forever for the stop block, the stream slot never releases, and the
     * next stream hangs on "StreamAutoIsPreload() Wait Other Stream End".
     * Recursion terminates on the early-out above. */
    if (v->pair >= 0)
        StopVoicePlayback(&voices[v->pair]);
    /* Deliberately does NOT clear `pair`: clearing one side leaves the other
     * still pointing here.  A stale pairing is retired at the next key-on
     * instead -- see KeyOnUnlocked(). */
}

/* The sample has run out.  ENDX latches now -- EndVoiceFindWork() edge-detects
 * it -- but whatever is already mixed stays on the device, so the tail is heard
 * without any of the per-voice drain bookkeeping the old design needed. */
static void BeginVoiceEnd(IopVoice *v)
{
    if (!v->playing)
        return;

    v->playing = 0;

    /* Park the play position on the loop address.  A voice that reaches its sample end
     * jumps to LSAX; silent address processing continues from there --
     * and iop_snd.c's SetLoopAdrsStopBlock() points a retiring voice's LSAX at
     * the silent stop block precisely so IsInStopBlock() can watch for it.
     *
     * Leaving nax frozen wherever decoding happened to stop instead is fatal:
     * the address never becomes the stop block, IsInStopBlock() never answers
     * yes, and iop_stream.c's release spins on "stop voice wait id N adrs ..."
     * forever.  That wedges the stream slot, so the next stream never starts
     * ("Wait Other Stream End") and its voices are never handed back. */
    v->nax = v->lsa;
    FillAdpcmHeader(v);

    MioPan_SdSetVoiceEnd(VoiceCore(v), VoiceNumber(v));

    /* End the other channel with it, for the reason in StopVoicePlayback().
     * The early-out at the top of this function stops the mutual recursion. */
    if (v->pair >= 0)
        BeginVoiceEnd(&voices[v->pair]);
}

/* --------------------------------------------------------------------------
 *  Decode and resample
 * ------------------------------------------------------------------------ */

/* Address processing continues after a voice becomes silent, for SPU IRQs.
 *
 * The play address wraps at the end of SPU RAM, as the SPU2's counter did at
 * 2 MB.  PORT: the RAM is bigger here, so the wrap is MioPan_SpuRamSize()'s --
 * a power of two -- rather than a fixed 0x1fffff, which would fold a sample
 * above 2 MB back into whatever sits 2 MB below it. */
static void AdvanceVoiceBlock(IopVoice *v)
{
    v->nax = (v->nax + ADPCM_BLOCK_BYTES) & (MioPan_SpuRamSize() - 1u);

    const int loop_end    = (v->header & (1 << 8)) != 0;
    const int loop_repeat = (v->header & (1 << 9)) != 0;

    if (loop_end)
    {
        v->nax = v->lsa;

        /* ENDX latches on *any* loop-end block, repeating or not -- that is the
         * hardware behaviour, and EndVoiceFindWork() edge-detects it to retire
         * an auto-release voice.  (MikuPan raises it only on the non-repeating
         * case; Fatal Frame parks finished one-shots in a self-repeating stop
         * block, so that would never latch and the voice slot would leak.) */
        MioPan_SdSetVoiceEnd(VoiceCore(v), VoiceNumber(v));

        if (!loop_repeat)
            BeginVoiceEnd(v);
    }

    FillAdpcmHeader(v);

    /* Report the new position before returning: iop_stream.c arms SD_A_IRQA at
     * the buffer it is about to refill and parks until playback crosses it.
     * This runs the ROM's SPU2 handler inline, on this thread, under the voice
     * lock -- as it did before the mixer. */
    MioPan_SdVoiceReachedAddress(VoiceCore(v), v->nax);
}

/* One block into the voice's own buffer; returns 0 if the voice had to stop. */
static int DecodeVoiceBlock(IopVoice *v)
{
    const u_char *src = (const u_char *)MioPan_SpuRamPointer(v->nax, ADPCM_BLOCK_BYTES);
    if (src == NULL)
    {
        StopVoicePlayback(v);
        return 0;
    }

    DecodeAdpcmBlock(v->block, src, &v->hist1, &v->hist2);
    AdvanceVoiceBlock(v);
    return 1;
}

/* Next decoded source sample, or 0 when the voice has nothing left.  A voice
 * that ended mid-block still plays out the block it was in, which is the tail
 * the old design kept by leaving PCM queued on the voice's own stream. */
static int NextVoiceSample(IopVoice *v, s16 *out)
{
    if (v->block_pos >= ADPCM_BLOCK_SAMPLES)
    {
        if (!v->playing)
            return 0;
        if (!DecodeVoiceBlock(v))
            return 0;

        v->block_pos = 0;
    }

    *out = v->block[v->block_pos++];
    return 1;
}

/* 4-point Catmull-Rom between interp[1] and interp[2].
 *
 * SPU2 interpolates with a 512-entry gaussian FIR held in hardware ROM, which
 * is not something that can be derived; this is the closest practical stand-in
 * and is a good deal gentler than the linear interpolation that would be the
 * obvious alternative.  It replaces SDL's resampler, which was band-limited and
 * better still -- but which ran inside SDL, where the mixer cannot see it. */
static s32 InterpolateSample(const s16 *p, u_int frac)
{
    const float t  = (float)frac * (1.0f / (float)PITCH_ONE);
    const float a0 = (float)p[0];
    const float a1 = (float)p[1];
    const float a2 = (float)p[2];
    const float a3 = (float)p[3];

    const float c1 = 0.5f * (a2 - a0);
    const float c2 = a0 - 2.5f * a1 + 2.0f * a2 - 0.5f * a3;
    const float c3 = 0.5f * (a3 - a0) + 1.5f * (a1 - a2);

    return (s32)(((c3 * t + c2) * t + c1) * t + a1);
}

/* One output sample from `v`, or 0 when it has run dry. */
static int VoiceNextOutputSample(IopVoice *v, s32 *out)
{
    /* Pitch 0 would freeze the voice on one sample for ever, and nothing would
     * ever retire it.  The per-voice-stream code mapped it to 1.0 for the same
     * reason (its ratio guard); keep that. */
    u_int step = (v->pitch != 0) ? (u_int)v->pitch : (u_int)PITCH_ONE;

    while (v->phase >= (u_int)PITCH_ONE)
    {
        s16 s;

        if (!NextVoiceSample(v, &s))
            return 0;

        v->interp[0] = v->interp[1];
        v->interp[1] = v->interp[2];
        v->interp[2] = v->interp[3];
        v->interp[3] = s;

        v->phase -= (u_int)PITCH_ONE;
    }

    *out = InterpolateSample(v->interp, v->phase);
    v->phase += step;

    return 1;
}

static int VoiceSounding(const IopVoice *v)
{
    return v->playing || v->block_pos < ADPCM_BLOCK_SAMPLES;
}

/* --------------------------------------------------------------------------
 *  Auto-DMA (SPU2 "external input")
 *
 *  A voice reads ADPCM out of SPU RAM; this reads 16-bit PCM straight out of
 *  IOP memory and loops over it.  The movie player is the only user -- see
 *  audiodec.c, whose whole pump exists to keep this ring ahead of the read
 *  head, and sceSdBlockTrans() in iop_libsd.cpp, which arms it.
 *
 *  Stereo arrives as alternating 512-byte blocks, left first: that is the
 *  SPU2's own transfer granularity, and the movies' SShd headers report it as
 *  interSize.  One frame is therefore 1024 bytes = 256 samples per channel.
 *
 *  It goes into the core's DRY accumulator and nowhere else.  MMIX says so:
 *  iopSndInit() writes 0x0fc0 / 0x0fcc, which has the external-input dry bits
 *  set and the external-input wet bits clear -- so movie audio takes no reverb.
 *
 *  The read offset advances one sample per output frame, because audiodec.c
 *  subtracts it from its own write cursor: reporting how much has been *pushed*
 *  rather than how much has been *heard* would let the writer lap the reader
 *  and the movie would tear.
 * ------------------------------------------------------------------------ */

#define AUTODMA_BLOCK       512                     /* per channel, per frame */
#define AUTODMA_FRAME       (AUTODMA_BLOCK * 2)
#define AUTODMA_SAMPLES     (AUTODMA_BLOCK / 2)     /* per channel, per frame */
/* One output frame's worth of the ring: a left and a right sample. */
#define AUTODMA_FRAME_BYTES (AUTODMA_FRAME / AUTODMA_SAMPLES)

typedef struct
{
    const u_char *ring;
    u_int         size;
    u_int         read_off;         /* start of the frame being consumed     */
    int           frame_pos;        /* sample within that frame              */
    u_int         consumed;         /* bytes of ring mixed since arming      */
    int           armed;
    u_short       voll, volr;
} AutoDma;

static AutoDma auto_dma[IOP_VOICE_CORES];

/* --------------------------------------------------------------------------
 *  The mixer
 * ------------------------------------------------------------------------ */

/* A voice with nothing to play still walks its addresses for a block, for the
 * SPU IRQs and for the NAX the ROM polls.  Called with the voice lock held. */
static void AdvanceSilentVoice(IopVoice *v)
{
    MioPan_SdVoiceReachedAddress(VoiceCore(v), v->nax);
    v->phase += (u_int)v->pitch * MIX_BLOCK_FRAMES;
    while (v->phase >= ADPCM_BLOCK_SAMPLES * (u_int)PITCH_ONE)
    {
        v->phase -= ADPCM_BLOCK_SAMPLES * (u_int)PITCH_ONE;
        FillAdpcmHeader(v);
        AdvanceVoiceBlock(v);
    }
}

/* Called from the mixer thread with the voice lock held. */
static void MixVoices(void)
{
    for (int i = 0; i < IOP_VOICE_NUM; i++)
    {
        IopVoice *v = &voices[i];

        if (!VoiceSounding(v))
        {
            AdvanceSilentVoice(v);
            continue;
        }

        const int   c   = VoiceCore(v);
        const u_int bit = 1u << VoiceNumber(v);

        /* Hoisted: the ROM can only change these between command frames, and
         * the register write would have to go through the same lock. */
        const s32 vol_l   = DecodeVolume(v->voll);
        const s32 vol_r   = DecodeVolume(v->volr);
        const int dry_l   = (mix_dry_l[c] & bit) != 0;
        const int dry_r   = (mix_dry_r[c] & bit) != 0;
        const int wet_l   = (mix_wet_l[c] & bit) != 0;
        const int wet_r   = (mix_wet_r[c] & bit) != 0;
        for (int f = 0; f < MIX_BLOCK_FRAMES; f++)
        {
            s32 s;

            if (!VoiceNextOutputSample(v, &s))
                break;

            const s32 env = GetVoiceAdsrLevel(v);
            const s32 cl  = ApplyVolume(s, ApplyEnvelope(vol_l, env));
            const s32 cr  = ApplyVolume(s, ApplyEnvelope(vol_r, env));

            if (dry_l) acc_dry_l[c][f] += cl;
            if (dry_r) acc_dry_r[c][f] += cr;
            if (wet_l) acc_wet_l[c][f] += cl;
            if (wet_r) acc_wet_r[c][f] += cr;
        }
    }
}

/* Called from the mixer thread with the voice lock held. */
static void MixAutoDma(void)
{
    for (int c = 0; c < IOP_VOICE_CORES; c++)
    {
        AutoDma *ad = &auto_dma[c];

        if (!ad->armed || ad->ring == NULL || ad->size < AUTODMA_FRAME)
            continue;

        const s32 vl = (s32)ad->voll;
        const s32 vr = (s32)ad->volr;

        for (int f = 0; f < MIX_BLOCK_FRAMES; f++)
        {
            const short *l = (const short *)(ad->ring + ad->read_off);
            const short *r = (const short *)(ad->ring + ad->read_off + AUTODMA_BLOCK);

            acc_dry_l[c][f] += ((s32)l[ad->frame_pos] * vl) >> 15;
            acc_dry_r[c][f] += ((s32)r[ad->frame_pos] * vr) >> 15;

            if (++ad->frame_pos >= AUTODMA_SAMPLES)
            {
                ad->frame_pos = 0;
                ad->read_off  = (ad->read_off + AUTODMA_FRAME) % ad->size;
                ad->consumed += AUTODMA_FRAME;
            }
        }
    }
}

/* The wet return, at the reverb's own half rate.
 *
 * The send is decimated by averaging each sample pair rather than dropping one
 * -- a two-tap box is a poor anti-alias filter but an enormously better one
 * than none -- and the return is held across both frames of the pair.  Neither
 * is what the hardware's resamplers do; the images that leaves sit at the top
 * of the band, where the reverb has almost no energy anyway.
 *
 * Called with the voice lock held; takes the reverb lock under it. */
static void MixReverb(void)
{
    MioPan_ReverbLock();

    for (int c = 0; c < IOP_VOICE_CORES; c++)
    {
        if (!MioPan_ReverbIsActive(c))
        {
            memset(acc_rvb_l[c], 0, sizeof(acc_rvb_l[c]));
            memset(acc_rvb_r[c], 0, sizeof(acc_rvb_r[c]));
            continue;
        }

        for (int f = 0; f < MIX_BLOCK_FRAMES; f += IOP_REVERB_RATE_DIV)
        {
            int wl = 0, wr = 0;

            MioPan_ReverbTick(c,
                              (acc_wet_l[c][f] + acc_wet_l[c][f + 1]) / 2,
                              (acc_wet_r[c][f] + acc_wet_r[c][f + 1]) / 2,
                              &wl, &wr);

            acc_rvb_l[c][f] = acc_rvb_l[c][f + 1] = wl;
            acc_rvb_r[c][f] = acc_rvb_r[c][f + 1] = wr;
        }
    }

    MioPan_ReverbUnlock();
}

/* --------------------------------------------------------------------------
 *  Surround
 *
 *  The same voices, summed onto a ring of speakers instead of two channels.
 *  Each voice is placed once a block: a positioned one where the EE says it
 *  is, any other where its VOLL/VOLR put it on the front stage (PanFrontStage
 *  keeps half of that on FL/FR as the original pair has it).  Its loudness
 *  is the power of that VOLL/VOLR pair, so the ROM's fades, pause ramps,
 *  distance curve and group volumes all still apply.  The ROM's 3D pan keeps
 *  that power within about 1.2 dB whichever way a sound lies (front 0.8 + 0.8,
 *  side 1.0 + 0.1, back 0.7 + 0.7, squared), so spreading it again by angle
 *  keeps the balance between sounds the original mix has.
 * ------------------------------------------------------------------------ */

static const float kDegToRad = 3.14159265358979f / 180.0f;

/* A speaker ring in ascending azimuth, in degrees clockwise from straight
 * ahead.  5.1 puts its surrounds at +-110 (ITU-R BS.775); 7.1 its sides at
 * +-90 and its backs at +-150.  LFE is not on it, and gets nothing. */
typedef struct
{
    int   channels;                 /* of the stream                          */
    int   count;                    /* speakers on the ring                   */
    int   spk[7];
    float az[7];
} SpeakerRing;

static const SpeakerRing kRing51 =
{
    6, 5,
    {SPK_BL, SPK_FL, SPK_FC, SPK_FR, SPK_BR},
    {-110.0f, -30.0f, 0.0f, 30.0f, 110.0f}
};

static const SpeakerRing kRing71 =
{
    8, 7,
    {SPK_BL, SPK_SL, SPK_FL, SPK_FC, SPK_FR, SPK_SR, SPK_BR},
    {-150.0f, -90.0f, -30.0f, 0.0f, 30.0f, 90.0f, 150.0f}
};

/* Which master volume each speaker takes: the hardware's MVOLL on the left,
 * MVOLR on the right, and both on the centre line. */
enum { SIDE_L, SIDE_R, SIDE_C };
static const int kSpeakerSide[SPK_MAX] =
{
    SIDE_L, SIDE_R, SIDE_C, SIDE_C, SIDE_L, SIDE_R, SIDE_L, SIDE_R
};

/* The reverb's delays to the side and back speakers, in output frames.  Each
 * speaker gets its own, so the room behind is not a copy of the room in front
 * and the two rears are not copies of each other. */
#define RVB_TAP_SIDE_L  576         /* 12 ms */
#define RVB_TAP_SIDE_R  816         /* 17 ms */
#define RVB_TAP_BACK_L  1104        /* 23 ms */
#define RVB_TAP_BACK_R  1392        /* 29 ms */

static int ClampMixing(int mode)
{
    return (mode >= 0 && mode < MIOPAN_MIXING_COUNT) ? mode
                                                     : MIOPAN_MIXING_ORIGINAL;
}

static const SpeakerRing *MixingRing(int mode)
{
    return mode == MIOPAN_MIXING_SURROUND_71 ? &kRing71 : &kRing51;
}

static const char *MixingName(int mode)
{
    switch (mode)
    {
    case MIOPAN_MIXING_SURROUND_51: return "5.1 surround";
    case MIOPAN_MIXING_SURROUND_71: return "7.1 surround";
    default:                        return "original stereo";
    }
}

/* The stream's format in each mode, which is also what the device is asked
 * for.  The original is exactly what it always was. */
static void MixingSpec(int mode, SDL_AudioSpec *spec)
{
    SDL_zero(*spec);
    spec->freq = VOICE_SAMPLE_RATE;

    if (mode == MIOPAN_MIXING_ORIGINAL)
    {
        spec->channels = 2;
        spec->format   = SDL_AUDIO_S16;
    }
    else
    {
        /* Float, so a centred sound gathered into one speaker -- 3 dB hotter
         * there than in either of the two it used to share -- is not clipped
         * by the mix itself. */
        spec->channels = MixingRing(mode)->channels;
        spec->format   = SDL_AUDIO_F32;
    }
}

/* Constant-power pairwise panning (two-dimensional VBAP): the two speakers
 * either side of `az` share the sound, and the squares of their gains sum to
 * one.  The sine form needs every gap under 180 degrees, which both rings
 * have. */
static void PanOnRing(const SpeakerRing *ring, float az, float gains[SPK_MAX])
{
    for (int s = 0; s < SPK_MAX; s++)
        gains[s] = 0.0f;

    const float first = ring->az[0];

    while (az < first)
        az += 360.0f;
    while (az >= first + 360.0f)
        az -= 360.0f;

    /* The pair that wraps round behind the listener, last to first, unless an
     * earlier pair holds the angle. */
    int i = ring->count - 1;
    for (int k = 0; k + 1 < ring->count; k++)
    {
        if (az < ring->az[k + 1])
        {
            i = k;
            break;
        }
    }

    const int   j  = (i + 1) % ring->count;
    const float a1 = ring->az[i];
    const float a2 = ring->az[j] + (j == 0 ? 360.0f : 0.0f);

    float g1 = sinf((a2 - az) * kDegToRad);
    float g2 = sinf((az - a1) * kDegToRad);
    const float norm = sqrtf(g1 * g1 + g2 * g2);

    if (norm > 0.0f)
    {
        g1 /= norm;
        g2 /= norm;
    }
    else
    {
        g1 = 1.0f;
        g2 = 0.0f;
    }

    gains[ring->spk[i]] = g1;
    gains[ring->spk[j]] = g2;
}

/* Where a plain amplitude pan between speakers at +-30 degrees is heard (the
 * tangent law), so the front stage keeps the image the original mix makes:
 * equal levels are dead centre, one side alone is that speaker. */
static float StereoPanAzimuth(float l, float r)
{
    const float sum = l + r;

    if (!(sum > 0.0f))
        return 0.0f;

    return atanf(tanf(30.0f * kDegToRad) * (r - l) / sum) / kDegToRad;
}

/* A voice the game did not position: half its power placed on FL - FC - FR at
 * the angle its VOLL/VOLR pair makes, half left on FL/FR exactly as that pair
 * puts it.  So a centred voice is anchored in the centre speaker without the
 * centre carrying more than either original channel did -- all of it there
 * would be 3 dB hotter, and a loud centred cry measured in play went over full
 * scale that way.  One side alone is still all on that side's speaker. */
static void PanFrontStage(const SpeakerRing *ring, float l, float r, float amp,
                          float gains[SPK_MAX])
{
    PanOnRing(ring, StereoPanAzimuth(l, r), gains);

    if (!(amp > 0.0f))
        return;

    const float sl = l / amp;
    const float sr = r / amp;

    for (int s = 0; s < SPK_MAX; s++)
    {
        const float pair = (s == SPK_FL) ? sl : (s == SPK_FR) ? sr : 0.0f;
        gains[s] = sqrtf(0.5f * gains[s] * gains[s] + 0.5f * pair * pair);
    }
}

/* A positioned voice.  The more of its direction is up or down rather than
 * round about, the less a flat ring can say where it is: below a horizontal
 * share of 0.45 (about 63 degrees up or down) it blends into an even spread,
 * and at 0.1 it is spread completely.  The blend is of powers, so the gains'
 * squares still sum to one. */
static void PanDirection(const SpeakerRing *ring, float right, float front,
                         float gains[SPK_MAX])
{
    const float h = sqrtf(right * right + front * front);
    float       w = (h - 0.1f) * (1.0f / 0.35f);

    if (w > 1.0f)
        w = 1.0f;
    if (!(w > 0.0f))
        w = 0.0f;

    if (w > 0.0f)
    {
        PanOnRing(ring, atan2f(right, front) / kDegToRad, gains);
    }
    else
    {
        for (int s = 0; s < SPK_MAX; s++)
            gains[s] = 0.0f;
    }

    if (w < 1.0f)
    {
        const float even = (1.0f - w) / (float)ring->count;

        for (int k = 0; k < ring->count; k++)
        {
            const int s = ring->spk[k];
            gains[s] = sqrtf(w * gains[s] * gains[s] + even);
        }
    }
}

static int DirectionToQ14(float value)
{
    if (!(value == value))                  /* NaN: no direction to give */
        return 0;
    if (value > 1.0f)
        value = 1.0f;
    if (value < -1.0f)
        value = -1.0f;
    return (int)lrintf(value * 16384.0f);
}

static uint32_t PackDirection(float right, float front)
{
    const uint32_t word =
        ((uint32_t)(uint16_t)(int16_t)DirectionToQ14(right) << 16) |
        (uint32_t)(uint16_t)(int16_t)DirectionToQ14(front);

    return word != 0 ? word : 1u;
}

static int UnpackDirection(uint32_t word, float *right, float *front)
{
    if (word == 0)
        return 0;

    *right = (float)(int16_t)(uint16_t)(word >> 16) * (1.0f / 16384.0f);
    *front = (float)(int16_t)(uint16_t)(word & 0xffffu) * (1.0f / 16384.0f);
    return 1;
}

/* MixVoices() for a speaker ring.  The decode, the envelope and the reverb send
 * are the same code with the same arithmetic; only the dry sum differs.
 * Called from the mixer thread with the voice lock held. */
static void MixVoicesSurround(const SpeakerRing *ring)
{
    for (int i = 0; i < IOP_VOICE_NUM; i++)
    {
        IopVoice *v = &voices[i];

        if (!VoiceSounding(v))
        {
            AdvanceSilentVoice(v);
            continue;
        }

        const int   c   = VoiceCore(v);
        const u_int bit = 1u << VoiceNumber(v);

        const s32 vol_l   = DecodeVolume(v->voll);
        const s32 vol_r   = DecodeVolume(v->volr);
        const int dry_l   = (mix_dry_l[c] & bit) != 0;
        const int dry_r   = (mix_dry_r[c] & bit) != 0;
        const int wet_l   = (mix_wet_l[c] & bit) != 0;
        const int wet_r   = (mix_wet_r[c] & bit) != 0;

        /* How loud: the power of what the original puts on its two speakers. */
        const float l   = dry_l ? fabsf((float)vol_l) * (1.0f / 32768.0f) : 0.0f;
        const float r   = dry_r ? fabsf((float)vol_r) * (1.0f / 32768.0f) : 0.0f;
        const float amp = sqrtf(l * l + r * r);

        /* And where. */
        float target[SPK_MAX];
        float right = 0.0f;
        float front = 0.0f;

        if (UnpackDirection(voice_dir[i].load(std::memory_order_relaxed),
                            &right, &front))
            PanDirection(ring, right, front, target);
        else
            PanFrontStage(ring, l, r, amp, target);

        /* Ramp each speaker from where the last block left it.  A voice just
         * keyed on starts at its own gains, under its envelope's attack. */
        int   spk[SPK_MAX];
        float g0[SPK_MAX];
        float dg[SPK_MAX];
        int   n = 0;

        for (int ch = 0; ch < ring->channels; ch++)
        {
            const float to   = target[ch] * amp;
            const float from = v->spk_gain_valid ? v->spk_gain[ch] : to;

            v->spk_gain[ch] = to;
            if (from != 0.0f || to != 0.0f)
            {
                spk[n] = ch;
                g0[n]  = from;
                dg[n]  = (to - from) * (1.0f / (float)MIX_BLOCK_FRAMES);
                n++;
            }
        }
        v->spk_gain_valid = 1;

        for (int f = 0; f < MIX_BLOCK_FRAMES; f++)
        {
            s32 s;

            if (!VoiceNextOutputSample(v, &s))
                break;

            const s32 env = GetVoiceAdsrLevel(v);

            if (wet_l || wet_r)
            {
                const s32 cl = ApplyVolume(s, ApplyEnvelope(vol_l, env));
                const s32 cr = ApplyVolume(s, ApplyEnvelope(vol_r, env));

                if (wet_l) acc_wet_l[c][f] += cl;
                if (wet_r) acc_wet_r[c][f] += cr;
            }

            const float se = (float)s * (float)env * (1.0f / 32768.0f);
            const float t  = (float)(f + 1);

            for (int k = 0; k < n; k++)
                acc_spk[c][spk[k]][f] += se * (g0[k] + dg[k] * t);
        }
    }
}

static float RvbTap(int side, int frames)
{
    return rvb_delay[side][(rvb_delay_pos - frames) & (RVB_DELAY_LEN - 1)];
}

/* MixBlock() for a speaker ring.  The voices are on their speakers already;
 * movie audio goes to FL/FR, where the auto-DMA's left and right always were;
 * and the reverb return keeps half its power on FL/FR and sends the rest round
 * the room through the delay lines.  Each core's master volume applies as the
 * hardware applies it, to the dry mix and the wet return alike.
 *
 * Called from the mixer thread with the voice lock held. */
static void MixBlockSurround(void)
{
    const SpeakerRing *ring = MixingRing(mixing_active);
    const int          chs  = ring->channels;

    memset(acc_dry_l, 0, sizeof(acc_dry_l));
    memset(acc_dry_r, 0, sizeof(acc_dry_r));
    memset(acc_wet_l, 0, sizeof(acc_wet_l));
    memset(acc_wet_r, 0, sizeof(acc_wet_r));
    memset(acc_spk, 0, sizeof(acc_spk));

    MixVoicesSurround(ring);
    MixAutoDma();
    MixReverb();

    float master[IOP_VOICE_CORES][3];
    for (int c = 0; c < IOP_VOICE_CORES; c++)
    {
        master[c][SIDE_L] = (float)DecodeVolume(master_voll[c]) * (1.0f / 32768.0f);
        master[c][SIDE_R] = (float)DecodeVolume(master_volr[c]) * (1.0f / 32768.0f);
        master[c][SIDE_C] = 0.5f * (master[c][SIDE_L] + master[c][SIDE_R]);
    }

    /* Half the room's power in front, the rest behind: all of it in the rear
     * pair for 5.1, shared between the sides and the backs for 7.1. */
    const float rvb_front = 0.70710678f;
    const float rvb_round = (chs == 8) ? 0.5f : 0.70710678f;

    for (int f = 0; f < MIX_BLOCK_FRAMES; f++)
    {
        float out[SPK_MAX] = {0.0f};
        float rvb_l = 0.0f;
        float rvb_r = 0.0f;

        for (int c = 0; c < IOP_VOICE_CORES; c++)
        {
            for (int ch = 0; ch < chs; ch++)
                out[ch] += acc_spk[c][ch][f] * master[c][kSpeakerSide[ch]];

            out[SPK_FL] += (float)acc_dry_l[c][f] * master[c][SIDE_L];
            out[SPK_FR] += (float)acc_dry_r[c][f] * master[c][SIDE_R];

            rvb_l += (float)acc_rvb_l[c][f] * master[c][SIDE_L];
            rvb_r += (float)acc_rvb_r[c][f] * master[c][SIDE_R];
        }

        rvb_delay[0][rvb_delay_pos] = rvb_l;
        rvb_delay[1][rvb_delay_pos] = rvb_r;

        out[SPK_FL] += rvb_front * rvb_l;
        out[SPK_FR] += rvb_front * rvb_r;

        if (chs == 8)
        {
            out[SPK_SL] += rvb_round * RvbTap(0, RVB_TAP_SIDE_L);
            out[SPK_SR] += rvb_round * RvbTap(1, RVB_TAP_SIDE_R);
            out[SPK_BL] += rvb_round * RvbTap(0, RVB_TAP_BACK_L);
            out[SPK_BR] += rvb_round * RvbTap(1, RVB_TAP_BACK_R);
        }
        else
        {
            out[SPK_BL] += rvb_round * RvbTap(0, RVB_TAP_SIDE_L);
            out[SPK_BR] += rvb_round * RvbTap(1, RVB_TAP_SIDE_R);
        }

        rvb_delay_pos = (rvb_delay_pos + 1) & (RVB_DELAY_LEN - 1);

        float *dst = &out_block_f[f * chs];
        for (int ch = 0; ch < chs; ch++)
            dst[ch] = out[ch] * (1.0f / 32768.0f);
    }

    SDL_PutAudioStreamData(out_stream, out_block_f,
                           MIX_BLOCK_FRAMES * chs * (int)sizeof(float));
}

/* One 256-frame block: mix, reverberate, and hand it to the device.
 *
 * The master volume is applied per core at the end, where the hardware applies
 * it -- to the dry mix and the wet return together.  The core-1-feeds-core-2
 * chain (SD_P_AVOLL/AVOLR, and MMIX's SIN bits) is deliberately NOT modelled:
 * both cores' output is simply summed. The extra core-1 master gain can affect
 * their balance; modelling that routing is separate from volume decoding.
 *
 * The surround modes take the block before any of this; what follows is the
 * original mix, untouched by them.
 *
 * Called from the mixer thread with the voice lock held. */
static void MixBlock(void)
{
    if (mixing_active != MIOPAN_MIXING_ORIGINAL)
    {
        MixBlockSurround();
        return;
    }

    memset(acc_dry_l, 0, sizeof(acc_dry_l));
    memset(acc_dry_r, 0, sizeof(acc_dry_r));
    memset(acc_wet_l, 0, sizeof(acc_wet_l));
    memset(acc_wet_r, 0, sizeof(acc_wet_r));

    MixVoices();
    MixAutoDma();
    MixReverb();

    for (int f = 0; f < MIX_BLOCK_FRAMES; f++)
    {
        s32 l = 0;
        s32 r = 0;

        for (int c = 0; c < IOP_VOICE_CORES; c++)
        {
            l += ApplyVolume(acc_dry_l[c][f] + acc_rvb_l[c][f],
                             DecodeVolume(master_voll[c]));
            r += ApplyVolume(acc_dry_r[c][f] + acc_rvb_r[c][f],
                             DecodeVolume(master_volr[c]));
        }

        out_block[f * 2]     = ClampToS16(l);
        out_block[f * 2 + 1] = ClampToS16(r);
    }

    SDL_PutAudioStreamData(out_stream, out_block, (int)sizeof(out_block));
}

/* --------------------------------------------------------------------------
 *  The device, and changing mixing mode
 * ------------------------------------------------------------------------ */

/* Point the stream at `mode`'s format and start the mix over in it.  What was
 * queued in the old format is dropped -- at most ~42 ms -- because keeping it
 * would leave the queue in two frame sizes at once, which neither the pacing
 * below nor the movie clock in MioPan_VoiceAutoDmaGetOffset() could count.
 * Mixer thread; takes the voice lock. */
static void SetStreamMixing(int mode)
{
    SDL_AudioSpec spec;
    MixingSpec(mode, &spec);

    LockVoices();
    SDL_ClearAudioStream(out_stream);
    SDL_SetAudioStreamFormat(out_stream, &spec, NULL);
    mixing_active   = mode;
    out_frame_bytes = SDL_AUDIO_FRAMESIZE(spec);
    for (int i = 0; i < IOP_VOICE_NUM; i++)
        voices[i].spk_gain_valid = 0;
    memset(rvb_delay, 0, sizeof(rvb_delay));
    rvb_delay_pos = 0;
    UnlockVoices();
}

/* The channel count `dev` really plays, 0 if it cannot say. */
static int DeviceChannels(SDL_AudioDeviceID dev)
{
    SDL_AudioSpec spec;
    return (dev != 0 && SDL_GetAudioDeviceFormat(dev, &spec, NULL)) ? spec.channels
                                                                    : 0;
}

/* See device_sets_channels. */
static void NoteDeviceChannels(SDL_AudioDeviceID dev, int requested)
{
    const int got = DeviceChannels(dev);

    if (got != 0 && got != requested)
        device_sets_channels = 1;
}

/* Open the default device for `mode` and give it the stream, paused if the
 * game is.  0 if it would not open.  Called holding device_mutex, without the
 * voice lock. */
static SDL_AudioDeviceID OpenDeviceFor(int mode)
{
    SDL_AudioSpec spec;
    MixingSpec(mode, &spec);

    const SDL_AudioDeviceID dev =
        SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec);
    if (dev == 0)
        return 0;
    NoteDeviceChannels(dev, spec.channels);

    if (!SDL_BindAudioStream(dev, out_stream))
    {
        SDL_CloseAudioDevice(dev);
        return 0;
    }

    if (output_paused.load())
        SDL_PauseAudioDevice(dev);
    else
        SDL_ResumeAudioDevice(dev);

    return dev;
}

static void LogMixing(SDL_AudioDeviceID dev)
{
    SDL_Log("[port] iop_voice: mixing %s, device %u plays %d channels",
            MixingName(mixing_active), (unsigned)dev, DeviceChannels(dev));
}

/* Move the output to another mixing mode, between two passes.
 *
 * Only the stream changes when the device already plays the new layout's
 * channel count, or when the backend picks the count itself (see
 * device_sets_channels): SDL converts the stream to whatever the device runs,
 * so there is nothing a reopen would change.  Otherwise the old device is
 * closed before the new one opens -- a second logical device on the same
 * physical one would inherit its format, and the channel count is the point.
 * If the new layout will not open, the old one is reopened; if neither will,
 * RunWithoutDevice() keeps the game going until one does.
 *
 * Mixer thread, voice lock not held. */
static void SwitchMixing(int want)
{
    const int was = mixing_active;

    want = ClampMixing(want);

    SDL_LockMutex(device_mutex);

    if (audio_dev != 0)
    {
        SDL_AudioSpec spec;
        MixingSpec(want, &spec);

        const int now = DeviceChannels(audio_dev);
        if (now != 0 && (device_sets_channels || now == spec.channels))
        {
            SetStreamMixing(want);
            const SDL_AudioDeviceID dev = audio_dev;
            SDL_UnlockMutex(device_mutex);
            LogMixing(dev);
            return;
        }
    }

    if (audio_dev != 0)
    {
        SDL_CloseAudioDevice(audio_dev);
        audio_dev = 0;
    }

    SetStreamMixing(want);
    SDL_AudioDeviceID dev = OpenDeviceFor(want);

    if (dev == 0 && want != was)
    {
        SDL_Log("[port] iop_voice: %s would not open (%s) -- back to %s",
                MixingName(want), SDL_GetError(), MixingName(was));
        SetStreamMixing(was);
        dev = OpenDeviceFor(was);
    }

    audio_dev = dev;
    SDL_UnlockMutex(device_mutex);

    if (dev != 0)
        LogMixing(dev);
    else
        SDL_Log("[port] iop_voice: no audio device after a mixing change (%s) "
                "-- carrying on without one until it comes back",
                SDL_GetError());
}

/* No device, after a mixing change could open neither layout.  Try again now
 * and then, and meanwhile take from the stream what a device would have taken,
 * by the clock, so the voices still advance and nothing the ROM waits on --
 * a stop block, a stream refill -- stalls.  The background pause holds it as
 * it would hold a device.  Mixer thread, voice lock not held. */
static void RunWithoutDevice(void)
{
    static Uint64 last_ns;
    static Uint64 retry_ns;
    static Uint8  scratch[4096];

    const Uint64 now = SDL_GetTicksNS();

    if (now >= retry_ns)
    {
        retry_ns = now + SDL_NS_PER_SECOND;

        SDL_LockMutex(device_mutex);
        const SDL_AudioDeviceID dev = OpenDeviceFor(mixing_active);
        audio_dev = dev;
        SDL_UnlockMutex(device_mutex);

        if (dev != 0)
        {
            LogMixing(dev);
            last_ns = 0;
            return;
        }
    }

    if (output_paused.load() || last_ns == 0 ||
        now - last_ns > SDL_NS_PER_SECOND)
    {
        last_ns = now;
        return;
    }

    const Uint64 frames = (now - last_ns) * VOICE_SAMPLE_RATE / SDL_NS_PER_SECOND;
    last_ns += frames * SDL_NS_PER_SECOND / VOICE_SAMPLE_RATE;

    int bytes = (int)frames * out_frame_bytes;
    while (bytes > 0)
    {
        const int want = bytes < (int)sizeof(scratch) ? bytes : (int)sizeof(scratch);
        const int got  = SDL_GetAudioStreamData(out_stream, scratch, want);

        if (got <= 0)
            break;
        bytes -= got;
    }
}

static int SDLCALL VoiceThreadMain(void *arg)
{
    (void)arg;

    /* This is an audio thread: if it loses the CPU for longer than the device
     * has PCM queued, playback underruns and the listener hears it.  MioPan's
     * loader and decompression threads are heavy enough during room and scene
     * transitions to starve it at default priority. */
    SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_HIGH);

    while (!voice_quit)
    {
        /* A new mixing mode is taken up here, between passes, never inside
         * one. */
        const int want = mixing_request.load();
        if (want != mixing_tried)
        {
            mixing_tried = want;
            SwitchMixing(want);
        }

        if (audio_dev == 0)
            RunWithoutDevice();

        LockVoices();
        {
            /* One query per pass, not one per voice per block: SDL takes the
             * stream's own lock inside this, and that is the lock its mixing
             * thread needs to pull playable audio.  In frames, so the lead is
             * the same whatever the stream carries. */
            int queued = SDL_GetAudioStreamQueued(out_stream) / out_frame_bytes;

            const u_int irq_at_entry = MioPan_SdIrqSerial();

            for (int b = 0; b < MIX_MAX_BLOCKS_PER_PASS &&
                            queued < MIX_TARGET_FRAMES; b++)
            {
                MixBlock();
                queued += MIX_BLOCK_FRAMES;

                /* An interrupt landed inside that block.  Give the lock back so
                 * the IOP can refill and re-arm before anything advances
                 * further -- see MIX_MAX_BLOCKS_PER_PASS. */
                if (MioPan_SdIrqSerial() != irq_at_entry)
                    break;
            }
        }
        UnlockVoices();

        SDL_Delay(2);
    }

    return 0;
}

/* --------------------------------------------------------------------------
 *  Key on / off
 * ------------------------------------------------------------------------ */

static void KeyOnUnlocked(IopVoice *v)
{
    /* No mixer thread, so a voice keyed on here would sit with its play
     * position frozen and the ROM would wait on the stop block for ever.
     * Refusing to start it leaves MioPan_VoiceIsPlaying() answering no, which
     * is what makes those waits resolve -- the same outcome the old per-voice
     * EnsureVoiceStream() failure produced.  This used to test for a device;
     * the mixer now runs without one for the moment a mixing change has it
     * closed, and a voice keyed on then must still play. */
    if (!mixer_running.load() || out_stream == NULL)
    {
        StopVoicePlayback(v);
        return;
    }

    /* Keep a pairing declared for this playback; drop a stale one. */
    if (v->pair_armed)
        v->pair_armed = 0;
    else
        v->pair = -1;

    v->hist1     = 0;
    v->hist2     = 0;
    v->nax       = v->ssa;
    v->block_pos = ADPCM_BLOCK_SAMPLES;
    v->adsr_level = 0;
    v->adsr_counter = 0;
    v->adsr_phase = VOICE_ADSR_ATTACK;
    v->spk_gain_valid = 0;

    /* Four source samples are pulled in before the first output sample, to
     * prime the interpolation window. */
    memset(v->interp, 0, sizeof(v->interp));
    v->phase = 4u * (u_int)PITCH_ONE;

    v->playing = 1;
    FillAdpcmHeader(v);
}

static void KeyOffUnlocked(IopVoice *v)
{
    /* Queued output cannot be retracted; release continues from the current
     * envelope level instead of restarting it at full volume. */
    if (!v->playing)
    {
        StopVoicePlayback(v);
        v->adsr_level = 0;
        v->adsr_phase = VOICE_ADSR_OFF;
        return;
    }

    v->adsr_counter = 0;
    v->adsr_phase = VOICE_ADSR_RELEASE;
}

/* --------------------------------------------------------------------------
 *  Public entry points
 * ------------------------------------------------------------------------ */

void MioPan_VoiceInit(void)
{
    if (voice_ready)
        return;

    for (int i = 0; i < IOP_VOICE_NUM; i++)
    {
        IopVoice *v = &voices[i];

        memset(v, 0, sizeof(*v));
        v->index     = i;
        v->pair      = -1;
        v->pitch     = PITCH_ONE;
        v->block_pos = ADPCM_BLOCK_SAMPLES;
    }

    for (int c = 0; c < IOP_VOICE_CORES; c++)
    {
        master_voll[c] = 0x3fff;
        master_volr[c] = 0x3fff;
        mix_dry_l[c]   = 0x00ffffff;
        mix_dry_r[c]   = 0x00ffffff;
        mix_wet_l[c]   = 0;
        mix_wet_r[c]   = 0;
    }

    if (!SDL_InitSubSystem(SDL_INIT_AUDIO))
    {
        printf("iop_voice: SDL_INIT_AUDIO failed: %s -- running silent\n", SDL_GetError());
        voice_ready = 1;
        return;
    }

    /* The original mode asks for exactly what it always did: S16 stereo at
     * 48 kHz.  A surround mode the device refuses falls back to it; the
     * request stays, so the options screen keeps showing the player's choice,
     * and is tried again only when it changes. */
    int mode = ClampMixing(mixing_request.load());
    mixing_tried = mode;

    SDL_AudioSpec spec;
    MixingSpec(mode, &spec);

    audio_dev = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec);
    if (audio_dev == 0 && mode != MIOPAN_MIXING_ORIGINAL)
    {
        SDL_Log("[port] iop_voice: %s would not open (%s) -- using %s",
                MixingName(mode), SDL_GetError(),
                MixingName(MIOPAN_MIXING_ORIGINAL));
        mode = MIOPAN_MIXING_ORIGINAL;
        MixingSpec(mode, &spec);
        audio_dev = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec);
    }
    if (audio_dev == 0)
    {
        printf("iop_voice: SDL_OpenAudioDevice failed: %s -- running silent\n", SDL_GetError());
        voice_ready = 1;
        return;
    }
    NoteDeviceChannels(audio_dev, spec.channels);

    out_stream = SDL_CreateAudioStream(&spec, &spec);
    if (out_stream == NULL || !SDL_BindAudioStream(audio_dev, out_stream))
    {
        printf("iop_voice: output stream failed: %s -- running silent\n", SDL_GetError());
        if (out_stream != NULL)
        {
            SDL_DestroyAudioStream(out_stream);
            out_stream = NULL;
        }
        SDL_CloseAudioDevice(audio_dev);
        audio_dev   = 0;
        voice_ready = 1;
        return;
    }

    /* The settings are read long before the IOP boots on some paths and long
     * after on others; whichever came first, the stream starts at them. */
    LockVoices();
    ApplyOutputGain();
    mixing_active   = mode;
    out_frame_bytes = SDL_AUDIO_FRAMESIZE(spec);
    UnlockVoices();

    if (output_paused.load())
        SDL_PauseAudioDevice(audio_dev);
    else
        SDL_ResumeAudioDevice(audio_dev);

    voice_quit   = 0;
    voice_thread = SDL_CreateThread(VoiceThreadMain, "iop_voice", NULL);
    if (voice_thread == NULL)
        printf("iop_voice: SDL_CreateThread failed: %s\n", SDL_GetError());
    else
        mixer_running = 1;

    voice_ready = 1;
    printf("iop_voice: audio device %u open, %d voices, mixed\n",
           (unsigned)audio_dev, IOP_VOICE_NUM);
    LogMixing(audio_dev);
}

void MioPan_VoiceShutdown(void)
{
    if (!voice_ready)
        return;

    voice_quit = 1;
    if (voice_thread != NULL)
    {
        SDL_WaitThread(voice_thread, NULL);
        voice_thread = NULL;
    }
    mixer_running = 0;

    LockVoices();
    for (int i = 0; i < IOP_VOICE_NUM; i++)
        voices[i].playing = 0;

    if (out_stream != NULL)
    {
        SDL_DestroyAudioStream(out_stream);
        out_stream = NULL;
    }
    UnlockVoices();

    SDL_LockMutex(device_mutex);
    if (audio_dev != 0)
    {
        SDL_CloseAudioDevice(audio_dev);
        audio_dev = 0;
    }
    SDL_UnlockMutex(device_mutex);

    voice_ready = 0;
}

static IopVoice *VoiceAt(int core, int voice)
{
    if (core < 0 || core >= IOP_VOICE_CORES ||
        voice < 0 || voice >= IOP_VOICE_PER_CORE)
        return NULL;

    return &voices[core * IOP_VOICE_PER_CORE + voice];
}

void MioPan_VoiceKeyOn(int core, u_int mask)
{
    if (!voice_ready)
        return;

    LockVoices();
    for (int i = 0; i < IOP_VOICE_PER_CORE; i++)
    {
        if ((mask >> i) & 1)
        {
            IopVoice *v = VoiceAt(core, i);
            if (v != NULL)
                KeyOnUnlocked(v);
        }
    }
    UnlockVoices();
}

void MioPan_VoiceKeyOff(int core, u_int mask)
{
    if (!voice_ready)
        return;

    LockVoices();
    for (int i = 0; i < IOP_VOICE_PER_CORE; i++)
    {
        if ((mask >> i) & 1)
        {
            IopVoice *v = VoiceAt(core, i);
            if (v != NULL)
                KeyOffUnlocked(v);
        }
    }
    UnlockVoices();
}

void MioPan_VoiceSetStartAddr(int core, int voice, u_int adrs)
{
    if (!voice_ready)
        return;

    LockVoices();
    IopVoice *v = VoiceAt(core, voice);
    if (v != NULL)
        v->ssa = adrs;
    UnlockVoices();
}

void MioPan_VoiceSetLoopAddr(int core, int voice, u_int adrs)
{
    if (!voice_ready)
        return;

    LockVoices();
    IopVoice *v = VoiceAt(core, voice);
    if (v != NULL)
    {
        v->lsa          = adrs;
        v->lsa_host_set = 1;        /* from here the header bit must not win */
    }
    UnlockVoices();
}

void MioPan_VoiceSetParam(int core, int voice, int reg, u_short value)
{
    if (!voice_ready)
        return;

    LockVoices();
    IopVoice *v = VoiceAt(core, voice);
    if (v != NULL)
    {
        switch (reg)
        {
        case SD_VP_VOLL  >> 8: v->voll  = value; break;
        case SD_VP_VOLR  >> 8: v->volr  = value; break;
        case SD_VP_PITCH >> 8: v->pitch = value; break;
        case SD_VP_ADSR1 >> 8: v->adsr1 = value; break;
        case SD_VP_ADSR2 >> 8: v->adsr2 = value; break;
        default:                                break;
        }
    }
    UnlockVoices();
}

/* SD_S_VMIXL / VMIXR / VMIXEL / VMIXER for one core, as iop_libsd.cpp holds
 * them.  The dry pair decides what reaches the output; the effect pair decides
 * what is additionally sent to the reverb, which is EffectMix()'s business and
 * ultimately the `effect` bit in the sound data. */
void MioPan_VoiceSetMixMasks(int core, u_int dry_l, u_int dry_r,
                             u_int wet_l, u_int wet_r)
{
    if (core < 0 || core >= IOP_VOICE_CORES)
        return;

    LockVoices();
    mix_dry_l[core] = dry_l;
    mix_dry_r[core] = dry_r;
    mix_wet_l[core] = wet_l;
    mix_wet_r[core] = wet_r;
    UnlockVoices();
}

/* Declare two voices to be channels of one multi-channel stream.
 *
 * This used to be what kept the pair sample-aligned, and getting it wrong was
 * audible as flanging on speech.  The mixer aligns every voice by construction,
 * so what is left is the lifetime tie: the two channels stop together, which is
 * what keeps a surviving channel from pinning SD_VA_NAX and wedging the stream
 * release.  iop_stream.c's StreamPlay() still calls it -- a PORT: line -- and
 * should keep doing so.  Retired at the next key-on. */
void MioPan_VoiceSetStereoPair(int core0, int voice0, int core1, int voice1)
{
    if (!voice_ready)
        return;

    LockVoices();
    IopVoice *a = VoiceAt(core0, voice0);
    IopVoice *b = VoiceAt(core1, voice1);

    if (a != NULL && b != NULL && a != b)
    {
        a->pair = b->index;
        b->pair = a->index;
        a->pair_armed = 1;
        b->pair_armed = 1;
    }
    UnlockVoices();
}

void MioPan_VoiceSetMasterVolume(int core, u_short voll, u_short volr)
{
    if (core < 0 || core >= IOP_VOICE_CORES)
        return;

    master_voll[core] = voll;
    master_volr[core] = volr;
}

u_int MioPan_VoiceGetNowAddr(int core, int voice)
{
    if (!voice_ready)
        return 0;

    LockVoices();
    IopVoice *v = VoiceAt(core, voice);
    u_int adrs = (v != NULL) ? v->nax : 0;
    UnlockVoices();

    return adrs;
}

/* "Still advancing its own play position", NOT "still making sound".
 *
 * A voice that has ended but whose final block is still being mixed out is
 * deliberately reported as not playing.  Its nax has stopped moving, and
 * sceSdGetAddr()'s SD_VA_NAX case uses this to decide whether to report the
 * engine's position or the voice's current loop address.  An ended SPU2 voice
 * idles on LSAX and so follows a *later* LSAX write -- which is exactly what
 * iop_stream.c relies on when it stops a stream: the voice ends first, and only
 * then does SetLoopAdrsStopBlock() move LSAX to the stop block for
 * IsInStopBlock() to find.  Answering "playing" here pins NAX to a stale
 * snapshot taken before that write, the stop block never arrives, and the
 * release spins forever on "stop voice wait id N adrs ...". */
int MioPan_VoiceIsPlaying(int core, int voice)
{
    if (!voice_ready)
        return 0;

    LockVoices();
    IopVoice *v = VoiceAt(core, voice);
    int playing = (v != NULL) ? v->playing : 0;
    UnlockVoices();

    return playing;
}

void MioPan_VoiceAutoDmaStart(int core, void *ring, u_int size, u_int start_off)
{
    if (core < 0 || core >= IOP_VOICE_CORES || ring == NULL ||
        size < AUTODMA_FRAME)
        return;

    LockVoices();
    {
        AutoDma *ad = &auto_dma[core];

        ad->ring      = (const u_char *)ring;
        ad->size      = size - (size % AUTODMA_FRAME);
        ad->read_off  = (ad->size != 0) ? (start_off % ad->size) : 0;
        ad->read_off -= ad->read_off % AUTODMA_FRAME;
        ad->frame_pos = 0;
        ad->consumed  = 0;
        ad->armed     = 1;
        /* No default level: audioDecResume() writes BVOLL/BVOLR immediately
         * before arming, and inventing one here would make a movie the game
         * has muted audible. */
    }
    UnlockVoices();
}

void MioPan_VoiceAutoDmaStop(int core)
{
    if (core < 0 || core >= IOP_VOICE_CORES)
        return;

    LockVoices();
    auto_dma[core].armed = 0;
    UnlockVoices();
}

u_int MioPan_VoiceAutoDmaGetOffset(int core)
{
    u_int off = 0;

    if (core < 0 || core >= IOP_VOICE_CORES)
        return 0;

    LockVoices();
    {
        AutoDma *ad = &auto_dma[core];

        if (ad->size != 0)
        {
            /* What has been heard = what the mixer has consumed, less what is
             * still queued on the device.  The ring holds four bytes a frame;
             * the queue holds whatever the stream carries -- four bytes of
             * stereo, but 24 or 32 of surround -- so convert through frames.
             * Counting queue bytes as ring bytes would put the movie clock
             * six or eight times too far behind in surround. */
            int queued = (out_stream != NULL)
                       ? SDL_GetAudioStreamQueued(out_stream) : 0;
            u_int behind = (queued > 0)
                         ? (u_int)(queued / out_frame_bytes) * AUTODMA_FRAME_BYTES
                         : 0u;

            if (behind > ad->consumed)
                behind = ad->consumed;

            off = (ad->read_off + ad->size - (behind % ad->size)) % ad->size;
        }
    }
    UnlockVoices();

    return off;
}

void MioPan_VoiceAutoDmaSetVolume(int core, u_short voll, u_short volr)
{
    if (core < 0 || core >= IOP_VOICE_CORES)
        return;

    LockVoices();
    auto_dma[core].voll = voll;
    auto_dma[core].volr = volr;
    UnlockVoices();
}

void MioPan_VoiceSetOutputVolume(float volume)
{
    /* Negated so a NaN lands on full volume rather than in the gain. */
    if (!(volume >= 0.0f))
        volume = volume < 0.0f ? 0.0f : 1.0f;
    if (volume > 1.0f)
        volume = 1.0f;

    output_volume.store(volume);
    LockVoices();
    ApplyOutputGain();
    UnlockVoices();
}

float MioPan_VoiceGetOutputVolume(void)
{
    return output_volume.load();
}

void MioPan_VoiceSetOutputMuted(int muted)
{
    output_muted.store(muted != 0);
    LockVoices();
    ApplyOutputGain();
    UnlockVoices();
}

void MioPan_VoiceSetOutputPaused(int paused)
{
    output_paused.store(paused != 0);

    /* Not under the voice lock: SDL takes the device's own lock here, and the
     * device thread takes it before the stream's, which the mixer takes under
     * ours.  Under device_mutex instead, because a mixing change can reopen
     * the device; one reopened after this takes the state from output_paused. */
    SDL_LockMutex(device_mutex);
    const SDL_AudioDeviceID dev = audio_dev;
    if (dev != 0)
    {
        if (paused)
            SDL_PauseAudioDevice(dev);
        else
            SDL_ResumeAudioDevice(dev);
    }
    SDL_UnlockMutex(device_mutex);
}

void MioPan_VoiceSetMixing(int mode)
{
    mixing_request.store(ClampMixing(mode));
}

int MioPan_VoiceGetMixing(void)
{
    return mixing_request.load();
}

int MioPan_VoiceGetDeviceChannels(void)
{
    SDL_AudioSpec spec;

    /* No lock: a device closed under us by a mixing change only makes the
     * first query fail, and the default device answers instead. */
    const SDL_AudioDeviceID dev = audio_dev;
    if (dev != 0 && SDL_GetAudioDeviceFormat(dev, &spec, NULL))
        return spec.channels;

    if (SDL_WasInit(SDL_INIT_AUDIO) != 0 &&
        SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL))
        return spec.channels;

    return 0;
}

void MioPan_VoiceSetDirection(int core, int voice, float right, float front)
{
    if (core < 0 || core >= IOP_VOICE_CORES ||
        voice < 0 || voice >= IOP_VOICE_PER_CORE)
        return;

    voice_dir[core * IOP_VOICE_PER_CORE + voice].store(
        PackDirection(right, front), std::memory_order_relaxed);
}

void MioPan_VoiceClearDirection(int core, int voice)
{
    if (core < 0 || core >= IOP_VOICE_CORES ||
        voice < 0 || voice >= IOP_VOICE_PER_CORE)
        return;

    voice_dir[core * IOP_VOICE_PER_CORE + voice].store(
        0, std::memory_order_relaxed);
}
