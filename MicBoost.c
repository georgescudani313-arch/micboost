#import <UIKit/UIKit.h>
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <AudioToolbox/AudioToolbox.h>
#import <AVFoundation/AVFoundation.h>
#import <objc/runtime.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include "fishhook.h"

// ============================================================
//  DANUTXX VIP AUDIO SUITE v7 — BOOST + VOCI + MUZICA + FX
// ============================================================

static volatile int   g_boostEnabled = 1;
static volatile float g_micGain      = 12.0f;  // 1x - 150x
static volatile int   g_spartMode    = 0;      // Hard clipping / Mic spart
static volatile float g_spartDrive   = 0.65f;  // 0.1 - 1.0
static volatile int   g_cleanLoud    = 0;      // Soft-clipping tanh
static volatile float g_bassBoost    = 0.0f;   // 0.0 - 2.5
static volatile float g_trebleBoost  = 0.0f;   // 0.0 - 2.0
static volatile float g_noiseGate    = 0.0f;   // 0.0 - 0.12

static volatile int   g_voiceMode    = 0;      // 0..11
static volatile float g_pitchRatio   = 1.0f;   // 0.55 - 1.75
static volatile float g_echoMix      = 0.0f;   // 0.0 - 0.85
static volatile float g_echoDelayMs  = 200.0f; // 80 - 350 ms

static volatile int   g_fxMode       = 0;      // 0=Off, 1..6
static volatile float g_fxVolume     = 0.70f;
static volatile int   g_killMic      = 0;      // 1 = Mute total

// --- Music Player PCM Engine (Thread-Safe) ---
static int16_t       *g_musicBuf     = NULL;
static size_t         g_musicFrames  = 0;
static float          g_musicSR      = 44100.0f;
static volatile double g_musicPos    = 0.0;
static volatile int   g_musicReady   = 0;
static volatile int   g_musicPlaying = 0;
static volatile int   g_musicReaders = 0;
static volatile float g_musicVol     = 1.0f;   // 0.1 - 3.0
static volatile int   g_musicOnly    = 1;      // 1 = taie vocea cat merge muzica
static volatile int   g_musicLoop    = 1;      // 1 = repeat
static volatile int   g_musicSpart   = 0;      // 1 = muzica earrape

// Telemetrie & VU-metru
static volatile long  g_auHits       = 0;
static volatile long  g_aqHits       = 0;
static volatile long  g_engHits      = 0;
static volatile int   g_gotHooks     = 0;
static volatile int   g_lastBits     = 0;
static volatile int   g_lastIsFloat  = 0;
static volatile int   g_lastSR       = 48000;
static volatile float g_vuLevel      = 0.0f;

// --- Buffere si stare DSP ---
#define PITCH_BUF_SIZE 4096
#define PITCH_MASK     (PITCH_BUF_SIZE - 1)
static float g_pitchBuf[PITCH_BUF_SIZE];
static int   g_pWrite = 0;
static float g_pPhase = 0.0f;

#define ECHO_SIZE 32768
#define ECHO_MASK (ECHO_SIZE - 1)
static float g_echoBuf[ECHO_SIZE];
static int   g_echoIdx = 0;

static float g_hpX = 0.0f, g_hpY = 0.0f;
static float g_lpY = 0.0f;
static float g_bassLp = 0.0f;
static float g_trebLp = 0.0f;
static float g_envLevel = 0.0f;
static float g_gateGain = 1.0f;

static float g_robotPhase  = 0.0f;
static float g_lfoPhase    = 0.0f;
static float g_fxPhase1    = 0.0f;
static float g_fxPhase2    = 0.0f;
static float g_fxPhase3    = 0.0f;
static float g_fxLfo       = 0.0f;
static float g_windLp      = 0.0f;
static uint32_t g_rngState = 0x1337CAFE;

static inline float fast_noise(void) {
    uint32_t x = g_rngState;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_rngState = x;
    return ((float)(x & 0xFFFF) / 32768.0f) - 1.0f;
}

static void apply_hw_gain(void) {
    AVAudioSession *session = [AVAudioSession sharedInstance];
    if (session.isInputGainSettable) {
        float target = g_boostEnabled ? 1.0f : 0.5f;
        if (fabsf(session.inputGain - target) > 0.05f) {
            [session setInputGain:target error:nil];
        }
    }
}

static inline float read_pitch_delay(float delay) {
    float rpos = (float)g_pWrite - delay;
    if (rpos < 0.0f) rpos += (float)PITCH_BUF_SIZE;
    int i0 = ((int)rpos) & PITCH_MASK;
    int i1 = (i0 + 1) & PITCH_MASK;
    float frac = rpos - floorf(rpos);
    return g_pitchBuf[i0] * (1.0f - frac) + g_pitchBuf[i1] * frac;
}

static inline float apply_hpf(float x, float fc, float sr) {
    float rc = 1.0f / (6.2831853f * fc);
    float dt = 1.0f / sr;
    float a = rc / (rc + dt);
    g_hpY = a * (g_hpY + x - g_hpX);
    g_hpX = x;
    return g_hpY;
}

static inline float apply_lpf(float x, float fc, float sr) {
    float rc = 1.0f / (6.2831853f * fc);
    float dt = 1.0f / sr;
    float a = dt / (rc + dt);
    g_lpY = g_lpY + a * (x - g_lpY);
    return g_lpY;
}

static inline float synth_fx_sample(int fx, float sr) {
    const float TWO_PI = 6.2831853f;
    if (fx == 1) {
        g_fxLfo += (TWO_PI * 0.95f) / sr;
        if (g_fxLfo > TWO_PI) g_fxLfo -= TWO_PI;
        float freq = 1080.0f + 400.0f * sinf(g_fxLfo);
        g_fxPhase1 += (TWO_PI * freq) / sr;
        if (g_fxPhase1 > TWO_PI) g_fxPhase1 -= TWO_PI;
        return tanhf(sinf(g_fxPhase1) * 2.2f) * 0.85f;
    } else if (fx == 2) {
        g_fxPhase1 += 392.0f / sr; if (g_fxPhase1 >= 1.0f) g_fxPhase1 -= 1.0f;
        g_fxPhase2 += 418.0f / sr; if (g_fxPhase2 >= 1.0f) g_fxPhase2 -= 1.0f;
        g_fxPhase3 += 496.0f / sr; if (g_fxPhase3 >= 1.0f) g_fxPhase3 -= 1.0f;
        float saw = ((2.0f * g_fxPhase1 - 1.0f) +
                     (2.0f * g_fxPhase2 - 1.0f) +
                     (2.0f * g_fxPhase3 - 1.0f)) * 0.38f;
        return tanhf(saw * 2.4f);
    } else if (fx == 3) {
        g_fxPhase1 += (TWO_PI * 1000.0f) / sr;
        if (g_fxPhase1 > TWO_PI) g_fxPhase1 -= TWO_PI;
        return sinf(g_fxPhase1) * 0.85f;
    } else if (fx == 4) {
        g_fxPhase1 += (TWO_PI * 50.0f) / sr;
        if (g_fxPhase1 > TWO_PI) g_fxPhase1 -= TWO_PI;
        float hum = sinf(g_fxPhase1) * 0.40f + sinf(g_fxPhase1 * 3.0f) * 0.25f;
        float n = fast_noise();
        float crackle = (fabsf(n) > 0.82f) ? (n * 1.4f) : (n * 0.18f);
        return tanhf((hum + crackle) * 1.8f);
    } else if (fx == 5) {
        g_fxLfo += (TWO_PI * 0.45f) / sr;
        if (g_fxLfo > TWO_PI) g_fxLfo -= TWO_PI;
        float gust = 0.55f + 0.45f * sinf(g_fxLfo);
        float n = fast_noise();
        g_windLp = g_windLp * 0.92f + n * 0.08f;
        return tanhf(g_windLp * 4.5f * gust);
    } else if (fx == 6) {
        g_fxLfo += (TWO_PI * 4.2f) / sr;
        if (g_fxLfo > TWO_PI) g_fxLfo -= TWO_PI;
        float gate = (sinf(g_fxLfo) > 0.0f) ? 1.0f : 0.0f;
        g_fxPhase1 += (TWO_PI * 1950.0f) / sr;
        if (g_fxPhase1 > TWO_PI) g_fxPhase1 -= TWO_PI;
        return sinf(g_fxPhase1) * gate * 0.85f;
    }
    return 0.0f;
}

static inline float read_music_sample(float sr) {
    if (!g_musicPlaying || !g_musicReady || !g_musicBuf || g_musicFrames == 0) return 0.0f;
    double pos = g_musicPos;
    size_t i0 = (size_t)pos;
    if (i0 >= g_musicFrames) {
        if (g_musicLoop) {
            g_musicPos = 0.0;
            i0 = 0;
            pos = 0.0;
        } else {
            g_musicPlaying = 0;
            g_musicPos = 0.0;
            return 0.0f;
        }
    }
    size_t i1 = (i0 + 1 < g_musicFrames) ? (i0 + 1) : i0;
    float frac = (float)(pos - (double)i0);
    float s0 = (float)g_musicBuf[i0] / 32768.0f;
    float s1 = (float)g_musicBuf[i1] / 32768.0f;
    float m = s0 * (1.0f - frac) + s1 * frac;

    float mVol = g_musicVol;
    m *= mVol;
    if (g_musicSpart) {
        m *= 4.5f;
        if (m > 0.28f) m = 1.0f;
        else if (m < -0.28f) m = -1.0f;
        else m /= 0.28f;
    } else if (mVol > 1.05f) {
        m = tanhf(m);
    }

    pos += (double)g_musicSR / (double)sr;
    if (pos >= (double)g_musicFrames) {
        if (g_musicLoop) {
            pos = 0.0;
        } else {
            g_musicPlaying = 0;
            pos = 0.0;
        }
    }
    g_musicPos = pos;
    return m;
}

static inline float process_sample(float x, float sr) {
    if (sr < 8000.0f) sr = 48000.0f;

    // 0. Kill Mic / Mute Total
    if (g_killMic) {
        g_vuLevel *= 0.98f;
        return 0.0f;
    }

    int fx = g_fxMode;
    float fxVol = g_fxVolume;

    if (fx == 3) {
        float beep = synth_fx_sample(3, sr) * fxVol;
        float a = fabsf(beep);
        if (a > g_vuLevel) g_vuLevel = a;
        return beep;
    }

    // Citeste muzica din buffer (daca canta)
    int playingMusic = (g_musicPlaying && g_musicReady && g_musicBuf != NULL);
    float mSamp = playingMusic ? read_music_sample(sr) : 0.0f;

    // Daca e activ "Doar Muzica", nu mai procesam vocea de la mic
    if (playingMusic && g_musicOnly) {
        x = mSamp;
    } else {
        if (g_boostEnabled) {
            // 1. Noise Gate
            float gateThresh = g_noiseGate;
            if (gateThresh > 0.001f) {
                float ax = fabsf(x);
                g_envLevel = (ax > g_envLevel) ? (g_envLevel * 0.90f + ax * 0.10f)
                                               : (g_envLevel * 0.9985f + ax * 0.0015f);
                float targetGate = (g_envLevel >= gateThresh) ? 1.0f : 0.0f;
                g_gateGain = g_gateGain * 0.992f + targetGate * 0.008f;
                x *= g_gateGain;
            }

            // 2. Pitch Shifter Dual-Tap Hann
            int vmode = g_voiceMode;
            float pitch = g_pitchRatio;
            if (vmode == 9) {
                g_lfoPhase += (6.2831853f * 6.5f) / sr;
                if (g_lfoPhase > 6.2831853f) g_lfoPhase -= 6.2831853f;
                pitch *= (1.0f + 0.09f * sinf(g_lfoPhase));
            }

            g_pitchBuf[g_pWrite] = x;
            if (fabsf(pitch - 1.0f) > 0.012f) {
                float winLen = sr * 0.036f;
                if (winLen < 256.0f) winLen = 256.0f;
                if (winLen > 2048.0f) winLen = 2048.0f;

                float p1 = g_pPhase;
                float p2 = p1 + 0.5f;
                if (p2 >= 1.0f) p2 -= 1.0f;

                float d1 = 2.0f + p1 * winLen;
                float d2 = 2.0f + p2 * winLen;

                float w1 = 0.5f * (1.0f - cosf(6.2831853f * p1));
                float w2 = 0.5f * (1.0f - cosf(6.2831853f * p2));

                x = read_pitch_delay(d1) * w1 + read_pitch_delay(d2) * w2;

                g_pPhase += (1.0f - pitch) / winLen;
                while (g_pPhase >= 1.0f) g_pPhase -= 1.0f;
                while (g_pPhase < 0.0f) g_pPhase += 1.0f;
            }
            g_pWrite = (g_pWrite + 1) & PITCH_MASK;

            // 3. Modelare timbru / EQ 12 voci
            if (vmode == 1) {
                x = apply_hpf(x, 240.0f, sr) * 1.22f;
            } else if (vmode == 2) {
                x = apply_hpf(x, 300.0f, sr) * 1.25f;
            } else if (vmode == 3) {
                x = apply_lpf(x, 3200.0f, sr) * 1.18f;
            } else if (vmode == 4) {
                x = apply_lpf(x, 2100.0f, sr);
                x = tanhf(x * 2.1f);
            } else if (vmode == 5) {
                x = apply_hpf(x, 340.0f, sr) * 1.25f;
            } else if (vmode == 6) {
                x = apply_hpf(x, 480.0f, sr);
                x = apply_lpf(x, 2400.0f, sr);
                x = tanhf(x * 3.0f) + fast_noise() * 0.018f;
            } else if (vmode == 7) {
                x = apply_hpf(x, 650.0f, sr);
                x = apply_lpf(x, 2800.0f, sr);
                x = tanhf(x * 4.2f);
            } else if (vmode == 8) {
                g_robotPhase += (6.2831853f * 60.0f) / sr;
                if (g_robotPhase > 6.2831853f) g_robotPhase -= 6.2831853f;
                float mod = x * sinf(g_robotPhase) * 1.55f;
                x = x * 0.22f + mod * 0.78f;
            } else if (vmode == 9) {
                g_robotPhase += (6.2831853f * 32.0f) / sr;
                if (g_robotPhase > 6.2831853f) g_robotPhase -= 6.2831853f;
                x = x * (0.72f + 0.35f * sinf(g_robotPhase));
            } else if (vmode == 11) {
                x = apply_hpf(x, 320.0f, sr);
                x = apply_lpf(x, 2900.0f, sr);
                x = tanhf(x * 1.6f);
            }

            // 4. EQ Custom (Bass & Claritate)
            float bass = g_bassBoost;
            float treb = g_trebleBoost;
            if (bass > 0.02f || treb > 0.02f) {
                float aBass = (6.2831853f * 210.0f / sr);
                if (aBass > 0.5f) aBass = 0.5f;
                g_bassLp += aBass * (x - g_bassLp);

                float aTreb = (6.2831853f * 3100.0f / sr);
                if (aTreb > 0.8f) aTreb = 0.8f;
                g_trebLp += aTreb * (x - g_trebLp);

                x = x + (g_bassLp * bass) + ((x - g_trebLp) * treb);
            }

            // 5. Ecou / Pestera
            float echoMix = g_echoMix;
            if (vmode == 10 && echoMix < 0.55f) echoMix = 0.55f;
            if (echoMix > 0.01f) {
                int dSamp = (int)(sr * (g_echoDelayMs * 0.001f));
                if (dSamp < 128) dSamp = 128;
                if (dSamp >= ECHO_SIZE) dSamp = ECHO_SIZE - 1;
                float delayed = g_echoBuf[(g_echoIdx - dSamp) & ECHO_MASK];
                float fb = (vmode == 10) ? 0.58f : 0.42f;
                g_echoBuf[g_echoIdx] = x + delayed * fb;
                g_echoIdx = (g_echoIdx + 1) & ECHO_MASK;
                x = x + delayed * echoMix;
            }

            // 6. Amplificare + Clean Loud / Mic Spart
            float gain = g_micGain;
            if (gain > 1.01f) x *= gain;

            if (g_spartMode) {
                float drive = 1.0f + g_spartDrive * 5.0f;
                x *= drive;
                float thresh = 0.50f - g_spartDrive * 0.34f;
                if (x > thresh) x = 1.0f;
                else if (x < -thresh) x = -1.0f;
                else x /= thresh;
            } else if (g_cleanLoud) {
                x = tanhf(x * 1.35f);
            }
        }

        // Mixeaza muzica peste voce (mod DJ)
        if (playingMusic) {
            x = x * 0.68f + mSamp;
        }
    }

    // 7. Mixare FX Soundboard
    if (fx > 0 && fx != 3) {
        float fxSamp = synth_fx_sample(fx, sr) * fxVol;
        x = x * 0.72f + fxSamp;
    }

    if (x > 1.0f) x = 1.0f;
    else if (x < -1.0f) x = -1.0f;

    float absOut = fabsf(x);
    if (absOut > g_vuLevel) g_vuLevel = absOut;

    return x;
}

