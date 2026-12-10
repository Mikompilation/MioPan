/* ==========================================================================
 *  iop_voice.h  (SPU2 voice engine — PC-port implementation)
 *
 *  The synthesiser half of the SPU2 model.  iop_libsd.cpp owns the registers
 *  and the SPU RAM (8 MB here, the PS2's 2 MB under MIOPAN_PS2_MEMORY=1 --
 *  MioPan_SpuRamSize()); this owns the 48 voices that actually read that
 *  RAM, decode its ADPCM, run the ADSR envelope, mix them into one stream --
 *  the original stereo, or 5.1 / 7.1, see "mixing" below -- and put it on an
 *  audio device.  iop_reverb.cpp is the wet half of that mix.
 *
 *  The split follows the hardware: everything here is driven *from* register
 *  writes (iop_libsd.cpp calls in on key-on, key-off and parameter changes)
 *  and reports back *through* two callbacks -- MioPan_SdVoiceReachedAddress()
 *  for SD_A_IRQA and MioPan_SdSetVoiceEnd() for SD_S_ENDX -- so the ROM's own
 *  polling loops observe real playback rather than the placeholders that stood
 *  in before there was any audio.
 *
 *  Started from MikuPan's src/iop/se/voice.cpp, and has since diverged in four
 *  ways worth knowing:
 *
 *    - Addresses are BYTES here, not half-word indices.  MikuPan's spuRam is
 *      s16[], so its nax/lsa/irqa count half-words; MioPan's sd_ram is u_char[]
 *      and every address the game hands us (0x5050, 0x26ad0, ...) is a byte
 *      offset.  An ADPCM block is 16 bytes / 28 samples.
 *    - There is a real mixer.  MikuPan gives every voice its own SDL audio
 *      stream and lets SDL sum them, resampling inside SDL; that cannot carry
 *      an effect send, because a shared bus needs its contributors aligned in
 *      output time and SDL will not say where a voice's samples landed.  So the
 *      resampler is ours and every voice is summed here.  See iop_voice.cpp.
 *    - No fixed stereo voice pairing.  MikuPan hard-codes voices 0/1 and 46/47
 *      as its music pair; Fatal Frame's iop_stream.c allocates its channels
 *      dynamically.  With one mixer the pairing no longer has to align them at
 *      all -- it only ties their lifetimes together.
 *    - Voice ownership stays in the ROM (iop_snd.c's own tables).  There is no
 *      GetFreeVoice() equivalent here.
 * ======================================================================== */

#ifndef _SDK_IOP_VOICE_H
#define _SDK_IOP_VOICE_H

#include "scetypes.h"