static void boost_pcm_buffer(void *data, UInt32 byteSize, const AudioStreamBasicDescription *asbd) {
    if (!data || byteSize == 0 || !asbd) return;
    g_lastBits = (int)asbd->mBitsPerChannel;
    g_lastIsFloat = (asbd->mFormatFlags & kAudioFormatFlagIsFloat) ? 1 : 0;
    if (asbd->mSampleRate > 1000.0) g_lastSR = (int)asbd->mSampleRate;

    if (!g_boostEnabled && !g_killMic && g_fxMode == 0 && !g_musicPlaying) {
        g_vuLevel *= 0.90f;
        return;
    }

    __sync_fetch_and_add(&g_musicReaders, 1);
    float sr = (float)asbd->mSampleRate;
    if ((asbd->mFormatFlags & kAudioFormatFlagIsFloat) && asbd->mBitsPerChannel == 32) {
        float *samples = (float *)data;
        UInt32 count = byteSize / sizeof(float);
        for (UInt32 j = 0; j < count; j++) {
            samples[j] = process_sample(samples[j], sr);
        }
    } else if (asbd->mBitsPerChannel == 16) {
        int16_t *samples = (int16_t *)data;
        UInt32 count = byteSize / sizeof(int16_t);
        for (UInt32 j = 0; j < count; j++) {
            float norm = (float)samples[j] / 32768.0f;
            float out = process_sample(norm, sr);
            samples[j] = (int16_t)(out * 32767.0f);
        }
    } else if (asbd->mBitsPerChannel == 32) {
        int32_t *samples = (int32_t *)data;
        UInt32 count = byteSize / sizeof(int32_t);
        for (UInt32 j = 0; j < count; j++) {
            float norm = (float)((double)samples[j] / 2147483648.0);
            float out = process_sample(norm, sr);
            samples[j] = (int32_t)((double)out * 2147483647.0);
        }
    }
    __sync_fetch_and_sub(&g_musicReaders, 1);
}

// ============================================================
//  AUDIO HOOKS (AudioUnit + AudioQueue + AVAudioEngine + GOT)
// ============================================================

typedef OSStatus (*AudioUnitRender_t)(
    AudioUnit inUnit, AudioUnitRenderActionFlags *ioActionFlags,
    const AudioTimeStamp *inTimeStamp, UInt32 inOutputBusNumber,
    UInt32 inNumberFrames, AudioBufferList *ioData
);
static AudioUnitRender_t orig_AudioUnitRender = NULL;

static OSStatus hooked_AudioUnitRender(
    AudioUnit inUnit, AudioUnitRenderActionFlags *ioActionFlags,
    const AudioTimeStamp *inTimeStamp, UInt32 inOutputBusNumber,
    UInt32 inNumberFrames, AudioBufferList *ioData
) {
    if (!orig_AudioUnitRender) return -1;
    OSStatus status = orig_AudioUnitRender(
        inUnit, ioActionFlags, inTimeStamp, inOutputBusNumber, inNumberFrames, ioData
    );
    if (status == noErr && inOutputBusNumber == 1 && ioData != NULL) {
        __sync_fetch_and_add(&g_auHits, 1);
        AudioStreamBasicDescription asbd;
        UInt32 size = sizeof(asbd);
        if (AudioUnitGetProperty(inUnit, kAudioUnitProperty_StreamFormat,
                                 kAudioUnitScope_Output, inOutputBusNumber,
                                 &asbd, &size) == noErr) {
            for (UInt32 i = 0; i < ioData->mNumberBuffers; i++) {
                AudioBuffer *buf = &ioData->mBuffers[i];
                boost_pcm_buffer(buf->mData, buf->mDataByteSize, &asbd);
            }
        }
    }
    return status;
}

typedef OSStatus (*AudioQueueNewInput_t)(
    const AudioStreamBasicDescription *inFormat, AudioQueueInputCallback inCallbackProc,
    void *inUserData, CFRunLoopRef inCallbackRunLoop, CFStringRef inCallbackRunLoopMode,
    UInt32 inFlags, AudioQueueRef *outAQ
);
static AudioQueueNewInput_t orig_AudioQueueNewInput = NULL;

typedef struct {
    AudioQueueInputCallback origCallback;
    void *origUserData;
    AudioStreamBasicDescription format;
} AQHookContext;

static AQHookContext g_aqSlots[32];
static int g_aqSlotIdx = 0;

static void hooked_AQInputCallback(
    void *inUserData, AudioQueueRef inAQ, AudioQueueBufferRef inBuffer,
    const AudioTimeStamp *inStartTime, UInt32 inNumPackets,
    const AudioStreamPacketDescription *inPacketDesc
) {
    AQHookContext *ctx = (AQHookContext *)inUserData;
    if (inBuffer && ctx) {
        __sync_fetch_and_add(&g_aqHits, 1);
        boost_pcm_buffer(inBuffer->mAudioData, inBuffer->mAudioDataByteSize, &ctx->format);
        if (ctx->origCallback) {
            ctx->origCallback(ctx->origUserData, inAQ, inBuffer, inStartTime, inNumPackets, inPacketDesc);
        }
    }
}

static OSStatus hooked_AudioQueueNewInput(
    const AudioStreamBasicDescription *inFormat, AudioQueueInputCallback inCallbackProc,
    void *inUserData, CFRunLoopRef inCallbackRunLoop, CFStringRef inCallbackRunLoopMode,
    UInt32 inFlags, AudioQueueRef *outAQ
) {
    if (!orig_AudioQueueNewInput) return -1;
    if (inFormat && inCallbackProc) {
        int idx = __sync_fetch_and_add(&g_aqSlotIdx, 1) % 32;
        g_aqSlots[idx].origCallback = inCallbackProc;
        g_aqSlots[idx].origUserData = inUserData;
        g_aqSlots[idx].format = *inFormat;
        return orig_AudioQueueNewInput(
            inFormat, hooked_AQInputCallback, &g_aqSlots[idx],
            inCallbackRunLoop, inCallbackRunLoopMode, inFlags, outAQ
        );
    }
    return orig_AudioQueueNewInput(
        inFormat, inCallbackProc, inUserData,
        inCallbackRunLoop, inCallbackRunLoopMode, inFlags, outAQ
    );
}

static int patch_got_in_image(const struct mach_header_64 *header, intptr_t slide,
                              void *target_fn, void *replacement_fn) {
    if (!header || header->magic != MH_MAGIC_64 || !target_fn || !replacement_fn) return 0;
    int patched = 0;
    uintptr_t cur = (uintptr_t)header + sizeof(struct mach_header_64);
    for (uint32_t i = 0; i < header->ncmds; i++) {
        const struct load_command *lc = (const struct load_command *)cur;
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;
            if (strcmp(seg->segname, "__DATA") == 0 ||
                strcmp(seg->segname, "__DATA_CONST") == 0 ||
                strcmp(seg->segname, "__AUTH_CONST") == 0 ||
                strcmp(seg->segname, "__AUTH") == 0) {
                const struct section_64 *secs = (const struct section_64 *)(seg + 1);
                for (uint32_t j = 0; j < seg->nsects; j++) {
                    const struct section_64 *sec = &secs[j];
                    uint32_t stype = sec->flags & SECTION_TYPE;
                    int is_ptr_sec = (stype == S_NON_LAZY_SYMBOL_POINTERS ||
                                      stype == S_LAZY_SYMBOL_POINTERS ||
                                      strncmp(sec->sectname, "__got", 5) == 0 ||
                                      strncmp(sec->sectname, "__auth_got", 10) == 0 ||
                                      strncmp(sec->sectname, "__la_symbol_ptr", 15) == 0 ||
                                      strncmp(sec->sectname, "__nl_symbol_ptr", 15) == 0);
                    if (!is_ptr_sec || sec->size < sizeof(void *)) continue;
                    void **slots = (void **)((uintptr_t)sec->addr + (uintptr_t)slide);
                    size_t count = (size_t)(sec->size / sizeof(void *));
                    for (size_t k = 0; k < count; k++) {
                        if (slots[k] == target_fn) {
                            uintptr_t page = (uintptr_t)&slots[k] & ~((uintptr_t)vm_page_size - 1);
                            kern_return_t kr = vm_protect(mach_task_self(), (vm_address_t)page,
                                                          (vm_size_t)vm_page_size, FALSE,
                                                          VM_PROT_READ | VM_PROT_WRITE);
                            if (kr != KERN_SUCCESS) {
                                kr = vm_protect(mach_task_self(), (vm_address_t)page,
                                                (vm_size_t)vm_page_size, FALSE,
                                                VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
                            }
                            if (kr == KERN_SUCCESS) {
                                slots[k] = replacement_fn;
                                patched++;
                            }
                        }
                    }
                }
            }
        }
        cur += lc->cmdsize;
    }
    return patched;
}

static void patch_got_all(void) {
    uint32_t imgCount = _dyld_image_count();
    for (uint32_t i = 0; i < imgCount; i++) {
        const char *name = _dyld_get_image_name(i);
        if (!name) continue;
        if (strstr(name, "MicBoost") != NULL) continue;
        if (strncmp(name, "/System/", 8) == 0 || strncmp(name, "/usr/lib/", 9) == 0) continue;

        const struct mach_header_64 *hdr = (const struct mach_header_64 *)_dyld_get_image_header(i);
        intptr_t slide = _dyld_get_image_vmaddr_slide(i);

        if (orig_AudioUnitRender) {
            int p = patch_got_in_image(hdr, slide, (void *)orig_AudioUnitRender, (void *)hooked_AudioUnitRender);
            if (p > 0) __sync_fetch_and_add(&g_gotHooks, p);
        }
        if (orig_AudioQueueNewInput) {
            int p = patch_got_in_image(hdr, slide, (void *)orig_AudioQueueNewInput, (void *)hooked_AudioQueueNewInput);
            if (p > 0) __sync_fetch_and_add(&g_gotHooks, p);
        }
    }
}

@implementation AVAudioNode (MicBoostSwizzle)
- (void)mb_installTapOnBus:(AVAudioNodeBus)bus
                bufferSize:(AVAudioFrameCount)bufferSize
                    format:(AVAudioFormat *)format
                     block:(AVAudioNodeTapBlock)tapBlock {
    AVAudioNodeTapBlock wrapped = ^(AVAudioPCMBuffer *buffer, AVAudioTime *when) {
        __sync_fetch_and_add(&g_engHits, 1);
        if (buffer) {
            float sr = (float)buffer.format.sampleRate;
            if (sr > 1000.0f) g_lastSR = (int)sr;
            if (g_boostEnabled || g_killMic || g_fxMode > 0 || g_musicPlaying) {
                __sync_fetch_and_add(&g_musicReaders, 1);
                AVAudioChannelCount chCount = buffer.format.channelCount;
                AVAudioFrameCount frames = buffer.frameLength;
                if (buffer.floatChannelData) {
                    g_lastBits = 32; g_lastIsFloat = 1;
                    for (AVAudioChannelCount ch = 0; ch < chCount; ch++) {
                        float *samples = buffer.floatChannelData[ch];
                        for (AVAudioFrameCount i = 0; i < frames; i++) {
                            samples[i] = process_sample(samples[i], sr);
                        }
                    }
                } else if (buffer.int16ChannelData) {
                    g_lastBits = 16; g_lastIsFloat = 0;
                    for (AVAudioChannelCount ch = 0; ch < chCount; ch++) {
                        int16_t *samples = buffer.int16ChannelData[ch];
                        for (AVAudioFrameCount i = 0; i < frames; i++) {
                            float norm = (float)samples[i] / 32768.0f;
                            samples[i] = (int16_t)(process_sample(norm, sr) * 32767.0f);
                        }
                    }
                } else if (buffer.int32ChannelData) {
                    g_lastBits = 32; g_lastIsFloat = 0;
                    for (AVAudioChannelCount ch = 0; ch < chCount; ch++) {
                        int32_t *samples = buffer.int32ChannelData[ch];
                        for (AVAudioFrameCount i = 0; i < frames; i++) {
                            float norm = (float)((double)samples[i] / 2147483648.0);
                            samples[i] = (int32_t)((double)process_sample(norm, sr) * 2147483647.0);
                        }
                    }
                }
                __sync_fetch_and_sub(&g_musicReaders, 1);
            }
        }
        if (tapBlock) tapBlock(buffer, when);
    };
    [self mb_installTapOnBus:bus bufferSize:bufferSize format:format block:wrapped];
}
@end

// ============================================================
//  UI VIP EDITION — LED NEON + 5 TAB-URI CU SCROLL
// ============================================================

static void apply_led_theme(CALayer *layer, int themeIdx, CGFloat glowRadius) {
    [layer removeAnimationForKey:@"vipBorderLED"];
    [layer removeAnimationForKey:@"vipGlowLED"];
    [layer removeAnimationForKey:@"vipShadowColorLED"];

    layer.borderWidth = 1.7;
    layer.shadowOffset = CGSizeZero;
    layer.shadowOpacity = 0.95;
    layer.shadowRadius = glowRadius;

    if (themeIdx == 1) {
        NSArray *colors = @[
            (__bridge id)[UIColor colorWithRed:0.65 green:0.15 blue:1.0 alpha:1.0].CGColor,
            (__bridge id)[UIColor colorWithRed:1.00 green:0.15 blue:0.55 alpha:1.0].CGColor,
            (__bridge id)[UIColor colorWithRed:1.00 green:0.25 blue:0.20 alpha:1.0].CGColor,
            (__bridge id)[UIColor colorWithRed:0.10 green:0.95 blue:0.85 alpha:1.0].CGColor,
            (__bridge id)[UIColor colorWithRed:0.25 green:1.00 blue:0.45 alpha:1.0].CGColor,
            (__bridge id)[UIColor colorWithRed:0.65 green:0.15 blue:1.0 alpha:1.0].CGColor
        ];
        layer.borderColor = (__bridge CGColorRef)colors[0];
        layer.shadowColor = (__bridge CGColorRef)colors[0];

        CAKeyframeAnimation *bAnim = [CAKeyframeAnimation animationWithKeyPath:@"borderColor"];
        bAnim.values = colors; bAnim.duration = 4.0; bAnim.repeatCount = HUGE_VALF; bAnim.removedOnCompletion = NO;
        [layer addAnimation:bAnim forKey:@"vipBorderLED"];

        CAKeyframeAnimation *sAnim = [CAKeyframeAnimation animationWithKeyPath:@"shadowColor"];
        sAnim.values = colors; sAnim.duration = 4.0; sAnim.repeatCount = HUGE_VALF; sAnim.removedOnCompletion = NO;
        [layer addAnimation:sAnim forKey:@"vipShadowColorLED"];
    } else {
        UIColor *c1, *c2;
        if (themeIdx == 2) {
            c1 = [UIColor colorWithRed:0.85 green:0.08 blue:0.20 alpha:1.0];
            c2 = [UIColor colorWithRed:1.00 green:0.32 blue:0.42 alpha:1.0];
        } else if (themeIdx == 3) {
            c1 = [UIColor colorWithRed:0.05 green:0.65 blue:0.95 alpha:1.0];
            c2 = [UIColor colorWithRed:0.35 green:0.95 blue:1.00 alpha:1.0];
        } else if (themeIdx == 4) {
            c1 = [UIColor colorWithRed:0.08 green:0.80 blue:0.35 alpha:1.0];
            c2 = [UIColor colorWithRed:0.40 green:1.00 blue:0.60 alpha:1.0];
        } else if (themeIdx == 5) {
            c1 = [UIColor colorWithRed:0.88 green:0.65 blue:0.12 alpha:1.0];
            c2 = [UIColor colorWithRed:1.00 green:0.88 blue:0.40 alpha:1.0];
        } else {
            c1 = [UIColor colorWithRed:0.55 green:0.10 blue:0.96 alpha:1.0];
            c2 = [UIColor colorWithRed:0.93 green:0.32 blue:1.00 alpha:1.0];
        }

        layer.borderColor = c1.CGColor;
        layer.shadowColor = c2.CGColor;

        CABasicAnimation *borderAnim = [CABasicAnimation animationWithKeyPath:@"borderColor"];
        borderAnim.fromValue = (__bridge id)c1.CGColor;
        borderAnim.toValue = (__bridge id)c2.CGColor;
        borderAnim.duration = 1.25; borderAnim.autoreverses = YES; borderAnim.repeatCount = HUGE_VALF; borderAnim.removedOnCompletion = NO;
        [layer addAnimation:borderAnim forKey:@"vipBorderLED"];
    }

    CABasicAnimation *glowAnim = [CABasicAnimation animationWithKeyPath:@"shadowRadius"];
    glowAnim.fromValue = @(glowRadius * 0.45);
    glowAnim.toValue = @(glowRadius * 1.28);
    glowAnim.duration = 1.25; glowAnim.autoreverses = YES; glowAnim.repeatCount = HUGE_VALF; glowAnim.removedOnCompletion = NO;
    [layer addAnimation:glowAnim forKey:@"vipGlowLED"];
}

static UIColor *accent_for_theme(int themeIdx) {
    switch (themeIdx) {
        case 1: return [UIColor colorWithRed:0.92 green:0.35 blue:1.00 alpha:1.0];
        case 2: return [UIColor colorWithRed:1.00 green:0.25 blue:0.38 alpha:1.0];
        case 3: return [UIColor colorWithRed:0.20 green:0.88 blue:1.00 alpha:1.0];
        case 4: return [UIColor colorWithRed:0.25 green:0.95 blue:0.50 alpha:1.0];
        case 5: return [UIColor colorWithRed:1.00 green:0.80 blue:0.25 alpha:1.0];
        default: return [UIColor colorWithRed:0.74 green:0.28 blue:1.00 alpha:1.0];
    }
}

@interface MicBoostVIP : NSObject <UIDocumentPickerDelegate>
@property (nonatomic, assign) int themeIdx;
@property (nonatomic, assign) float menuAlpha;
@property (nonatomic, assign) int compactBar;
@property (nonatomic, assign) int activeTab;
@property (nonatomic, assign) BOOL monitorMusic;
@property (nonatomic, assign) BOOL isSeeking;

@property (nonatomic, strong) NSURL *currentTrackURL;
@property (nonatomic, strong) NSString *currentTrackName;
@property (nonatomic, strong) AVAudioPlayer *monitorPlayer;
@property (nonatomic, strong) NSArray<NSURL *> *playlistURLs;

@property (nonatomic, strong) UIButton *floatBar;
@property (nonatomic, strong) UIView *liveDot;
@property (nonatomic, strong) UIView *panel;
@property (nonatomic, strong) UILabel *creditLabel;
@property (nonatomic, strong) CAGradientLayer *ledLine;

@property (nonatomic, strong) NSMutableArray<UIButton *> *tabButtons;
@property (nonatomic, strong) NSMutableArray<UIScrollView *> *tabScrolls;

// Tab 0: BOOST
@property (nonatomic, strong) UISwitch *masterSwitch;
@property (nonatomic, strong) UIView *vuFill;
@property (nonatomic, strong) UILabel *gainLabel;
@property (nonatomic, strong) UISlider *gainSlider;
@property (nonatomic, strong) UISwitch *spartSwitch;
@property (nonatomic, strong) UILabel *spartDriveLabel;
@property (nonatomic, strong) UISlider *spartDriveSlider;
@property (nonatomic, strong) UISwitch *cleanSwitch;
@property (nonatomic, strong) UILabel *bassLabel;
@property (nonatomic, strong) UISlider *bassSlider;
@property (nonatomic, strong) UILabel *trebLabel;
@property (nonatomic, strong) UISlider *trebSlider;
@property (nonatomic, strong) UILabel *gateLabel;
@property (nonatomic, strong) UISlider *gateSlider;

// Tab 1: VOCI
@property (nonatomic, strong) NSMutableArray<UIButton *> *voiceButtons;
@property (nonatomic, strong) UILabel *pitchLabel;
@property (nonatomic, strong) UISlider *pitchSlider;
@property (nonatomic, strong) UILabel *echoMixLabel;
@property (nonatomic, strong) UISlider *echoMixSlider;
@property (nonatomic, strong) UILabel *echoDelayLabel;
@property (nonatomic, strong) UISlider *echoDelaySlider;

// Tab 2: MUZICA
@property (nonatomic, strong) UIButton *addMusicBtn;
@property (nonatomic, strong) UILabel *trackNameLabel;
@property (nonatomic, strong) UIButton *playPauseBtn;
@property (nonatomic, strong) UIButton *stopMusicBtn;
@property (nonatomic, strong) UILabel *timeLabel;
@property (nonatomic, strong) UISlider *seekSlider;
@property (nonatomic, strong) UILabel *musicVolLabel;
@property (nonatomic, strong) UISlider *musicVolSlider;
@property (nonatomic, strong) UISwitch *musicOnlySwitch;
@property (nonatomic, strong) UISwitch *musicMonitorSwitch;
@property (nonatomic, strong) UISwitch *musicLoopSwitch;
@property (nonatomic, strong) UISwitch *musicSpartSwitch;
@property (nonatomic, strong) UIView *playlistContainer;
@property (nonatomic, assign) CGFloat playlistOriginY;

// Tab 3: FX
@property (nonatomic, strong) NSMutableArray<UIButton *> *fxButtons;
@property (nonatomic, strong) UISwitch *killSwitch;
@property (nonatomic, strong) UILabel *fxVolLabel;
@property (nonatomic, strong) UISlider *fxVolSlider;

// Tab 4: VIP
@property (nonatomic, strong) NSMutableArray<UIButton *> *themeButtons;
@property (nonatomic, strong) UILabel *alphaLabel;
@property (nonatomic, strong) UISlider *alphaSlider;
@property (nonatomic, strong) UISwitch *miniBarSwitch;
@property (nonatomic, strong) UILabel *diagLabel;

@property (nonatomic, strong) NSTimer *uiTimer;
@end

@implementation MicBoostVIP

+ (instancetype)shared {
    static MicBoostVIP *instance = nil;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        instance = [[MicBoostVIP alloc] init];
    });
    return instance;
}

- (instancetype)init {
    self = [super init];
    if (self) {
        self.tabButtons = [NSMutableArray array];
        self.tabScrolls = [NSMutableArray array];
        self.voiceButtons = [NSMutableArray array];
        self.fxButtons = [NSMutableArray array];
        self.themeButtons = [NSMutableArray array];
        self.playlistURLs = @[];
        self.currentTrackName = @"Nicio melodie incarcata";
        self.themeIdx = 0;
        self.menuAlpha = 0.95f;
        self.compactBar = 1;
        self.activeTab = 0;
        self.monitorMusic = YES;
        [self loadSettings];
    }
    return self;
}

- (void)loadSettings {
    NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
    if ([ud objectForKey:@"VIP_Enabled"])      g_boostEnabled    = [ud boolForKey:@"VIP_Enabled"] ? 1 : 0;
    if ([ud objectForKey:@"VIP_Gain"])         g_micGain         = [ud floatForKey:@"VIP_Gain"];
    if ([ud objectForKey:@"VIP_Spart"])        g_spartMode       = [ud boolForKey:@"VIP_Spart"] ? 1 : 0;
    if ([ud objectForKey:@"VIP_SpartDrive"])   g_spartDrive      = [ud floatForKey:@"VIP_SpartDrive"];
    if ([ud objectForKey:@"VIP_Clean"])        g_cleanLoud       = [ud boolForKey:@"VIP_Clean"] ? 1 : 0;
    if ([ud objectForKey:@"VIP_Bass"])         g_bassBoost       = [ud floatForKey:@"VIP_Bass"];
    if ([ud objectForKey:@"VIP_Treb"])         g_trebleBoost     = [ud floatForKey:@"VIP_Treb"];
    if ([ud objectForKey:@"VIP_Gate"])         g_noiseGate       = [ud floatForKey:@"VIP_Gate"];
    if ([ud objectForKey:@"VIP_Voice"])        g_voiceMode       = (int)[ud integerForKey:@"VIP_Voice"];
    if ([ud objectForKey:@"VIP_Pitch"])        g_pitchRatio      = [ud floatForKey:@"VIP_Pitch"];
    if ([ud objectForKey:@"VIP_EchoMix"])      g_echoMix         = [ud floatForKey:@"VIP_EchoMix"];
    if ([ud objectForKey:@"VIP_EchoMs"])       g_echoDelayMs     = [ud floatForKey:@"VIP_EchoMs"];
    if ([ud objectForKey:@"VIP_FxVol"])        g_fxVolume        = [ud floatForKey:@"VIP_FxVol"];
    if ([ud objectForKey:@"VIP_MusicVol"])     g_musicVol        = [ud floatForKey:@"VIP_MusicVol"];
    if ([ud objectForKey:@"VIP_MusicOnly"])    g_musicOnly       = [ud boolForKey:@"VIP_MusicOnly"] ? 1 : 0;
    if ([ud objectForKey:@"VIP_MusicLoop"])    g_musicLoop       = [ud boolForKey:@"VIP_MusicLoop"] ? 1 : 0;
    if ([ud objectForKey:@"VIP_MusicSpart"])   g_musicSpart      = [ud boolForKey:@"VIP_MusicSpart"] ? 1 : 0;
    if ([ud objectForKey:@"VIP_MusicMonitor"]) self.monitorMusic = [ud boolForKey:@"VIP_MusicMonitor"];
    if ([ud objectForKey:@"VIP_Theme"])        self.themeIdx     = (int)[ud integerForKey:@"VIP_Theme"];
    if ([ud objectForKey:@"VIP_Alpha"])        self.menuAlpha    = [ud floatForKey:@"VIP_Alpha"];
    if ([ud objectForKey:@"VIP_MiniBar"])      self.compactBar   = [ud boolForKey:@"VIP_MiniBar"] ? 1 : 0;
}