#ifdef __cplusplus
extern "C" {
#endif

#define IOP_VOICE_CORES     2
#define IOP_VOICE_PER_CORE  24
#define IOP_VOICE_NUM       (IOP_VOICE_CORES * IOP_VOICE_PER_CORE)

/* Brings up the audio device, the per-voice streams and the decode thread.
 * Idempotent, and safe to call when there is no audio device at all -- every
 * entry point below degrades to a no-op rather than failing, so a machine with
 * no sound card still runs the game. */
void MioPan_VoiceInit(void);
void MioPan_VoiceShutdown(void);

/* Key on / off, one bit per voice, exactly as SD_S_KON / SD_S_KOFF carry it. */
void MioPan_VoiceKeyOn(int core, u_int mask);
void MioPan_VoiceKeyOff(int core, u_int mask);

/* Register mirrors.  `reg` is the SD_VP_* index (SD_VP_VOLL >> 8 == 0). */
void MioPan_VoiceSetStartAddr(int core, int voice, u_int adrs);
void MioPan_VoiceSetLoopAddr(int core, int voice, u_int adrs);
void MioPan_VoiceSetParam(int core, int voice, int reg, u_short value);
void MioPan_VoiceSetMasterVolume(int core, u_short voll, u_short volr);

/* SD_S_VMIXL / VMIXR / VMIXEL / VMIXER for one core: which voices reach the
 * output, and which are additionally sent to that core's reverb. */
void MioPan_VoiceSetMixMasks(int core, u_int dry_l, u_int dry_r,
                             u_int wet_l, u_int wet_r);

/* Two voices that are channels of one multi-channel stream.  The mixer keeps
 * them sample-aligned on its own; what this still buys is a shared lifetime, so
 * one channel cannot outlive the other and pin SD_VA_NAX.  Retired at the next
 * key-on. */
void MioPan_VoiceSetStereoPair(int core0, int voice0, int core1, int voice1);

/* Real play position, in bytes.  0 when the voice is not sounding, which is
 * what a stopped SPU2 voice reports. */
u_int MioPan_VoiceGetNowAddr(int core, int voice);
int   MioPan_VoiceIsPlaying(int core, int voice);

/* ---- auto-DMA ("external input") --------------------------------------
 *
 * The other way sound reaches a core.  A voice reads ADPCM out of SPU RAM; the
 * auto-DMA streams 16-bit PCM straight from IOP memory into the core's external
 * input mixer, looping over a ring the writer keeps ahead of it.  The movie
 * player is the only user: audiodec.c fills the ring and sceSdBlockTrans()
 * arms it.
 *
 * `ring` is host memory (the IOP arena), `size` its length, `start_off` where
 * to begin.  Stereo is carried as alternating 512-byte blocks, left first --
 * that is the SPU2's own transfer granularity, and it is what the stream's
 * SShd header reports as interSize.
 *
 * GetOffset() answers where playback actually *is*, not where it has been
 * pushed to: audiodec.c subtracts it from its write cursor to decide how far
 * ahead it may fill, so reporting the write position would let it run away. */
void  MioPan_VoiceAutoDmaStart(int core, void *ring, u_int size, u_int start_off);
void  MioPan_VoiceAutoDmaStop(int core);
u_int MioPan_VoiceAutoDmaGetOffset(int core);
void  MioPan_VoiceAutoDmaSetVolume(int core, u_short voll, u_short volr);

/* ---- host output controls ---------------------------------------------
 *
 * The player's volume and the window's background behaviours.  None of these
 * is an SPU2 register: they act on the SDL stream after the mix, so nothing the
 * ROM can read back -- NAX, ENDX, the auto-DMA offset -- ever sees them.
 *
 * Volume and mute are gain only.  The mixer keeps running at full rate, so a
 * muted game is still a game whose voices, streams and movie audio advance in
 * step with it; pausing the device instead would freeze the SPU2's clock under
 * a game that was still running, and the ROM's waits on a voice ending would
 * stall until it came back.
 *
 * Paused is the other case, for when the game itself has stopped: the device
 * stops pulling, the mixer finds its queue full and mixes nothing, and every
 * voice, stream refill and movie audio offset stands still with the game. */

/* Master volume as a slider position, 0..1.  The gain applied is its square,
 * which spreads the audible range across the slider: 0.5 is about -12 dB rather
 * than the -6 dB a linear slider gives, which barely sounds quieter.  May be
 * called before MioPan_VoiceInit(); it is applied once the stream exists. */
void  MioPan_VoiceSetOutputVolume(float volume);
float MioPan_VoiceGetOutputVolume(void);

/* Silence the output without stopping it, for the window's mute-in-background
 * behaviour.  Independent of the volume, which it does not disturb. */
void  MioPan_VoiceSetOutputMuted(int muted);

/* Stop and restart the audio device, for the renderer's background pause. */
void  MioPan_VoiceSetOutputPaused(int paused);

/* ---- mixing: the original stereo, or surround -------------------------
 *
 * ORIGINAL is the SPU2's own mix, sample for sample what it has always been,
 * on a stereo stream opened exactly as before.  It is always available, and
 * nothing below touches it.
 *
 * The surround modes mix the same 48 voices onto a 5.1 or 7.1 speaker ring
 * instead of summing them into two channels.  That works because the SPU2 never
 * mixed stereo tracks: every sound is a mono voice with its own VOLL/VOLR, so
 * each one can be placed again.
 *
 *   - A voice the game positioned in 3D (system/eeiop/snd_3d.c) is placed where
 *     it is around the camera, from the direction MioPan_VoiceSetDirection()
 *     hands in.  The ROM's stereo pan only tells the two ears apart; front and
 *     back differ by about 1 dB in it.
 *   - Every other voice is placed on the front stage, FL - FC - FR, where its
 *     VOLL/VOLR put it between the two speakers.  A centred voice is anchored
 *     in the centre speaker, with half its power there and half still on
 *     FL/FR as the original pair has it, so the centre never runs hotter than
 *     an original channel did.  A hard-left voice is all in FL.
 *   - Movie audio stays on FL/FR.  The reverb return is shared with the side
 *     and back speakers through short delays, so the room surrounds you.
 *   - LFE stays silent: nothing in the game was made for it.
 *
 * Loudness still comes from the registers the ROM writes, so every fade, pause
 * and distance falloff behaves as before; only where a voice is heard changes.
 * A switch takes effect between two mixing passes.  The device is reopened for
 * the new channel count only where that can change what it plays: WASAPI, for
 * one, always runs the system's mix format, and there only the stream changes. */
#define MIOPAN_MIXING_ORIGINAL      0
#define MIOPAN_MIXING_SURROUND_51   1
#define MIOPAN_MIXING_SURROUND_71   2
#define MIOPAN_MIXING_COUNT         3

/* May be called before MioPan_VoiceInit(); the device opens in this mode. */
void  MioPan_VoiceSetMixing(int mode);
int   MioPan_VoiceGetMixing(void);

/* Channels on the device that is playing, or on the default device if none is
 * open yet; 0 if neither can be asked.  A stereo device folds surround back
 * down to two channels, so the options screen says so. */
int   MioPan_VoiceGetDeviceChannels(void);

/* Where a positioned voice is, for the surround modes.  `right` and `front` are
 * the horizontal parts of the unit vector from the listener to the sound, in the
 * listener's own frame, so (0, 1) is straight ahead and (1, 0) is to the right;
 * both near zero, a sound straight above or below, spreads it round the ring.
 * Cleared for a voice that is not positioned.
 *
 * Lock-free, because the EE calls it every frame from the game thread and must
 * never wait for a mixing pass. */
void  MioPan_VoiceSetDirection(int core, int voice, float right, float front);
void  MioPan_VoiceClearDirection(int core, int voice);

#ifdef __cplusplus
}
#endif

#endif /* _SDK_IOP_VOICE_H */