- (void)saveSettings {
    NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
    [ud setBool:(g_boostEnabled != 0) forKey:@"VIP_Enabled"];
    [ud setFloat:g_micGain forKey:@"VIP_Gain"];
    [ud setBool:(g_spartMode != 0) forKey:@"VIP_Spart"];
    [ud setFloat:g_spartDrive forKey:@"VIP_SpartDrive"];
    [ud setBool:(g_cleanLoud != 0) forKey:@"VIP_Clean"];
    [ud setFloat:g_bassBoost forKey:@"VIP_Bass"];
    [ud setFloat:g_trebleBoost forKey:@"VIP_Treb"];
    [ud setFloat:g_noiseGate forKey:@"VIP_Gate"];
    [ud setInteger:g_voiceMode forKey:@"VIP_Voice"];
    [ud setFloat:g_pitchRatio forKey:@"VIP_Pitch"];
    [ud setFloat:g_echoMix forKey:@"VIP_EchoMix"];
    [ud setFloat:g_echoDelayMs forKey:@"VIP_EchoMs"];
    [ud setFloat:g_fxVolume forKey:@"VIP_FxVol"];
    [ud setFloat:g_musicVol forKey:@"VIP_MusicVol"];
    [ud setBool:(g_musicOnly != 0) forKey:@"VIP_MusicOnly"];
    [ud setBool:(g_musicLoop != 0) forKey:@"VIP_MusicLoop"];
    [ud setBool:(g_musicSpart != 0) forKey:@"VIP_MusicSpart"];
    [ud setBool:self.monitorMusic forKey:@"VIP_MusicMonitor"];
    [ud setInteger:self.themeIdx forKey:@"VIP_Theme"];
    [ud setFloat:self.menuAlpha forKey:@"VIP_Alpha"];
    [ud setBool:(self.compactBar != 0) forKey:@"VIP_MiniBar"];
}

- (NSURL *)musicDirURL {
    NSArray<NSURL *> *docs = [[NSFileManager defaultManager] URLsForDirectory:NSDocumentDirectory inDomains:NSUserDomainMask];
    NSURL *dir = [docs.firstObject URLByAppendingPathComponent:@"DanutxxMusic" isDirectory:YES];
    [[NSFileManager defaultManager] createDirectoryAtURL:dir withIntermediateDirectories:YES attributes:nil error:nil];
    return dir;
}

- (UIWindow *)activeWindow {
    for (UIScene *scene in [UIApplication sharedApplication].connectedScenes) {
        if ([scene isKindOfClass:[UIWindowScene class]]) {
            UIWindowScene *ws = (UIWindowScene *)scene;
            for (UIWindow *w in ws.windows) {
                if (w.isKeyWindow) return w;
            }
            if (ws.windows.firstObject) return ws.windows.firstObject;
        }
    }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    return [UIApplication sharedApplication].keyWindow;
#pragma clang diagnostic pop
}

- (UIViewController *)topViewController {
    UIWindow *win = [self activeWindow];
    UIViewController *vc = win.rootViewController;
    while (vc.presentedViewController) {
        vc = vc.presentedViewController;
    }
    return vc;
}

- (UILabel *)makeLabel:(CGRect)frame text:(NSString *)txt size:(CGFloat)sz bold:(BOOL)bold color:(UIColor *)col {
    UILabel *l = [[UILabel alloc] initWithFrame:frame];
    l.text = txt;
    l.textColor = col;
    l.font = bold ? [UIFont boldSystemFontOfSize:sz] : [UIFont systemFontOfSize:sz];
    return l;
}

- (UISwitch *)makeSwitchAtY:(CGFloat)y width:(CGFloat)panelW on:(BOOL)isOn action:(SEL)act {
    UISwitch *sw = [[UISwitch alloc] initWithFrame:CGRectMake(panelW - 56, y - 3, 0, 0)];
    sw.transform = CGAffineTransformMakeScale(0.72, 0.72);
    sw.on = isOn;
    [sw addTarget:self action:act forControlEvents:UIControlEventValueChanged];
    return sw;
}

- (UISlider *)makeSlider:(CGRect)frame min:(float)mn max:(float)mx val:(float)v action:(SEL)act {
    UISlider *sl = [[UISlider alloc] initWithFrame:frame];
    sl.minimumValue = mn;
    sl.maximumValue = mx;
    sl.value = v;
    sl.maximumTrackTintColor = [UIColor colorWithWhite:1.0 alpha:0.18];
    [sl addTarget:self action:act forControlEvents:UIControlEventValueChanged];
    return sl;
}

- (void)attachToWindow {
    patch_got_all();

    UIWindow *win = [self activeWindow];
    if (!win) return;

    if (!self.floatBar) {
        // 1. Bara plutitoare compacta cu LED mov + indicator voce
        self.floatBar = [UIButton buttonWithType:UIButtonTypeCustom];
        self.floatBar.frame = CGRectMake(16, 78, 86, 24);
        self.floatBar.layer.cornerRadius = 12;
        self.floatBar.backgroundColor = [UIColor colorWithRed:0.06 green:0.03 blue:0.11 alpha:0.93];
        self.floatBar.titleLabel.font = [UIFont boldSystemFontOfSize:10.5];
        self.floatBar.contentEdgeInsets = UIEdgeInsetsMake(0, 12, 0, 0);
        [self.floatBar setTitle:@"danutxx" forState:UIControlStateNormal];
        [self.floatBar setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
        [self.floatBar addTarget:self action:@selector(togglePanel) forControlEvents:UIControlEventTouchUpInside];

        self.liveDot = [[UIView alloc] initWithFrame:CGRectMake(8, 8.5, 7, 7)];
        self.liveDot.layer.cornerRadius = 3.5;
        self.liveDot.backgroundColor = [UIColor systemPurpleColor];
        self.liveDot.userInteractionEnabled = NO;
        [self.floatBar addSubview:self.liveDot];

        UIPanGestureRecognizer *pan = [[UIPanGestureRecognizer alloc] initWithTarget:self action:@selector(handlePan:)];
        [self.floatBar addGestureRecognizer:pan];

        // 2. Panou VIP compact
        CGFloat panelW = 272.0;
        CGFloat panelH = 254.0;
        self.panel = [[UIView alloc] initWithFrame:CGRectMake(0, 0, panelW, panelH)];
        self.panel.backgroundColor = [UIColor colorWithRed:0.05 green:0.03 blue:0.09 alpha:0.96];
        self.panel.layer.cornerRadius = 15;
        self.panel.clipsToBounds = NO;
        self.panel.hidden = YES;

        UIView *inner = [[UIView alloc] initWithFrame:self.panel.bounds];
        inner.backgroundColor = [UIColor clearColor];
        inner.layer.cornerRadius = 15;
        inner.clipsToBounds = YES;
        [self.panel addSubview:inner];

        // Header VIP
        UILabel *title = [self makeLabel:CGRectMake(12, 7, 130, 16) text:@"DANUTXX" size:13.5 bold:YES color:[UIColor whiteColor]];
        [inner addSubview:title];

        UILabel *vipBadge = [self makeLabel:CGRectMake(83, 8, 36, 14) text:@"VIP" size:9.5 bold:YES color:[UIColor blackColor]];
        vipBadge.textAlignment = NSTextAlignmentCenter;
        vipBadge.backgroundColor = [UIColor colorWithRed:0.86 green:0.45 blue:1.0 alpha:1.0];
        vipBadge.layer.cornerRadius = 4;
        vipBadge.clipsToBounds = YES;
        vipBadge.tag = 9001;
        [inner addSubview:vipBadge];

        self.creditLabel = [self makeLabel:CGRectMake(12, 23, 210, 13) text:@"made by danutxx • Audio & Music v7" size:9.5 bold:YES color:[UIColor colorWithRed:0.85 green:0.50 blue:1.0 alpha:1.0]];
        [inner addSubview:self.creditLabel];

        UIButton *closeBtn = [UIButton buttonWithType:UIButtonTypeSystem];
        closeBtn.frame = CGRectMake(panelW - 34, 6, 28, 28);
        [closeBtn setTitle:@"✕" forState:UIControlStateNormal];
        [closeBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
        closeBtn.titleLabel.font = [UIFont boldSystemFontOfSize:14];
        [closeBtn addTarget:self action:@selector(togglePanel) forControlEvents:UIControlEventTouchUpInside];
        [inner addSubview:closeBtn];

        // Linie LED neon
        self.ledLine = [CAGradientLayer layer];
        self.ledLine.frame = CGRectMake(0, 39, panelW, 1.5);
        self.ledLine.startPoint = CGPointMake(0, 0.5);
        self.ledLine.endPoint = CGPointMake(1, 0.5);
        [inner.layer addSublayer:self.ledLine];

        // Bara 5 Tab-uri (BOOST | VOCI | MUZICA | FX | VIP)
        NSArray *tabTitles = @[@"BOOST", @"VOCI", @"MUZICA", @"FX", @"VIP"];
        CGFloat tabY = 44.0, tabH = 24.0, tabPad = 8.0, tabGap = 4.0;
        CGFloat tabW = (panelW - tabPad * 2 - tabGap * 4) / 5.0;
        for (NSInteger i = 0; i < 5; i++) {
            UIButton *tb = [UIButton buttonWithType:UIButtonTypeCustom];
            tb.frame = CGRectMake(tabPad + i * (tabW + tabGap), tabY, tabW, tabH);
            tb.layer.cornerRadius = 6.5;
            tb.layer.borderWidth = 1.0;
            tb.tag = i;
            [tb setTitle:tabTitles[i] forState:UIControlStateNormal];
            [tb setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
            tb.titleLabel.font = [UIFont boldSystemFontOfSize:9.3];
            [tb addTarget:self action:@selector(tabTapped:) forControlEvents:UIControlEventTouchUpInside];
            [inner addSubview:tb];
            [self.tabButtons addObject:tb];
        }

        // 5 ScrollView-uri dedicate
        CGRect contentRect = CGRectMake(0, 72, panelW, panelH - 72);
        for (NSInteger i = 0; i < 5; i++) {
            UIScrollView *sv = [[UIScrollView alloc] initWithFrame:contentRect];
            sv.showsVerticalScrollIndicator = YES;
            sv.indicatorStyle = UIScrollViewIndicatorStyleWhite;
            sv.alwaysBounceVertical = YES;
            sv.delaysContentTouches = NO;
            sv.hidden = (i != 0);
            [inner addSubview:sv];
            [self.tabScrolls addObject:sv];
        }

        CGFloat pad = 12.0;
        CGFloat fullW = panelW - pad * 2;
        CGFloat vGapX = 7.0, vGapY = 6.0, vW = (fullW - vGapX) / 2.0, vH = 27.0;

        // ==================== TAB 0: BOOST ====================
        UIScrollView *sBoost = self.tabScrolls[0];
        CGFloat y = 6.0;

        [sBoost addSubview:[self makeLabel:CGRectMake(pad, y, 165, 22) text:@"Sistem Audio VIP" size:12.5 bold:YES color:[UIColor whiteColor]]];
        self.masterSwitch = [self makeSwitchAtY:y width:panelW on:(g_boostEnabled != 0) action:@selector(masterChanged:)];
        [sBoost addSubview:self.masterSwitch];
        y += 28.0;

        UIView *vuBg = [[UIView alloc] initWithFrame:CGRectMake(pad, y, fullW, 8)];
        vuBg.backgroundColor = [UIColor colorWithWhite:1.0 alpha:0.10];
        vuBg.layer.cornerRadius = 4;
        vuBg.clipsToBounds = YES;
        [sBoost addSubview:vuBg];

        self.vuFill = [[UIView alloc] initWithFrame:CGRectMake(0, 0, 2, 8)];
        self.vuFill.layer.cornerRadius = 4;
        self.vuFill.backgroundColor = [UIColor colorWithRed:0.80 green:0.30 blue:1.0 alpha:1.0];
        [vuBg addSubview:self.vuFill];
        y += 16.0;

        self.gainLabel = [self makeLabel:CGRectMake(pad, y, fullW, 16) text:@"" size:11.5 bold:YES color:[UIColor whiteColor]];
        [sBoost addSubview:self.gainLabel];
        y += 18.0;

        self.gainSlider = [self makeSlider:CGRectMake(pad, y, fullW, 22) min:1.0f max:150.0f val:g_micGain action:@selector(gainChanged:)];
        [sBoost addSubview:self.gainSlider];
        y += 26.0;

        NSArray *presets = @[@1, @15, @50, @150];
        CGFloat pGap = 6.0, pW = (fullW - pGap * 3) / 4.0;
        for (NSInteger i = 0; i < 4; i++) {
            UIButton *pb = [UIButton buttonWithType:UIButtonTypeSystem];
            pb.frame = CGRectMake(pad + i * (pW + pGap), y, pW, 24);
            pb.backgroundColor = [UIColor colorWithWhite:1.0 alpha:0.10];
            pb.layer.cornerRadius = 6;
            pb.layer.borderWidth = 1.0;
            pb.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.22].CGColor;
            pb.tag = [presets[i] integerValue];
            [pb setTitle:[NSString stringWithFormat:@"%@x", presets[i]] forState:UIControlStateNormal];
            [pb setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
            pb.titleLabel.font = [UIFont boldSystemFontOfSize:11];
            [pb addTarget:self action:@selector(presetTapped:) forControlEvents:UIControlEventTouchUpInside];
            [sBoost addSubview:pb];
        }
        y += 32.0;

        [sBoost addSubview:[self makeLabel:CGRectMake(pad, y, 185, 22) text:@"Mod Mic Spart (Earrape)" size:12 bold:YES color:[UIColor colorWithRed:1.0 green:0.40 blue:0.75 alpha:1.0]]];
        self.spartSwitch = [self makeSwitchAtY:y width:panelW on:(g_spartMode != 0) action:@selector(spartChanged:)];
        [sBoost addSubview:self.spartSwitch];
        y += 28.0;

        self.spartDriveLabel = [self makeLabel:CGRectMake(pad, y, fullW, 16) text:@"" size:11 bold:NO color:[UIColor lightGrayColor]];
        [sBoost addSubview:self.spartDriveLabel];
        y += 17.0;

        self.spartDriveSlider = [self makeSlider:CGRectMake(pad, y, fullW, 22) min:0.10f max:1.00f val:g_spartDrive action:@selector(spartDriveChanged:)];
        [sBoost addSubview:self.spartDriveSlider];
        y += 28.0;

        [sBoost addSubview:[self makeLabel:CGRectMake(pad, y, 185, 22) text:@"Tare & Clar (Fara distorsiuni)" size:11.5 bold:YES color:[UIColor whiteColor]]];
        self.cleanSwitch = [self makeSwitchAtY:y width:panelW on:(g_cleanLoud != 0) action:@selector(cleanChanged:)];
        [sBoost addSubview:self.cleanSwitch];
        y += 30.0;

        self.bassLabel = [self makeLabel:CGRectMake(pad, y, fullW, 16) text:@"" size:11 bold:YES color:[UIColor whiteColor]];
        [sBoost addSubview:self.bassLabel];
        y += 17.0;
        self.bassSlider = [self makeSlider:CGRectMake(pad, y, fullW, 22) min:0.0f max:2.5f val:g_bassBoost action:@selector(bassChanged:)];
        [sBoost addSubview:self.bassSlider];
        y += 26.0;

        self.trebLabel = [self makeLabel:CGRectMake(pad, y, fullW, 16) text:@"" size:11 bold:YES color:[UIColor whiteColor]];
        [sBoost addSubview:self.trebLabel];
        y += 17.0;
        self.trebSlider = [self makeSlider:CGRectMake(pad, y, fullW, 22) min:0.0f max:2.0f val:g_trebleBoost action:@selector(trebChanged:)];
        [sBoost addSubview:self.trebSlider];
        y += 26.0;

        self.gateLabel = [self makeLabel:CGRectMake(pad, y, fullW, 16) text:@"" size:11 bold:YES color:[UIColor whiteColor]];
        [sBoost addSubview:self.gateLabel];
        y += 17.0;
        self.gateSlider = [self makeSlider:CGRectMake(pad, y, fullW, 22) min:0.0f max:0.12f val:g_noiseGate action:@selector(gateChanged:)];
        [sBoost addSubview:self.gateSlider];
        y += 34.0;

        sBoost.contentSize = CGSizeMake(panelW, y);

        // ==================== TAB 1: VOCI (12 VOCI) ====================
        UIScrollView *sVoice = self.tabScrolls[1];
        y = 6.0;

        NSArray *vNames = @[@"Normal", @"Femeie", @"Fata", @"Barbat", @"Demon", @"Copil",
                            @"Politie", @"Megafon", @"Robot", @"Alien", @"Pestera", @"Telefon"];
        for (NSInteger i = 0; i < 12; i++) {
            NSInteger row = i / 2, col = i % 2;
            UIButton *vb = [UIButton buttonWithType:UIButtonTypeCustom];
            vb.frame = CGRectMake(pad + col * (vW + vGapX), y + row * (vH + vGapY), vW, vH);
            vb.layer.cornerRadius = 7;
            vb.layer.borderWidth = 1.0;
            vb.tag = i;
            [vb setTitle:vNames[i] forState:UIControlStateNormal];
            [vb setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
            vb.titleLabel.font = [UIFont boldSystemFontOfSize:11];
            [vb addTarget:self action:@selector(voiceTapped:) forControlEvents:UIControlEventTouchUpInside];
            [sVoice addSubview:vb];
            [self.voiceButtons addObject:vb];
        }
        y += 6 * (vH + vGapY) + 8.0;

        self.pitchLabel = [self makeLabel:CGRectMake(pad, y, fullW, 16) text:@"" size:11 bold:YES color:[UIColor whiteColor]];
        [sVoice addSubview:self.pitchLabel];
        y += 17.0;
        self.pitchSlider = [self makeSlider:CGRectMake(pad, y, fullW, 22) min:0.55f max:1.75f val:g_pitchRatio action:@selector(pitchChanged:)];
        [sVoice addSubview:self.pitchSlider];
        y += 26.0;

        self.echoMixLabel = [self makeLabel:CGRectMake(pad, y, fullW, 16) text:@"" size:11 bold:YES color:[UIColor whiteColor]];
        [sVoice addSubview:self.echoMixLabel];
        y += 17.0;
        self.echoMixSlider = [self makeSlider:CGRectMake(pad, y, fullW, 22) min:0.0f max:0.85f val:g_echoMix action:@selector(echoMixChanged:)];
        [sVoice addSubview:self.echoMixSlider];
        y += 26.0;

        self.echoDelayLabel = [self makeLabel:CGRectMake(pad, y, fullW, 16) text:@"" size:11 bold:YES color:[UIColor whiteColor]];
        [sVoice addSubview:self.echoDelayLabel];
        y += 17.0;
        self.echoDelaySlider = [self makeSlider:CGRectMake(pad, y, fullW, 22) min:80.0f max:350.0f val:g_echoDelayMs action:@selector(echoDelayChanged:)];
        [sVoice addSubview:self.echoDelaySlider];
        y += 32.0;

        sVoice.contentSize = CGSizeMake(panelW, y);

        // ==================== TAB 2: MUZICA (MP3/M4A/WAV) ====================
        UIScrollView *sMusic = self.tabScrolls[2];
        y = 6.0;

        self.addMusicBtn = [UIButton buttonWithType:UIButtonTypeCustom];
        self.addMusicBtn.frame = CGRectMake(pad, y, fullW, 30);
        self.addMusicBtn.layer.cornerRadius = 8;
        self.addMusicBtn.layer.borderWidth = 1.2;
        [self.addMusicBtn setTitle:@"+ Adauga Melodie (MP3 / M4A / WAV)" forState:UIControlStateNormal];
        [self.addMusicBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
        self.addMusicBtn.titleLabel.font = [UIFont boldSystemFontOfSize:11];
        [self.addMusicBtn addTarget:self action:@selector(addMusicTapped) forControlEvents:UIControlEventTouchUpInside];
        [sMusic addSubview:self.addMusicBtn];
        y += 36.0;

        self.trackNameLabel = [self makeLabel:CGRectMake(pad, y, fullW, 18) text:self.currentTrackName size:11 bold:YES color:[UIColor whiteColor]];
        self.trackNameLabel.lineBreakMode = NSLineBreakByTruncatingMiddle;
        [sMusic addSubview:self.trackNameLabel];
        y += 22.0;

        // Play / Pause + Stop
        CGFloat ctrlW = (fullW - 8.0) / 2.0;
        self.playPauseBtn = [UIButton buttonWithType:UIButtonTypeCustom];
        self.playPauseBtn.frame = CGRectMake(pad, y, ctrlW, 28);
        self.playPauseBtn.layer.cornerRadius = 7;
        self.playPauseBtn.layer.borderWidth = 1.0;
        [self.playPauseBtn setTitle:@"▶ PLAY" forState:UIControlStateNormal];
        [self.playPauseBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
        self.playPauseBtn.titleLabel.font = [UIFont boldSystemFontOfSize:11.5];
        [self.playPauseBtn addTarget:self action:@selector(playPauseTapped) forControlEvents:UIControlEventTouchUpInside];
        [sMusic addSubview:self.playPauseBtn];

        self.stopMusicBtn = [UIButton buttonWithType:UIButtonTypeCustom];
        self.stopMusicBtn.frame = CGRectMake(pad + ctrlW + 8.0, y, ctrlW, 28);
        self.stopMusicBtn.backgroundColor = [UIColor colorWithWhite:1.0 alpha:0.10];
        self.stopMusicBtn.layer.cornerRadius = 7;
        self.stopMusicBtn.layer.borderWidth = 1.0;
        self.stopMusicBtn.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.25].CGColor;
        [self.stopMusicBtn setTitle:@"■ STOP" forState:UIControlStateNormal];
        [self.stopMusicBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
        self.stopMusicBtn.titleLabel.font = [UIFont boldSystemFontOfSize:11.5];
        [self.stopMusicBtn addTarget:self action:@selector(stopMusicTapped) forControlEvents:UIControlEventTouchUpInside];
        [sMusic addSubview:self.stopMusicBtn];
        y += 34.0;

        // Timp & Seek Slider
        self.timeLabel = [self makeLabel:CGRectMake(pad, y, fullW, 15) text:@"00:00 / 00:00" size:10.5 bold:NO color:[UIColor lightGrayColor]];
        self.timeLabel.font = [UIFont monospacedSystemFontOfSize:10.5 weight:UIFontWeightMedium];
        [sMusic addSubview:self.timeLabel];
        y += 16.0;

        self.seekSlider = [self makeSlider:CGRectMake(pad, y, fullW, 22) min:0.0f max:1.0f val:0.0f action:@selector(seekChanged:)];
        [self.seekSlider addTarget:self action:@selector(seekTouchDown) forControlEvents:UIControlEventTouchDown];
        [self.seekSlider addTarget:self action:@selector(seekTouchUp) forControlEvents:UIControlEventTouchUpInside | UIControlEventTouchUpOutside | UIControlEventTouchCancel];
        [sMusic addSubview:self.seekSlider];
        y += 26.0;

        // Volum Muzica
        self.musicVolLabel = [self makeLabel:CGRectMake(pad, y, fullW, 16) text:@"" size:11 bold:YES color:[UIColor whiteColor]];
        [sMusic addSubview:self.musicVolLabel];
        y += 17.0;
        self.musicVolSlider = [self makeSlider:CGRectMake(pad, y, fullW, 22) min:0.10f max:3.00f val:g_musicVol action:@selector(musicVolChanged:)];
        [sMusic addSubview:self.musicVolSlider];
        y += 28.0;

        // Switch-uri Muzica
        [sMusic addSubview:[self makeLabel:CGRectMake(pad, y, 190, 22) text:@"Doar Muzica (Taie Vocea)" size:11.5 bold:YES color:[UIColor whiteColor]]];
        self.musicOnlySwitch = [self makeSwitchAtY:y width:panelW on:(g_musicOnly != 0) action:@selector(musicOnlyChanged:)];
        [sMusic addSubview:self.musicOnlySwitch];
        y += 28.0;

        [sMusic addSubview:[self makeLabel:CGRectMake(pad, y, 190, 22) text:@"Aud si eu (Monitor)" size:11.5 bold:YES color:[UIColor whiteColor]]];
        self.musicMonitorSwitch = [self makeSwitchAtY:y width:panelW on:self.monitorMusic action:@selector(musicMonitorChanged:)];
        [sMusic addSubview:self.musicMonitorSwitch];
        y += 28.0;

        [sMusic addSubview:[self makeLabel:CGRectMake(pad, y, 190, 22) text:@"Repeat (Loop piesa)" size:11.5 bold:YES color:[UIColor whiteColor]]];
        self.musicLoopSwitch = [self makeSwitchAtY:y width:panelW on:(g_musicLoop != 0) action:@selector(musicLoopChanged:)];
        [sMusic addSubview:self.musicLoopSwitch];
        y += 28.0;

        [sMusic addSubview:[self makeLabel:CGRectMake(pad, y, 190, 22) text:@"Muzica Sparta (Earrape)" size:11.5 bold:YES color:[UIColor colorWithRed:1.0 green:0.40 blue:0.75 alpha:1.0]]];
        self.musicSpartSwitch = [self makeSwitchAtY:y width:panelW on:(g_musicSpart != 0) action:@selector(musicSpartChanged:)];
        [sMusic addSubview:self.musicSpartSwitch];
        y += 32.0;

        // Playlist salvat
        [sMusic addSubview:[self makeLabel:CGRectMake(pad, y, fullW, 16) text:@"Playlist salvat (tap sa pornesti):" size:11 bold:YES color:[UIColor lightGrayColor]]];
        y += 20.0;

        self.playlistOriginY = y;
        self.playlistContainer = [[UIView alloc] initWithFrame:CGRectMake(0, y, panelW, 40)];
        [sMusic addSubview:self.playlistContainer];

        // ==================== TAB 3: FX / SOUNDBOARD ====================
        UIScrollView *sFx = self.tabScrolls[3];
        y = 6.0;

        [sFx addSubview:[self makeLabel:CGRectMake(pad, y, fullW, 15) text:@"Sunete live direct pe microfon:" size:11 bold:YES color:[UIColor lightGrayColor]]];
        y += 20.0;

        NSArray *fxNames = @[@"Sirena Politie", @"Airhorn Claxon", @"BEEP Cenzura",
                             @"Mic Rupt Static", @"Vant 300km/h", @"Alarma Radar"];
        for (NSInteger i = 0; i < 6; i++) {
            NSInteger row = i / 2, col = i % 2;
            UIButton *fb = [UIButton buttonWithType:UIButtonTypeCustom];
            fb.frame = CGRectMake(pad + col * (vW + vGapX), y + row * 36.0, vW, 30.0);
            fb.layer.cornerRadius = 8;
            fb.layer.borderWidth = 1.0;
            fb.tag = i + 1;
            [fb setTitle:fxNames[i] forState:UIControlStateNormal];
            [fb setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
            fb.titleLabel.font = [UIFont boldSystemFontOfSize:10.5];
            [fb addTarget:self action:@selector(fxTapped:) forControlEvents:UIControlEventTouchUpInside];
            [sFx addSubview:fb];
            [self.fxButtons addObject:fb];
        }
        y += 3 * 36.0 + 6.0;

        UIButton *stopFxBtn = [UIButton buttonWithType:UIButtonTypeSystem];
        stopFxBtn.frame = CGRectMake(pad, y, fullW, 28);
        stopFxBtn.backgroundColor = [UIColor colorWithRed:0.85 green:0.12 blue:0.25 alpha:0.35];
        stopFxBtn.layer.cornerRadius = 7;
        stopFxBtn.layer.borderWidth = 1.0;
        stopFxBtn.layer.borderColor = [UIColor systemRedColor].CGColor;
        [stopFxBtn setTitle:@"OPRESTE TOATE SUNETELE FX" forState:UIControlStateNormal];
        [stopFxBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
        stopFxBtn.titleLabel.font = [UIFont boldSystemFontOfSize:10.5];
        [stopFxBtn addTarget:self action:@selector(stopFxTapped) forControlEvents:UIControlEventTouchUpInside];
        [sFx addSubview:stopFxBtn];
        y += 36.0;

        self.fxVolLabel = [self makeLabel:CGRectMake(pad, y, fullW, 16) text:@"" size:11 bold:YES color:[UIColor whiteColor]];
        [sFx addSubview:self.fxVolLabel];
        y += 17.0;
        self.fxVolSlider = [self makeSlider:CGRectMake(pad, y, fullW, 22) min:0.10f max:1.00f val:g_fxVolume action:@selector(fxVolChanged:)];
        [sFx addSubview:self.fxVolSlider];
        y += 28.0;

        [sFx addSubview:[self makeLabel:CGRectMake(pad, y, 185, 22) text:@"MUTE TOTAL (Kill Mic)" size:12 bold:YES color:[UIColor systemRedColor]]];
        self.killSwitch = [self makeSwitchAtY:y width:panelW on:(g_killMic != 0) action:@selector(killChanged:)];
        self.killSwitch.onTintColor = [UIColor systemRedColor];
        [sFx addSubview:self.killSwitch];
        y += 34.0;

        sFx.contentSize = CGSizeMake(panelW, y);

        // ==================== TAB 4: VIP / SETARI ====================
        UIScrollView *sVip = self.tabScrolls[4];
        y = 6.0;

        [sVip addSubview:[self makeLabel:CGRectMake(pad, y, fullW, 16) text:@"Culoare LED Neon:" size:11.5 bold:YES color:[UIColor whiteColor]]];
        y += 20.0;

        NSArray *tNames = @[@"Mov VIP", @"RGB Neon", @"Rosu", @"Cyan", @"Verde", @"Auriu"];
        CGFloat tGap = 6.0, tW = (fullW - tGap * 2) / 3.0, tH = 26.0;
        for (NSInteger i = 0; i < 6; i++) {
            NSInteger row = i / 3, col = i % 3;
            UIButton *tb = [UIButton buttonWithType:UIButtonTypeCustom];
            tb.frame = CGRectMake(pad + col * (tW + tGap), y + row * (tH + 6.0), tW, tH);
            tb.layer.cornerRadius = 7;
            tb.layer.borderWidth = 1.0;
            tb.tag = i;
            [tb setTitle:tNames[i] forState:UIControlStateNormal];
            [tb setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
            tb.titleLabel.font = [UIFont boldSystemFontOfSize:10.5];
            [tb addTarget:self action:@selector(themeTapped:) forControlEvents:UIControlEventTouchUpInside];
            [sVip addSubview:tb];
            [self.themeButtons addObject:tb];
        }
        y += 2 * 32.0 + 8.0;

        self.alphaLabel = [self makeLabel:CGRectMake(pad, y, fullW, 16) text:@"" size:11 bold:YES color:[UIColor whiteColor]];
        [sVip addSubview:self.alphaLabel];
        y += 17.0;
        self.alphaSlider = [self makeSlider:CGRectMake(pad, y, fullW, 22) min:0.50f max:1.00f val:self.menuAlpha action:@selector(alphaChanged:)];
        [sVip addSubview:self.alphaSlider];
        y += 28.0;

        [sVip addSubview:[self makeLabel:CGRectMake(pad, y, 185, 22) text:@"Bara Plutitoare Mini" size:11.5 bold:YES color:[UIColor whiteColor]]];
        self.miniBarSwitch = [self makeSwitchAtY:y width:panelW on:(self.compactBar != 0) action:@selector(miniBarChanged:)];
        [sVip addSubview:self.miniBarSwitch];
        y += 32.0;

        UIButton *resetBtn = [UIButton buttonWithType:UIButtonTypeSystem];
        resetBtn.frame = CGRectMake(pad, y, fullW, 28);
        resetBtn.backgroundColor = [UIColor colorWithWhite:1.0 alpha:0.10];
        resetBtn.layer.cornerRadius = 7;
        resetBtn.layer.borderWidth = 1.0;
        resetBtn.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.25].CGColor;
        [resetBtn setTitle:@"Reseteaza Toate Setarile" forState:UIControlStateNormal];
        [resetBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
        resetBtn.titleLabel.font = [UIFont boldSystemFontOfSize:11];
        [resetBtn addTarget:self action:@selector(resetAllTapped) forControlEvents:UIControlEventTouchUpInside];
        [sVip addSubview:resetBtn];
        y += 36.0;

        self.diagLabel = [self makeLabel:CGRectMake(pad, y, fullW, 34) text:@"Astept semnal microfon..." size:10 bold:NO color:[UIColor lightGrayColor]];
        self.diagLabel.font = [UIFont monospacedSystemFontOfSize:9.8 weight:UIFontWeightMedium];
        self.diagLabel.numberOfLines = 2;
        [sVip addSubview:self.diagLabel];
        y += 40.0;

        UILabel *vipFooter = [self makeLabel:CGRectMake(pad, y, fullW, 18) text:@"★ VIP EDITION • made by danutxx ★" size:10.5 bold:YES color:[UIColor whiteColor]];
        vipFooter.textAlignment = NSTextAlignmentCenter;
        vipFooter.tag = 9002;
        [sVip addSubview:vipFooter];
        y += 26.0;

        sVip.contentSize = CGSizeMake(panelW, y);

        [self reloadPlaylistUI];

        self.uiTimer = [NSTimer scheduledTimerWithTimeInterval:0.10
                                                        target:self
                                                      selector:@selector(tickUI)
                                                      userInfo:nil
                                                       repeats:YES];

        [self applyThemeVisuals];
        [self refreshAllUI];
    }

    if (self.floatBar.superview != win) {
        [win addSubview:self.floatBar];
        [win addSubview:self.panel];
    }
    [win bringSubviewToFront:self.floatBar];
    [win bringSubviewToFront:self.panel];
}

// ============================================================
//  MUSIC DECODER (ExtAudioFile -> Mono 16-bit 44.1kHz PCM)
// ============================================================

- (void)reloadPlaylistUI {
    NSURL *dir = [self musicDirURL];
    NSArray<NSURL *> *files = [[NSFileManager defaultManager] contentsOfDirectoryAtURL:dir
                                                            includingPropertiesForKeys:nil
                                                                               options:NSDirectoryEnumerationSkipsHiddenFiles
                                                                                 error:nil];
    if (!files) files = @[];
    self.playlistURLs = [files sortedArrayUsingComparator:^NSComparisonResult(NSURL *a, NSURL *b) {
        return [a.lastPathComponent localizedCaseInsensitiveCompare:b.lastPathComponent];
    }];

    for (UIView *v in self.playlistContainer.subviews) [v removeFromSuperview];

    UIColor *acc = accent_for_theme(self.themeIdx);
    CGFloat panelW = self.panel.bounds.size.width;
    CGFloat pad = 12.0;
    CGFloat fullW = panelW - pad * 2;
    CGFloat y = 0.0;

    if (self.playlistURLs.count == 0) {
        UILabel *empty = [self makeLabel:CGRectMake(pad, 0, fullW, 24)
                                    text:@"Nicio piesa salvata. Apasa + Adauga Melodie."
                                    size:10.5 bold:NO color:[UIColor grayColor]];
        [self.playlistContainer addSubview:empty];
        y = 30.0;
    } else {
        for (NSUInteger i = 0; i < self.playlistURLs.count; i++) {
            NSURL *u = self.playlistURLs[i];
            BOOL isCurr = (self.currentTrackURL && [self.currentTrackURL.lastPathComponent isEqualToString:u.lastPathComponent]);

            UIButton *rowBtn = [UIButton buttonWithType:UIButtonTypeCustom];
            rowBtn.frame = CGRectMake(pad, y, fullW - 30.0, 28);
            rowBtn.layer.cornerRadius = 6;
            rowBtn.layer.borderWidth = 1.0;
            rowBtn.backgroundColor = isCurr ? [acc colorWithAlphaComponent:0.45] : [UIColor colorWithWhite:1.0 alpha:0.07];
            rowBtn.layer.borderColor = isCurr ? acc.CGColor : [UIColor colorWithWhite:1.0 alpha:0.16].CGColor;
            rowBtn.contentHorizontalAlignment = UIControlContentHorizontalAlignmentLeft;
            rowBtn.contentEdgeInsets = UIEdgeInsetsMake(0, 8, 0, 6);
            rowBtn.tag = (NSInteger)i;
            NSString *cleanName = [u.lastPathComponent stringByDeletingPathExtension];
            [rowBtn setTitle:[NSString stringWithFormat:@"♪ %@", cleanName] forState:UIControlStateNormal];
            [rowBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
            rowBtn.titleLabel.font = [UIFont boldSystemFontOfSize:10.5];
            rowBtn.titleLabel.lineBreakMode = NSLineBreakByTruncatingTail;
            [rowBtn addTarget:self action:@selector(playlistItemTapped:) forControlEvents:UIControlEventTouchUpInside];
            [self.playlistContainer addSubview:rowBtn];

            UIButton *delBtn = [UIButton buttonWithType:UIButtonTypeSystem];
            delBtn.frame = CGRectMake(pad + fullW - 26.0, y, 26, 28);
            delBtn.backgroundColor = [UIColor colorWithRed:0.85 green:0.12 blue:0.25 alpha:0.30];
            delBtn.layer.cornerRadius = 6;
            delBtn.tag = (NSInteger)(1000 + i);
            [delBtn setTitle:@"✕" forState:UIControlStateNormal];
            [delBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
            delBtn.titleLabel.font = [UIFont boldSystemFontOfSize:11];
            [delBtn addTarget:self action:@selector(playlistDeleteTapped:) forControlEvents:UIControlEventTouchUpInside];
            [self.playlistContainer addSubview:delBtn];

            y += 33.0;
        }
    }

    CGRect cf = self.playlistContainer.frame;
    cf.size.height = y + 10.0;
    self.playlistContainer.frame = cf;

    UIScrollView *sMusic = self.tabScrolls[2];
    sMusic.contentSize = CGSizeMake(panelW, self.playlistOriginY + cf.size.height + 14.0);
}

- (void)loadTrackFromURL:(NSURL *)url autoPlay:(BOOL)autoPlay {
    if (!url) return;
    self.currentTrackURL = url;
    self.currentTrackName = [url.lastPathComponent stringByDeletingPathExtension];
    self.trackNameLabel.text = [NSString stringWithFormat:@"Se incarca: %@...", self.currentTrackName];

    // Opreste monitorul curent
    if (self.monitorPlayer) {
        [self.monitorPlayer stop];
        self.monitorPlayer = nil;
    }

    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        ExtAudioFileRef extFile = NULL;
        OSStatus err = ExtAudioFileOpenURL((__bridge CFURLRef)url, &extFile);
        if (err != noErr || !extFile) {
            dispatch_async(dispatch_get_main_queue(), ^{
                self.trackNameLabel.text = @"Eroare! Foloseste MP3 / M4A / WAV.";
            });
            return;
        }

        AudioStreamBasicDescription clientFmt;
        memset(&clientFmt, 0, sizeof(clientFmt));
        clientFmt.mSampleRate       = 44100.0;
        clientFmt.mFormatID         = kAudioFormatLinearPCM;
        clientFmt.mFormatFlags      = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked;
        clientFmt.mFramesPerPacket  = 1;
        clientFmt.mChannelsPerFrame = 1;
        clientFmt.mBitsPerChannel   = 16;
        clientFmt.mBytesPerPacket   = 2;
        clientFmt.mBytesPerFrame    = 2;

        err = ExtAudioFileSetProperty(extFile, kExtAudioFileProperty_ClientDataFormat, sizeof(clientFmt), &clientFmt);
        if (err != noErr) {
            ExtAudioFileDispose(extFile);
            dispatch_async(dispatch_get_main_queue(), ^{
                self.trackNameLabel.text = @"Format audio nesuportat!";
            });
            return;
        }

        const size_t maxFrames = 44100 * 60 * 10; // maxim 10 minute
        size_t cap = 44100 * 30;
        int16_t *pcm = (int16_t *)malloc(cap * sizeof(int16_t));
        size_t totalFrames = 0;
        int16_t chunk[8192];

        while (pcm && totalFrames < maxFrames) {
            AudioBufferList abl;
            abl.mNumberBuffers = 1;
            abl.mBuffers[0].mNumberChannels = 1;
            abl.mBuffers[0].mDataByteSize = sizeof(chunk);
            abl.mBuffers[0].mData = chunk;
            UInt32 numFrames = 8192;
            err = ExtAudioFileRead(extFile, &numFrames, &abl);
            if (err != noErr || numFrames == 0) break;

            if (totalFrames + numFrames > cap) {
                size_t newCap = cap * 2;
                if (newCap > maxFrames) newCap = maxFrames;
                int16_t *tmp = (int16_t *)realloc(pcm, newCap * sizeof(int16_t));
                if (!tmp) break;
                pcm = tmp;
                cap = newCap;
            }
            size_t toCopy = numFrames;
            if (totalFrames + toCopy > maxFrames) toCopy = maxFrames - totalFrames;
            memcpy(pcm + totalFrames, chunk, toCopy * sizeof(int16_t));
            totalFrames += toCopy;
        }
        ExtAudioFileDispose(extFile);

        if (!pcm || totalFrames == 0) {
            if (pcm) free(pcm);
            dispatch_async(dispatch_get_main_queue(), ^{
                self.trackNameLabel.text = @"Fisier gol sau corupt!";
            });
            return;
        }

        // Schimba bufferul in siguranta fara sa loveasca thread-ul audio
        g_musicPlaying = 0;
        g_musicReady = 0;
        int tries = 0;
        while (g_musicReaders > 0 && tries < 100) {
            usleep(1000);
            tries++;
        }
        if (g_musicBuf) {
            free(g_musicBuf);
            g_musicBuf = NULL;
        }
        g_musicBuf    = pcm;
        g_musicFrames = totalFrames;
        g_musicSR     = 44100.0f;
        g_musicPos    = 0.0;
        g_musicReady  = 1;

        dispatch_async(dispatch_get_main_queue(), ^{
            self.monitorPlayer = [[AVAudioPlayer alloc] initWithContentsOfURL:url error:nil];
            self.monitorPlayer.numberOfLoops = g_musicLoop ? -1 : 0;
            self.monitorPlayer.volume = fminf(1.0f, g_musicVol);
            [self.monitorPlayer prepareToPlay];

            if (autoPlay) {
                g_musicPlaying = 1;
                if (self.monitorMusic && self.monitorPlayer) {
                    self.monitorPlayer.currentTime = 0.0;
                    [self.monitorPlayer play];
                }
            }
            self.trackNameLabel.text = [NSString stringWithFormat:@"♪ %@", self.currentTrackName];
            [self reloadPlaylistUI];
            [self refreshAllUI];
        });
    });
}

- (void)syncMonitorPlayer {
    if (!self.monitorPlayer) return;
    self.monitorPlayer.numberOfLoops = g_musicLoop ? -1 : 0;
    self.monitorPlayer.volume = fminf(1.0f, g_musicVol);
    if (g_musicPlaying && self.monitorMusic) {
        double targetSec = g_musicPos / (double)g_musicSR;
        if (fabs(self.monitorPlayer.currentTime - targetSec) > 0.35) {
            self.monitorPlayer.currentTime = targetSec;
        }
        if (!self.monitorPlayer.isPlaying) {
            [self.monitorPlayer play];
        }
    } else {
        if (self.monitorPlayer.isPlaying) {
            [self.monitorPlayer pause];
        }
    }
}

// --- UIDocumentPickerDelegate ---
- (void)documentPicker:(UIDocumentPickerViewController *)controller didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
    self.panel.hidden = NO;
    NSURL *dir = [self musicDirURL];
    NSURL *lastSaved = nil;

    for (NSURL *picked in urls) {
        BOOL scoped = [picked startAccessingSecurityScopedResource];
        NSString *name = picked.lastPathComponent ?: @"melodie.mp3";
        NSURL *dest = [dir URLByAppendingPathComponent:name];
        [[NSFileManager defaultManager] removeItemAtURL:dest error:nil];
        NSError *copyErr = nil;
        if ([[NSFileManager defaultManager] copyItemAtURL:picked toURL:dest error:&copyErr]) {
            lastSaved = dest;
        }
        if (scoped) [picked stopAccessingSecurityScopedResource];
    }

    [self reloadPlaylistUI];
    if (lastSaved) {
        [self loadTrackFromURL:lastSaved autoPlay:YES];
    }
}

- (void)documentPickerWasCancelled:(UIDocumentPickerViewController *)controller {
    self.panel.hidden = NO;
}

// ============================================================
//  THEME & LIVE UI UPDATES
// ============================================================

- (void)applyThemeVisuals {
    UIColor *acc = accent_for_theme(self.themeIdx);
    apply_led_theme(self.floatBar.layer, self.themeIdx, 7.5);
    apply_led_theme(self.panel.layer, self.themeIdx, 12.0);

    self.creditLabel.textColor = acc;
    self.ledLine.colors = @[
        (__bridge id)[acc colorWithAlphaComponent:0.15].CGColor,
        (__bridge id)acc.CGColor,
        (__bridge id)[acc colorWithAlphaComponent:0.15].CGColor
    ];

    UIView *badge = [self.panel viewWithTag:9001];
    if (badge) badge.backgroundColor = acc;
    UILabel *footer = (UILabel *)[self.panel viewWithTag:9002];
    if (footer) footer.textColor = acc;

    self.addMusicBtn.backgroundColor = [acc colorWithAlphaComponent:0.35];
    self.addMusicBtn.layer.borderColor = acc.CGColor;

    NSArray *switches = @[self.masterSwitch, self.spartSwitch, self.cleanSwitch, self.miniBarSwitch,
                          self.musicOnlySwitch, self.musicMonitorSwitch, self.musicLoopSwitch, self.musicSpartSwitch];
    for (UISwitch *sw in switches) sw.onTintColor = acc;

    NSArray *sliders = @[self.gainSlider, self.spartDriveSlider, self.bassSlider, self.trebSlider,
                         self.gateSlider, self.pitchSlider, self.echoMixSlider, self.echoDelaySlider,
                         self.seekSlider, self.musicVolSlider, self.fxVolSlider, self.alphaSlider];
    for (UISlider *sl in sliders) {
        sl.minimumTrackTintColor = acc;
        sl.thumbTintColor = [UIColor whiteColor];
    }

    self.panel.alpha = self.menuAlpha;
    [self reloadPlaylistUI];
    [self refreshAllUI];
}

- (void)refreshAllUI {
    UIColor *acc = accent_for_theme(self.themeIdx);

    CGFloat barW = self.compactBar ? 74.0 : 94.0;
    CGFloat barH = self.compactBar ? 22.0 : 28.0;
    CGRect bf = self.floatBar.frame;
    bf.size = CGSizeMake(barW, barH);
    self.floatBar.frame = bf;
    self.floatBar.layer.cornerRadius = barH / 2.0;
    self.liveDot.frame = CGRectMake(7, (barH - 6.5) / 2.0, 6.5, 6.5);
    self.liveDot.layer.cornerRadius = 3.25;

    NSString *barTitle = g_killMic ? @"MUTE" : (g_musicPlaying ? @"♪ PLAY" : (g_boostEnabled ? (self.compactBar ? @"danutxx" : @"danutxx VIP") : @"OFF"));
    [self.floatBar setTitle:barTitle forState:UIControlStateNormal];

    for (UIButton *tb in self.tabButtons) {
        BOOL sel = (tb.tag == self.activeTab);
        tb.backgroundColor = sel ? [acc colorWithAlphaComponent:0.78] : [UIColor colorWithWhite:1.0 alpha:0.07];
        tb.layer.borderColor = sel ? acc.CGColor : [UIColor colorWithWhite:1.0 alpha:0.15].CGColor;
        self.tabScrolls[tb.tag].hidden = !sel;
    }

    NSString *gTag = g_spartMode ? @"SPART" : (g_micGain <= 1.2f ? @"Normal" : (g_micGain < 25.0f ? @"Tare" : @"Extrem"));
    self.gainLabel.text = [NSString stringWithFormat:@"Putere Mic: %.0fx (%@)", g_micGain, gTag];
    self.spartDriveLabel.text = [NSString stringWithFormat:@"Agresivitate Mic Spart: %.0f%%", g_spartDrive * 100.0f];
    self.bassLabel.text = [NSString stringWithFormat:@"Bass Boost: %.0f%%", (g_bassBoost / 2.5f) * 100.0f];
    self.trebLabel.text = [NSString stringWithFormat:@"Claritate (Treble): %.0f%%", (g_trebleBoost / 2.0f) * 100.0f];
    self.gateLabel.text = [NSString stringWithFormat:@"Noise Gate (Taie fundal): %.0f%%", (g_noiseGate / 0.12f) * 100.0f];

    for (UIButton *vb in self.voiceButtons) {
        BOOL sel = (vb.tag == g_voiceMode);
        vb.backgroundColor = sel ? [acc colorWithAlphaComponent:0.82] : [UIColor colorWithWhite:1.0 alpha:0.07];
        vb.layer.borderColor = sel ? [UIColor whiteColor].CGColor : [acc colorWithAlphaComponent:0.35].CGColor;
    }
    self.pitchLabel.text = [NSString stringWithFormat:@"Ton Voce (reglaj fin): %.2fx", g_pitchRatio];
    self.echoMixLabel.text = [NSString stringWithFormat:@"Ecou / Reverb Mix: %.0f%%", (g_echoMix / 0.85f) * 100.0f];
    self.echoDelayLabel.text = [NSString stringWithFormat:@"Timp Ecou: %.0f ms", g_echoDelayMs];

    // Tab MUZICA
    [self.playPauseBtn setTitle:(g_musicPlaying ? @"⏸ PAUZA" : @"▶ PLAY") forState:UIControlStateNormal];
    self.playPauseBtn.backgroundColor = g_musicPlaying ? [acc colorWithAlphaComponent:0.82] : [UIColor colorWithWhite:1.0 alpha:0.10];
    self.playPauseBtn.layer.borderColor = g_musicPlaying ? [UIColor whiteColor].CGColor : acc.CGColor;
    self.musicVolLabel.text = [NSString stringWithFormat:@"Volum Muzica: %.0f%%", g_musicVol * 100.0f];

    // Tab FX
    for (UIButton *fb in self.fxButtons) {
        BOOL sel = (fb.tag == g_fxMode);
        fb.backgroundColor = sel ? [UIColor colorWithRed:0.95 green:0.18 blue:0.48 alpha:0.88] : [UIColor colorWithWhite:1.0 alpha:0.07];
        fb.layer.borderColor = sel ? [UIColor whiteColor].CGColor : [acc colorWithAlphaComponent:0.35].CGColor;
    }
    self.fxVolLabel.text = [NSString stringWithFormat:@"Volum Soundboard FX: %.0f%%", g_fxVolume * 100.0f];

    // Tab VIP
    for (UIButton *tb in self.themeButtons) {
        BOOL sel = (tb.tag == self.themeIdx);
        UIColor *tc = accent_for_theme((int)tb.tag);
        tb.backgroundColor = sel ? [tc colorWithAlphaComponent:0.80] : [UIColor colorWithWhite:1.0 alpha:0.07];
        tb.layer.borderColor = sel ? [UIColor whiteColor].CGColor : [tc colorWithAlphaComponent:0.55].CGColor;
    }
    self.alphaLabel.text = [NSString stringWithFormat:@"Opacitate Meniu: %.0f%%", self.menuAlpha * 100.0f];
}

- (void)tickUI {
    float level = g_vuLevel;
    g_vuLevel *= 0.65f;
    if (level > 1.0f) level = 1.0f;

    UIColor *acc = accent_for_theme(self.themeIdx);
    if (g_killMic) {
        self.liveDot.backgroundColor = [UIColor systemRedColor];
    } else if (g_musicPlaying) {
        self.liveDot.backgroundColor = [UIColor colorWithRed:0.20 green:0.95 blue:1.0 alpha:1.0];
    } else if (level > 0.08f) {
        self.liveDot.backgroundColor = [UIColor colorWithRed:0.25 green:1.0 blue:0.55 alpha:1.0];
    } else {
        self.liveDot.backgroundColor = g_boostEnabled ? acc : [UIColor grayColor];
    }

    // Daca piesa s-a terminat pe thread-ul audio, opreste monitorul
    if (!g_musicPlaying && self.monitorPlayer && self.monitorPlayer.isPlaying) {
        [self.monitorPlayer pause];
        [self refreshAllUI];
    }

    if (self.panel.hidden) return;

    if (self.activeTab == 0 && self.vuFill.superview) {
        CGFloat maxW = self.vuFill.superview.bounds.size.width;
        CGRect f = self.vuFill.frame;
        f.size.width = fmaxf(2.0f, maxW * level);
        self.vuFill.frame = f;
        if (level > 0.85f) self.vuFill.backgroundColor = [UIColor systemRedColor];
        else if (level > 0.55f) self.vuFill.backgroundColor = [UIColor systemPinkColor];
        else self.vuFill.backgroundColor = acc;
    } else if (self.activeTab == 2 && g_musicReady && g_musicFrames > 0) {
        int curSec = (int)(g_musicPos / (double)g_musicSR);
        int totSec = (int)((double)g_musicFrames / (double)g_musicSR);
        self.timeLabel.text = [NSString stringWithFormat:@"%02d:%02d / %02d:%02d",
                               curSec / 60, curSec % 60, totSec / 60, totSec % 60];
        if (!self.isSeeking) {
            self.seekSlider.value = (float)(g_musicPos / (double)g_musicFrames);
        }
    } else if (self.activeTab == 4) {
        long total = g_auHits + g_aqHits + g_engHits;
        if (total == 0) {
            self.diagLabel.text = [NSString stringWithFormat:@"Hooks GOT: %d | Astept microfon in joc...\nmade by danutxx VIP v7", g_gotHooks];
            self.diagLabel.textColor = [UIColor systemOrangeColor];
        } else {
            NSString *src = g_auHits ? @"AudioUnit" : (g_aqHits ? @"AudioQueue" : @"AVEngine");
            NSString *fmt = g_lastIsFloat ? @"Float" : @"Int";
            self.diagLabel.text = [NSString stringWithFormat:@"ACTIV: %@ (%d-bit %@ @ %dHz)\nGOT:%d | Pachete:%ld | Nivel:%.0f%%",
                                   src, g_lastBits, fmt, g_lastSR, g_gotHooks, total, level * 100.0f];
            self.diagLabel.textColor = [UIColor colorWithRed:0.40 green:1.0 blue:0.65 alpha:1.0];
        }
    }

    if (g_boostEnabled) apply_hw_gain();
}

// ============================================================
//  ACTIUNI UI
// ============================================================

- (void)togglePanel {
    UIWindow *win = [self activeWindow];
    if (win) {
        self.panel.center = CGPointMake(win.bounds.size.width / 2.0, win.bounds.size.height / 2.0);
        [win bringSubviewToFront:self.panel];
        [win bringSubviewToFront:self.floatBar];
    }
    self.panel.hidden = !self.panel.hidden;
    if (!self.panel.hidden) {
        patch_got_all();
        [self refreshAllUI];
    }
}

- (void)tabTapped:(UIButton *)btn { self.activeTab = (int)btn.tag; [self refreshAllUI]; }

- (void)masterChanged:(UISwitch *)sw { g_boostEnabled = sw.isOn ? 1 : 0; apply_hw_gain(); [self saveSettings]; [self refreshAllUI]; }
- (void)gainChanged:(UISlider *)sl   { g_micGain = sl.value; [self saveSettings]; [self refreshAllUI]; }
- (void)presetTapped:(UIButton *)btn {
    g_micGain = (float)btn.tag; self.gainSlider.value = g_micGain;
    if (!g_boostEnabled && g_micGain > 1.0f) { g_boostEnabled = 1; self.masterSwitch.on = YES; }
    apply_hw_gain(); [self saveSettings]; [self refreshAllUI];
}
- (void)spartChanged:(UISwitch *)sw {
    g_spartMode = sw.isOn ? 1 : 0;
    if (g_spartMode && g_cleanLoud) { g_cleanLoud = 0; self.cleanSwitch.on = NO; }
    [self saveSettings]; [self refreshAllUI];
}
- (void)spartDriveChanged:(UISlider *)sl { g_spartDrive = sl.value; [self saveSettings]; [self refreshAllUI]; }
- (void)cleanChanged:(UISwitch *)sw {
    g_cleanLoud = sw.isOn ? 1 : 0;
    if (g_cleanLoud && g_spartMode) { g_spartMode = 0; self.spartSwitch.on = NO; }
    [self saveSettings]; [self refreshAllUI];
}
- (void)bassChanged:(UISlider *)sl { g_bassBoost = sl.value; [self saveSettings]; [self refreshAllUI]; }
- (void)trebChanged:(UISlider *)sl { g_trebleBoost = sl.value; [self saveSettings]; [self refreshAllUI]; }
- (void)gateChanged:(UISlider *)sl { g_noiseGate = sl.value; [self saveSettings]; [self refreshAllUI]; }

- (void)voiceTapped:(UIButton *)btn {
    int m = (int)btn.tag;
    g_voiceMode = m;
    static const float defPitch[12] = { 1.00f, 1.32f, 1.48f, 0.80f, 0.62f, 1.62f, 1.00f, 1.05f, 1.00f, 1.18f, 0.92f, 1.00f };
    g_pitchRatio = defPitch[m];
    self.pitchSlider.value = g_pitchRatio;
    if (!g_boostEnabled && m != 0) { g_boostEnabled = 1; self.masterSwitch.on = YES; }
    [self saveSettings]; [self refreshAllUI];
}
- (void)pitchChanged:(UISlider *)sl     { g_pitchRatio = sl.value; [self saveSettings]; [self refreshAllUI]; }
- (void)echoMixChanged:(UISlider *)sl   { g_echoMix = sl.value; [self saveSettings]; [self refreshAllUI]; }
- (void)echoDelayChanged:(UISlider *)sl { g_echoDelayMs = sl.value; [self saveSettings]; [self refreshAllUI]; }

// --- Actiuni Muzica ---
- (void)addMusicTapped {
    UIViewController *vc = [self topViewController];
    if (!vc) return;
    self.panel.hidden = YES;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    NSArray *types = @[@"public.audio", @"public.mp3", @"public.mpeg-4-audio", @"com.microsoft.waveform-audio"];
    UIDocumentPickerViewController *picker = [[UIDocumentPickerViewController alloc] initWithDocumentTypes:types
                                                                                                    inMode:UIDocumentPickerModeImport];
#pragma clang diagnostic pop
    picker.delegate = self;
    picker.allowsMultipleSelection = YES;
    [vc presentViewController:picker animated:YES completion:nil];
}

- (void)playPauseTapped {
    if (!g_musicReady || g_musicFrames == 0) {
        if (self.playlistURLs.count > 0) {
            [self loadTrackFromURL:self.playlistURLs.firstObject autoPlay:YES];
        } else {
            [self addMusicTapped];
        }
        return;
    }
    g_musicPlaying = !g_musicPlaying;
    [self syncMonitorPlayer];
    [self refreshAllUI];
}

- (void)stopMusicTapped {
    g_musicPlaying = 0;
    g_musicPos = 0.0;
    if (self.monitorPlayer) {
        [self.monitorPlayer stop];
        self.monitorPlayer.currentTime = 0.0;
    }
    self.seekSlider.value = 0.0f;
    [self refreshAllUI];
}

- (void)seekTouchDown { self.isSeeking = YES; }
- (void)seekChanged:(UISlider *)sl {
    if (!g_musicReady || g_musicFrames == 0) return;
    g_musicPos = (double)sl.value * (double)g_musicFrames;
    int curSec = (int)(g_musicPos / (double)g_musicSR);
    int totSec = (int)((double)g_musicFrames / (double)g_musicSR);
    self.timeLabel.text = [NSString stringWithFormat:@"%02d:%02d / %02d:%02d",
                           curSec / 60, curSec % 60, totSec / 60, totSec % 60];
}
- (void)seekTouchUp {
    self.isSeeking = NO;
    if (self.monitorPlayer && g_musicReady) {
        self.monitorPlayer.currentTime = g_musicPos / (double)g_musicSR;
    }
}

- (void)musicVolChanged:(UISlider *)sl {
    g_musicVol = sl.value;
    if (self.monitorPlayer) self.monitorPlayer.volume = fminf(1.0f, g_musicVol);
    [self saveSettings]; [self refreshAllUI];
}
- (void)musicOnlyChanged:(UISwitch *)sw    { g_musicOnly = sw.isOn ? 1 : 0; [self saveSettings]; }
- (void)musicMonitorChanged:(UISwitch *)sw { self.monitorMusic = sw.isOn; [self syncMonitorPlayer]; [self saveSettings]; }
- (void)musicLoopChanged:(UISwitch *)sw    { g_musicLoop = sw.isOn ? 1 : 0; if (self.monitorPlayer) self.monitorPlayer.numberOfLoops = g_musicLoop ? -1 : 0; [self saveSettings]; }
- (void)musicSpartChanged:(UISwitch *)sw   { g_musicSpart = sw.isOn ? 1 : 0; [self saveSettings]; }

- (void)playlistItemTapped:(UIButton *)btn {
    NSInteger idx = btn.tag;
    if (idx >= 0 && idx < (NSInteger)self.playlistURLs.count) {
        [self loadTrackFromURL:self.playlistURLs[idx] autoPlay:YES];
    }
}

- (void)playlistDeleteTapped:(UIButton *)btn {
    NSInteger idx = btn.tag - 1000;
    if (idx >= 0 && idx < (NSInteger)self.playlistURLs.count) {
        NSURL *u = self.playlistURLs[idx];
        if (self.currentTrackURL && [self.currentTrackURL.lastPathComponent isEqualToString:u.lastPathComponent]) {
            [self stopMusicTapped];
            g_musicReady = 0;
            self.currentTrackURL = nil;
            self.currentTrackName = @"Nicio melodie incarcata";
            self.trackNameLabel.text = self.currentTrackName;
        }
        [[NSFileManager defaultManager] removeItemAtURL:u error:nil];
        [self reloadPlaylistUI];
        [self refreshAllUI];
    }
}

// --- Actiuni FX & VIP ---
- (void)fxTapped:(UIButton *)btn      { int c = (int)btn.tag; g_fxMode = (g_fxMode == c) ? 0 : c; [self refreshAllUI]; }
- (void)stopFxTapped                  { g_fxMode = 0; [self refreshAllUI]; }
- (void)fxVolChanged:(UISlider *)sl   { g_fxVolume = sl.value; [self saveSettings]; [self refreshAllUI]; }
- (void)killChanged:(UISwitch *)sw    { g_killMic = sw.isOn ? 1 : 0; [self refreshAllUI]; }
- (void)themeTapped:(UIButton *)btn   { self.themeIdx = (int)btn.tag; [self saveSettings]; [self applyThemeVisuals]; }
- (void)alphaChanged:(UISlider *)sl   { self.menuAlpha = sl.value; self.panel.alpha = self.menuAlpha; [self saveSettings]; [self refreshAllUI]; }
- (void)miniBarChanged:(UISwitch *)sw { self.compactBar = sw.isOn ? 1 : 0; [self saveSettings]; [self refreshAllUI]; }

- (void)resetAllTapped {
    g_boostEnabled = 1;  self.masterSwitch.on = YES;
    g_micGain = 1.0f;    self.gainSlider.value = 1.0f;
    g_spartMode = 0;     self.spartSwitch.on = NO;
    g_spartDrive = 0.65f; self.spartDriveSlider.value = 0.65f;
    g_cleanLoud = 0;     self.cleanSwitch.on = NO;
    g_bassBoost = 0.0f;  self.bassSlider.value = 0.0f;
    g_trebleBoost = 0.0f; self.trebSlider.value = 0.0f;
    g_noiseGate = 0.0f;  self.gateSlider.value = 0.0f;
    g_voiceMode = 0;
    g_pitchRatio = 1.0f; self.pitchSlider.value = 1.0f;
    g_echoMix = 0.0f;    self.echoMixSlider.value = 0.0f;
    g_echoDelayMs = 200.0f; self.echoDelaySlider.value = 200.0f;
    g_fxMode = 0;
    g_killMic = 0;       self.killSwitch.on = NO;
    g_musicVol = 1.0f;   self.musicVolSlider.value = 1.0f;
    g_musicOnly = 1;     self.musicOnlySwitch.on = YES;
    g_musicLoop = 1;     self.musicLoopSwitch.on = YES;
    g_musicSpart = 0;    self.musicSpartSwitch.on = NO;
    self.themeIdx = 0;
    self.menuAlpha = 0.95f; self.alphaSlider.value = 0.95f;
    [self saveSettings];
    [self applyThemeVisuals];
}

- (void)handlePan:(UIPanGestureRecognizer *)pan {
    UIView *sv = self.floatBar.superview;
    if (!sv) return;
    CGPoint t = [pan translationInView:sv];
    CGPoint c = CGPointMake(self.floatBar.center.x + t.x, self.floatBar.center.y + t.y);
    CGFloat hw = self.floatBar.bounds.size.width / 2.0;
    CGFloat hh = self.floatBar.bounds.size.height / 2.0;
    if (c.x < hw) c.x = hw;
    if (c.x > sv.bounds.size.width - hw) c.x = sv.bounds.size.width - hw;
    if (c.y < hh) c.y = hh;
    if (c.y > sv.bounds.size.height - hh) c.y = sv.bounds.size.height - hh;
    self.floatBar.center = c;
    [pan setTranslation:CGPointZero inView:sv];
}

@end

__attribute__((constructor))
static void init_mic_boost(void) {
    void *real_aur = dlsym(RTLD_DEFAULT, "AudioUnitRender");
    void *real_aq = dlsym(RTLD_DEFAULT, "AudioQueueNewInput");
    if (real_aur) orig_AudioUnitRender = (AudioUnitRender_t)real_aur;
    if (real_aq) orig_AudioQueueNewInput = (AudioQueueNewInput_t)real_aq;

    patch_got_all();

    void *tmp_aur = NULL;
    void *tmp_aq = NULL;
    struct rebinding rebindings[] = {
        {"AudioUnitRender", (void *)hooked_AudioUnitRender, &tmp_aur},
        {"AudioQueueNewInput", (void *)hooked_AudioQueueNewInput, &tmp_aq}
    };
    rebind_symbols(rebindings, 2);

    Method origM = class_getInstanceMethod([AVAudioNode class], @selector(installTapOnBus:bufferSize:format:block:));
    Method swizM = class_getInstanceMethod([AVAudioNode class], @selector(mb_installTapOnBus:bufferSize:format:block:));
    if (origM && swizM) {
        method_exchangeImplementations(origM, swizM);
    }

    [[NSNotificationCenter defaultCenter] addObserverForName:UIApplicationDidBecomeActiveNotification
                                                      object:nil
                                                       queue:[NSOperationQueue mainQueue]
                                                  usingBlock:^(NSNotification *note) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.5 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            [[MicBoostVIP shared] attachToWindow];
        });
    }];
}
