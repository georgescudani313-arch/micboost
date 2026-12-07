#import <UIKit/UIKit.h>
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <CoreGraphics/CoreGraphics.h>
#import <AudioToolbox/AudioToolbox.h>
#import <AVFoundation/AVFoundation.h>
#import <mach/mach.h>
#import <mach-o/dyld.h>
#import <mach-o/loader.h>
#import <mach-o/nlist.h>
#include <dlfcn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

// ============================================================
//  DANUTXX MICBOOST VIP v8.1 — FIXED HOOKS + CLEAN AUDIO
//  AU + AUDIOQUEUE + DYLD CALLBACK • 18 VOICES • CLEAN BASS
// ============================================================

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

// ============================================================
//  1. SAFE ARM64 FISHHOOK (DOAR APP + FRAMEWORKS, CU DYLD CB)
// ============================================================

typedef struct {
    const char *name;
    void *replacement;
    void **replaced;
} DanutRebind;

static void rebind_section(struct section_64 *sec, intptr_t slide,
                           struct nlist_64 *symtab, uint32_t nsyms,
                           char *strtab, uint32_t strsize,
                           uint32_t *indirect_symtab, uint32_t nindirect,
                           DanutRebind *rebinds, size_t rebind_cnt) {
    if (sec->reserved1 >= nindirect) return;
    uint32_t *indirect_indices = indirect_symtab + sec->reserved1;
    void **bindings = (void **)((uintptr_t)slide + sec->addr);
    size_t count = sec->size / sizeof(void *);
    if (sec->reserved1 + count > nindirect) {
        count = nindirect - sec->reserved1;
    }

    for (size_t i = 0; i < count; i++) {
        uint32_t sym_idx = indirect_indices[i];
        if (sym_idx == INDIRECT_SYMBOL_ABS || sym_idx == INDIRECT_SYMBOL_LOCAL ||
            sym_idx == (INDIRECT_SYMBOL_LOCAL | INDIRECT_SYMBOL_ABS)) {
            continue;
        }
        if (sym_idx >= nsyms) continue;
        uint32_t str_off = symtab[sym_idx].n_un.n_strx;
        if (str_off >= strsize) continue;
        const char *sym_name = strtab + str_off;
        if (!sym_name || sym_name[0] != '_') continue;

        for (size_t r = 0; r < rebind_cnt; r++) {
            if (strcmp(&sym_name[1], rebinds[r].name) == 0) {
                if (bindings[i] == rebinds[r].replacement) break;
                if (rebinds[r].replaced && *rebinds[r].replaced == NULL) {
                    *rebinds[r].replaced = bindings[i];
                }
                vm_address_t page = ((vm_address_t)&bindings[i]) & ~(vm_address_t)(vm_page_size - 1);
                kern_return_t kr = vm_protect(mach_task_self(), page, vm_page_size, NO,
                                              VM_PROT_READ | VM_PROT_WRITE);
                if (kr != KERN_SUCCESS) {
                    kr = vm_protect(mach_task_self(), page, vm_page_size, NO,
                                    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
                }
                if (kr == KERN_SUCCESS) {
                    bindings[i] = rebinds[r].replacement;
                }
                break;
            }
        }
    }
}

static void rebind_image_safe(const struct mach_header *mh, intptr_t slide,
                              DanutRebind *rebinds, size_t rebind_cnt) {
    if (!mh || mh->magic != MH_MAGIC_64) return;

    Dl_info dli;
    if (dladdr(mh, &dli) == 0 || !dli.dli_fname) return;
    const char *path = dli.dli_fname;
    if (strstr(path, "MicBoost") != NULL) return;
    if (strncmp(path, "/System/", 8) == 0 || strncmp(path, "/usr/", 5) == 0) return;

    const struct mach_header_64 *mh64 = (const struct mach_header_64 *)mh;
    uintptr_t cur = (uintptr_t)mh64 + sizeof(struct mach_header_64);

    struct segment_command_64 *linkedit = NULL;
    struct symtab_command *symtab_cmd = NULL;
    struct dysymtab_command *dysymtab_cmd = NULL;

    for (uint32_t i = 0; i < mh64->ncmds; i++) {
        struct load_command *lc = (struct load_command *)cur;
        if (lc->cmd == LC_SEGMENT_64) {
            struct segment_command_64 *seg = (struct segment_command_64 *)lc;
            if (strcmp(seg->segname, SEG_LINKEDIT) == 0) linkedit = seg;
        } else if (lc->cmd == LC_SYMTAB) {
            symtab_cmd = (struct symtab_command *)lc;
        } else if (lc->cmd == LC_DYSYMTAB) {
            dysymtab_cmd = (struct dysymtab_command *)lc;
        }
        cur += lc->cmdsize;
    }

    if (!linkedit || !symtab_cmd || !dysymtab_cmd || dysymtab_cmd->nindirectsyms == 0) return;

    uintptr_t linkedit_base = (uintptr_t)slide + linkedit->vmaddr - linkedit->fileoff;
    struct nlist_64 *symtab = (struct nlist_64 *)(linkedit_base + symtab_cmd->symoff);
    char *strtab = (char *)(linkedit_base + symtab_cmd->stroff);
    uint32_t *indirect_symtab = (uint32_t *)(linkedit_base + dysymtab_cmd->indirectsymoff);

    cur = (uintptr_t)mh64 + sizeof(struct mach_header_64);
    for (uint32_t i = 0; i < mh64->ncmds; i++) {
        struct load_command *lc = (struct load_command *)cur;
        if (lc->cmd == LC_SEGMENT_64) {
            struct segment_command_64 *seg = (struct segment_command_64 *)lc;
            if (strcmp(seg->segname, SEG_DATA) == 0 || strcmp(seg->segname, "__DATA_CONST") == 0) {
                struct section_64 *secs = (struct section_64 *)((uintptr_t)seg + sizeof(struct segment_command_64));
                for (uint32_t j = 0; j < seg->nsects; j++) {
                    uint32_t stype = secs[j].flags & SECTION_TYPE;
                    if (stype == S_LAZY_SYMBOL_POINTERS || stype == S_NON_LAZY_SYMBOL_POINTERS) {
                        rebind_section(&secs[j], slide, symtab, symtab_cmd->nsyms,
                                       strtab, symtab_cmd->strsize,
                                       indirect_symtab, dysymtab_cmd->nindirectsyms,
                                       rebinds, rebind_cnt);
                    }
                }
            }
        }
        cur += lc->cmdsize;
    }
}

// ============================================================
//  2. LOCK-FREE DSP FILTERS, SMOOTH PITCH SHIFTER & LIMITER
// ============================================================

typedef struct {
    float b0, b1, b2, a1, a2;
    float z1, z2;
} Biquad;

static inline void bq_reset(Biquad *q) { q->z1 = 0.0f; q->z2 = 0.0f; }

static inline float bq_step(Biquad *q, float x) {
    float y = q->b0 * x + q->z1;
    q->z1 = q->b1 * x - q->a1 * y + q->z2;
    q->z2 = q->b2 * x - q->a2 * y;
    return y;
}

static void bq_set_bypass(Biquad *q) {
    q->b0 = 1.0f; q->b1 = 0.0f; q->b2 = 0.0f; q->a1 = 0.0f; q->a2 = 0.0f;
}

static void bq_set_hpf(Biquad *q, float sr, float fc, float Q) {
    if (fc < 15.0f) fc = 15.0f;
    if (fc > sr * 0.44f) fc = sr * 0.44f;
    float w0 = 2.0f * (float)M_PI * fc / sr;
    float cs = cosf(w0), sn = sinf(w0), alpha = sn / (2.0f * Q);
    float a0 = 1.0f + alpha;
    q->b0 =  ((1.0f + cs) * 0.5f) / a0;
    q->b1 = -(1.0f + cs) / a0;
    q->b2 =  ((1.0f + cs) * 0.5f) / a0;
    q->a1 = (-2.0f * cs) / a0;
    q->a2 = (1.0f - alpha) / a0;
}

static void bq_set_lpf(Biquad *q, float sr, float fc, float Q) {
    if (fc < 80.0f) fc = 80.0f;
    if (fc > sr * 0.44f) fc = sr * 0.44f;
    float w0 = 2.0f * (float)M_PI * fc / sr;
    float cs = cosf(w0), sn = sinf(w0), alpha = sn / (2.0f * Q);
    float a0 = 1.0f + alpha;
    q->b0 = ((1.0f - cs) * 0.5f) / a0;
    q->b1 = (1.0f - cs) / a0;
    q->b2 = ((1.0f - cs) * 0.5f) / a0;
    q->a1 = (-2.0f * cs) / a0;
    q->a2 = (1.0f - alpha) / a0;
}

static void bq_set_peak(Biquad *q, float sr, float fc, float Q, float dB) {
    if (fabsf(dB) < 0.1f) { bq_set_bypass(q); return; }
    if (fc > sr * 0.43f) fc = sr * 0.43f;
    float A = powf(10.0f, dB / 40.0f);
    float w0 = 2.0f * (float)M_PI * fc / sr;
    float cs = cosf(w0), sn = sinf(w0), alpha = sn / (2.0f * Q);
    float a0 = 1.0f + alpha / A;
    q->b0 = (1.0f + alpha * A) / a0;
    q->b1 = (-2.0f * cs) / a0;
    q->b2 = (1.0f - alpha * A) / a0;
    q->a1 = (-2.0f * cs) / a0;
    q->a2 = (1.0f - alpha / A) / a0;
}

static void bq_set_lowshelf(Biquad *q, float sr, float fc, float dB) {
    if (fabsf(dB) < 0.1f) { bq_set_bypass(q); return; }
    if (fc > sr * 0.40f) fc = sr * 0.40f;
    float A = powf(10.0f, dB / 40.0f);
    float w0 = 2.0f * (float)M_PI * fc / sr;
    float cs = cosf(w0), sn = sinf(w0);
    float beta = sqrtf(A) / 0.707f;
    float a0 = (A + 1.0f) + (A - 1.0f) * cs + beta * sn;
    q->b0 = (A * ((A + 1.0f) - (A - 1.0f) * cs + beta * sn)) / a0;
    q->b1 = (2.0f * A * ((A - 1.0f) - (A + 1.0f) * cs)) / a0;
    q->b2 = (A * ((A + 1.0f) - (A - 1.0f) * cs - beta * sn)) / a0;
    q->a1 = (-2.0f * ((A - 1.0f) + (A + 1.0f) * cs)) / a0;
    q->a2 = ((A + 1.0f) + (A - 1.0f) * cs - beta * sn) / a0;
}

static inline float soft_limit(float x) {
    if (!isfinite(x)) return 0.0f;
    float ax = fabsf(x);
    if (ax <= 0.72f) return x;
    float sg = (x > 0.0f) ? 1.0f : -1.0f;
    return sg * (0.72f + 0.20f * tanhf((ax - 0.72f) / 0.20f));
}

#define PS_SIZE 4096
#define PS_MASK (PS_SIZE - 1)

typedef struct {
    float buf[PS_SIZE];
    int wr;
    float ph;
} PitchState;

static inline float ps_read_lin(const float *buf, float idx) {
    while (idx < 0.0f) idx += (float)PS_SIZE;
    int i0 = ((int)idx) & PS_MASK;
    int i1 = (i0 + 1) & PS_MASK;
    float f = idx - floorf(idx);
    return buf[i0] + f * (buf[i1] - buf[i0]);
}

static inline float ps_process(PitchState *ps, float x, float ratio, float sr) {
    ps->buf[ps->wr] = x;
    int wPos = ps->wr;
    ps->wr = (ps->wr + 1) & PS_MASK;

    if (fabsf(ratio - 1.0f) < 0.005f) return x;

    float win = sr * 0.032f;
    if (win < 384.0f) win = 384.0f;
    if (win > 1800.0f) win = 1800.0f;

    float step = (1.0f - ratio) / win;
    ps->ph += step;
    if (ps->ph >= 1.0f) ps->ph -= 1.0f;
    if (ps->ph < 0.0f)  ps->ph += 1.0f;

    float p1 = ps->ph;
    float p2 = p1 + 0.5f;
    if (p2 >= 1.0f) p2 -= 1.0f;

    float w1 = 0.5f * (1.0f - cosf(2.0f * (float)M_PI * p1));
    float w2 = 1.0f - w1;

    float s1 = ps_read_lin(ps->buf, (float)wPos - p1 * win);
    float s2 = ps_read_lin(ps->buf, (float)wPos - p2 * win);
    return s1 * w1 + s2 * w2;
}

#define REV_SIZE 16384
#define REV_MASK (REV_SIZE - 1)
static float gRevBuf[REV_SIZE];
static int gRevWr = 0;

static inline float reverb_step(float x, float wet, float fb, float sr) {
    if (wet <= 0.001f) return x;
    int t1 = (int)(sr * 0.029f);
    int t2 = (int)(sr * 0.053f);
    int t3 = (int)(sr * 0.089f);
    int t4 = (int)(sr * 0.137f);
    float d1 = gRevBuf[(gRevWr - t1) & REV_MASK];
    float d2 = gRevBuf[(gRevWr - t2) & REV_MASK];
    float d3 = gRevBuf[(gRevWr - t3) & REV_MASK];
    float d4 = gRevBuf[(gRevWr - t4) & REV_MASK];
    float rv = (d1 * 0.35f + d2 * 0.30f + d3 * 0.20f + d4 * 0.15f);
    gRevBuf[gRevWr] = soft_limit(x + rv * fb);
    gRevWr = (gRevWr + 1) & REV_MASK;
    return x * (1.0f - wet * 0.45f) + rv * wet;
}

// ============================================================
//  3. SHARED LOCK-FREE AUDIO STATE (18 VOCI + MUZICA + FX)
// ============================================================

#define VOICE_COUNT 18
static const char *kVoiceNames[VOICE_COUNT] = {
    "Normal",       // 0
    "Femeie",       // 1
    "Fata",         // 2
    "Femeie Sexy",  // 3
    "Barbat Grav",  // 4
    "GigaChad",     // 5
    "Demon",        // 6
    "Copil",        // 7
    "Politie",      // 8
    "Megafon",      // 9
    "Robot",        // 10
    "Alien",        // 11
    "Pestera",      // 12
    "Telefon",      // 13
    "Anonim",       // 14
    "Betiv",        // 15
    "Batran",       // 16
    "Studio / Rap"  // 17
};

static volatile int   gMasterEnable  = 1;
static volatile int   gVoiceIdx      = 0;
static volatile float gMicGain       = 1.15f;
static volatile float gBassLevel     = 0.0f;
static volatile int   gBassOnMic     = 0;
static volatile int   gNoiseGateOn   = 0;
static volatile float gGateThresh    = 0.015f;
static volatile int   gMuteMyMic     = 0;

static atomic_int gSongBusy   = 0;
static float     *gSongPCM    = NULL;
static uint32_t   gSongFrames = 0;
static double     gSongSR     = 44100.0;
static volatile int    gMusicPlaying = 0;
static volatile int    gMusicLoop    = 1;
static volatile float  gMusicVol     = 0.72f;
static volatile float  gMusicSpeed   = 1.00f;
static volatile double gMusicCursor  = 0.0;

static volatile int   gLocalMonitor  = 1;
static volatile float gMonitorVol    = 0.35f;

static volatile int   gSfxType       = 0;
static volatile float gSfxTime       = 0.0f;
static volatile float gSfxDur        = 0.0f;

static AudioUnit gLastMicUnit   = NULL;
static volatile double gLiveSR  = 48000.0;
static volatile int gLiveBits   = 16;
static volatile int gLiveFloat  = 0;
static volatile int gLiveCh     = 1;
static volatile int gHookHits   = 0;
static volatile int gHookSrc    = 0; // 1=AudioUnit, 2=AudioQueue, 3=AudioQueueDQ
static int gFmtRefreshCnt       = 0;

static PitchState gPitch1, gPitch2;
static Biquad gMicHPF, gMicEQ1, gMicEQ2, gMicLPF;
static Biquad gMusHPF, gMusBass, gMusMid, gMusLPF;
static double gDspSR    = 0.0;
static int    gDspVoice = -1;
static float  gDspBass  = -1.0f;
static float  gGateEnv  = 0.0f;
static float  gGateGain = 1.0f;
static float  gOscPhase = 0.0f;
static float  gLfoPhase = 0.0f;

static void update_dsp_filters_if_needed(double sr) {
    int v = gVoiceIdx;
    float b = gBassLevel;
    if (fabs(sr - gDspSR) < 1.0 && v == gDspVoice && fabsf(b - gDspBass) < 0.005f) return;

    float fsr = (float)sr;
    if (fsr < 8000.0f) fsr = 16000.0f;

    bq_set_hpf(&gMicHPF, fsr, 55.0f, 0.707f);
    bq_set_bypass(&gMicEQ1);
    bq_set_bypass(&gMicEQ2);
    bq_set_lpf(&gMicLPF, fsr, fsr * 0.43f, 0.707f);

    switch (v) {
        case 1: // Femeie
            bq_set_hpf(&gMicHPF, fsr, 175.0f, 0.85f);
            bq_set_peak(&gMicEQ1, fsr, 320.0f, 1.0f, -3.5f);
            bq_set_peak(&gMicEQ2, fsr, 3100.0f, 1.0f, +4.8f);
            bq_set_lpf(&gMicLPF, fsr, fminf(7600.0f, fsr * 0.43f), 0.707f);
            break;
        case 2: // Fata
            bq_set_hpf(&gMicHPF, fsr, 210.0f, 0.85f);
            bq_set_peak(&gMicEQ1, fsr, 360.0f, 1.0f, -4.0f);
            bq_set_peak(&gMicEQ2, fsr, 3600.0f, 1.0f, +5.2f);
            bq_set_lpf(&gMicLPF, fsr, fminf(7800.0f, fsr * 0.43f), 0.707f);
            break;
        case 3: // Femeie Sexy
            bq_set_hpf(&gMicHPF, fsr, 160.0f, 0.80f);
            bq_set_peak(&gMicEQ1, fsr, 290.0f, 1.0f, -2.5f);
            bq_set_peak(&gMicEQ2, fsr, 2800.0f, 0.9f, +4.0f);
            bq_set_lpf(&gMicLPF, fsr, fminf(7200.0f, fsr * 0.43f), 0.707f);
            break;
        case 4: // Barbat Grav
            bq_set_hpf(&gMicHPF, fsr, 50.0f, 0.707f);
            bq_set_lowshelf(&gMicEQ1, fsr, 150.0f, +5.0f);
            bq_set_peak(&gMicEQ2, fsr, 2200.0f, 1.0f, +2.0f);
            break;
        case 5: // GigaChad
            bq_set_hpf(&gMicHPF, fsr, 48.0f, 0.707f);
            bq_set_lowshelf(&gMicEQ1, fsr, 130.0f, +7.5f);
            bq_set_peak(&gMicEQ2, fsr, 2600.0f, 1.0f, +3.0f);
            break;
        case 6: // Demon
            bq_set_hpf(&gMicHPF, fsr, 45.0f, 0.707f);
            bq_set_lowshelf(&gMicEQ1, fsr, 140.0f, +6.5f);
            bq_set_lpf(&gMicLPF, fsr, fminf(3800.0f, fsr * 0.43f), 0.707f);
            break;
        case 7: // Copil
            bq_set_hpf(&gMicHPF, fsr, 260.0f, 0.80f);
            bq_set_peak(&gMicEQ2, fsr, 3800.0f, 1.1f, +4.0f);
            break;
        case 8: // Politie
            bq_set_hpf(&gMicHPF, fsr, 420.0f, 1.1f);
            bq_set_peak(&gMicEQ1, fsr, 1650.0f, 1.4f, +6.5f);
            bq_set_lpf(&gMicLPF, fsr, fminf(2700.0f, fsr * 0.43f), 1.0f);
            break;
        case 9: // Megafon
            bq_set_hpf(&gMicHPF, fsr, 520.0f, 1.2f);
            bq_set_peak(&gMicEQ1, fsr, 1900.0f, 1.5f, +8.0f);
            bq_set_lpf(&gMicLPF, fsr, fminf(3100.0f, fsr * 0.43f), 1.0f);
            break;
        case 13: // Telefon
            bq_set_hpf(&gMicHPF, fsr, 360.0f, 1.0f);
            bq_set_lpf(&gMicLPF, fsr, fminf(2900.0f, fsr * 0.43f), 1.0f);
            break;
        case 14: // Anonim
            bq_set_hpf(&gMicHPF, fsr, 65.0f, 0.707f);
            bq_set_lowshelf(&gMicEQ1, fsr, 160.0f, +4.5f);
            bq_set_lpf(&gMicLPF, fsr, fminf(3400.0f, fsr * 0.43f), 0.8f);
            break;
        case 16: // Batran
            bq_set_hpf(&gMicHPF, fsr, 230.0f, 0.9f);
            bq_set_peak(&gMicEQ1, fsr, 1200.0f, 1.2f, +4.5f);
            bq_set_lpf(&gMicLPF, fsr, fminf(3200.0f, fsr * 0.43f), 0.8f);
            break;
        case 17: // Studio / Rap
            bq_set_hpf(&gMicHPF, fsr, 85.0f, 0.707f);
            bq_set_peak(&gMicEQ1, fsr, 280.0f, 1.1f, -2.5f);
            bq_set_peak(&gMicEQ2, fsr, 3800.0f, 0.9f, +4.0f);
            break;
        default:
            break;
    }

    bq_set_hpf(&gMusHPF, fsr, 38.0f, 0.707f);
    bq_set_lowshelf(&gMusBass, fsr, 95.0f, b * 13.5f);
    bq_set_peak(&gMusMid, fsr, 2800.0f, 0.9f, b * 1.5f);
    bq_set_lpf(&gMusLPF, fsr, fminf(7800.0f, fsr * 0.42f), 0.707f);

    if (fabs(sr - gDspSR) >= 1.0) {
        bq_reset(&gMicHPF); bq_reset(&gMicEQ1); bq_reset(&gMicEQ2); bq_reset(&gMicLPF);
        bq_reset(&gMusHPF); bq_reset(&gMusBass); bq_reset(&gMusMid); bq_reset(&gMusLPF);
    }

    gDspSR = sr;
    gDspVoice = v;
    gDspBass = b;
}

static inline float synth_sfx_sample(float sr) {
    int type = gSfxType;
    if (type == 0) return 0.0f;
    float t = gSfxTime, dur = gSfxDur;
    if (t >= dur) { gSfxType = 0; return 0.0f; }
    gSfxTime = t + (1.0f / sr);

    float env = 1.0f;
    if (t < 0.015f) env = t / 0.015f;
    else if (t > dur - 0.06f) env = fmaxf(0.0f, (dur - t) / 0.06f);

    float out = 0.0f;
    if (type == 1) {
        float f = 680.0f + 440.0f * sinf(2.0f * (float)M_PI * 1.6f * t);
        gOscPhase += 2.0f * (float)M_PI * f / sr;
        if (gOscPhase > 6.2831853f) gOscPhase -= 6.2831853f;
        out = 0.50f * sinf(gOscPhase) + 0.16f * sinf(gOscPhase * 3.0f);
    } else if (type == 2) {
        float p1 = 2.0f * (float)M_PI * 440.0f * t;
        float p2 = 2.0f * (float)M_PI * 554.37f * t;
        float p3 = 2.0f * (float)M_PI * 659.25f * t;
        out = 0.25f * (tanhf(2.2f * sinf(p1)) + tanhf(2.0f * sinf(p2)) + tanhf(2.0f * sinf(p3)));
    } else if (type == 3) {
        float p1 = 2.0f * (float)M_PI * 185.0f * t;
        float p2 = 2.0f * (float)M_PI * 233.0f * t;
        out = 0.35f * (tanhf(2.5f * sinf(p1)) + tanhf(2.5f * sinf(p2)));
    } else if (type == 4) {
        out = 0.55f * sinf(2.0f * (float)M_PI * 1000.0f * t);
    } else if (type == 5) {
        float f = 115.0f * expf(-t * 3.6f) + 42.0f;
        gOscPhase += 2.0f * (float)M_PI * f / sr;
        if (gOscPhase > 6.2831853f) gOscPhase -= 6.2831853f;
        out = 0.78f * tanhf(1.9f * sinf(gOscPhase)) * expf(-t * 2.0f);
    } else if (type == 6) {
        float f = 1400.0f * expf(-t * 7.5f) + 120.0f;
        gOscPhase += 2.0f * (float)M_PI * f / sr;
        if (gOscPhase > 6.2831853f) gOscPhase -= 6.2831853f;
        out = 0.55f * sinf(gOscPhase);
    }
    return out * env;
}

static inline float process_voice_sample(float x, float sr) {
    if (gMuteMyMic) return 0.0f;

    if (gNoiseGateOn) {
        float ax = fabsf(x);
        gGateEnv = (ax > gGateEnv) ? (gGateEnv * 0.85f + ax * 0.15f)
                                   : (gGateEnv * 0.9965f + ax * 0.0035f);
        float tgt = (gGateEnv >= gGateThresh) ? 1.0f : 0.04f;
        gGateGain += (tgt - gGateGain) * ((tgt > gGateGain) ? 0.06f : 0.003f);
        x *= gGateGain;
    }

    int v = gVoiceIdx;
    float y = x;

    float ratio = 1.0f;
    switch (v) {
        case 1: ratio = 1.22f; break;
        case 2: ratio = 1.31f; break;
        case 3: ratio = 1.18f; break;
        case 4: ratio = 0.82f; break;
        case 5: ratio = 0.74f; break;
        case 6: ratio = 0.68f; break;
        case 7: ratio = 1.44f; break;
        case 14: ratio = 0.78f; break;
        case 15: {
            gLfoPhase += 2.0f * (float)M_PI * 1.45f / sr;
            if (gLfoPhase > 6.2831853f) gLfoPhase -= 6.2831853f;
            ratio = 0.92f + 0.09f * sinf(gLfoPhase);
            break;
        }
        case 16: {
            gLfoPhase += 2.0f * (float)M_PI * 6.2f / sr;
            if (gLfoPhase > 6.2831853f) gLfoPhase -= 6.2831853f;
            ratio = 1.06f + 0.025f * sinf(gLfoPhase);
            break;
        }
        default: ratio = 1.0f; break;
    }

    if (v == 6) {
        float pMain = ps_process(&gPitch1, y, 0.70f, sr);
        float pSub  = ps_process(&gPitch2, y, 0.54f, sr);
        y = pMain * 0.72f + pSub * 0.45f;
    } else if (fabsf(ratio - 1.0f) >= 0.005f) {
        y = ps_process(&gPitch1, y, ratio, sr);
    }

    y = bq_step(&gMicHPF, y);
    y = bq_step(&gMicEQ1, y);
    y = bq_step(&gMicEQ2, y);
    y = bq_step(&gMicLPF, y);

    if (v == 10) {
        gLfoPhase += 2.0f * (float)M_PI * 52.0f / sr;
        if (gLfoPhase > 6.2831853f) gLfoPhase -= 6.2831853f;
        y = y * (0.45f + 0.55f * sinf(gLfoPhase));
    } else if (v == 11) {
        gLfoPhase += 2.0f * (float)M_PI * 11.0f / sr;
        if (gLfoPhase > 6.2831853f) gLfoPhase -= 6.2831853f;
        y = ps_process(&gPitch2, y, 1.16f + 0.14f * sinf(gLfoPhase), sr);
    } else if (v == 8) {
        y = tanhf(y * 1.7f) * 0.78f;
    } else if (v == 9) {
        y = tanhf(y * 2.4f) * 0.82f;
    } else if (v == 14) {
        gLfoPhase += 2.0f * (float)M_PI * 28.0f / sr;
        if (gLfoPhase > 6.2831853f) gLfoPhase -= 6.2831853f;
        y = y * (0.80f + 0.20f * sinf(gLfoPhase));
    } else if (v == 16) {
        y = y * (0.86f + 0.14f * sinf(gLfoPhase));
    }

    if (v == 12)      y = reverb_step(y, 0.62f, 0.58f, sr);
    else if (v == 6)  y = reverb_step(y, 0.35f, 0.42f, sr);
    else if (v == 3)  y = reverb_step(y, 0.18f, 0.25f, sr);
    else if (v == 17) y = reverb_step(y, 0.16f, 0.22f, sr);
    else if (v == 15) y = reverb_step(y, 0.20f, 0.25f, sr);

    y *= gMicGain;
    if (gBassOnMic && gBassLevel > 0.02f) {
        y = bq_step(&gMusBass, y);
    }
    return y;
}

static inline float fetch_music_sample(double unitSR) {
    if (!gMusicPlaying) return 0.0f;
    int expected = 0;
    if (!atomic_compare_exchange_strong(&gSongBusy, &expected, 1)) {
        return 0.0f;
    }

    float out = 0.0f;
    float *pcm = gSongPCM;
    uint32_t total = gSongFrames;
    if (pcm && total > 4) {
        double pos = gMusicCursor;
        double step = (gSongSR / unitSR) * (double)gMusicSpeed;
        if (step < 0.1) step = 0.1;
        if (step > 5.0) step = 5.0;

        if (pos >= (double)(total - 2)) {
            if (gMusicLoop) pos = fmod(pos, (double)(total - 2));
            else { gMusicPlaying = 0; pos = 0.0; }
        }
        if (gMusicPlaying) {
            uint32_t i0 = (uint32_t)pos;
            uint32_t i1 = (i0 + 1 < total) ? (i0 + 1) : i0;
            float frac = (float)(pos - (double)i0);
            if (step > 1.35) {
                // Filtru rapid anti-aliasing pt 16kHz / 24kHz (elimina sunetul spurcat!)
                uint32_t im = (i0 > 0) ? (i0 - 1) : 0;
                uint32_t i2 = (i0 + 2 < total) ? (i0 + 2) : i1;
                out = (pcm[im] + pcm[i0] * 2.0f + pcm[i1] * 2.0f + pcm[i2]) * (1.0f / 6.0f);
            } else {
                out = pcm[i0] + frac * (pcm[i1] - pcm[i0]);
            }
            gMusicCursor = pos + step;
        }
    }
    atomic_store(&gSongBusy, 0);

    if (out != 0.0f) {
        out = bq_step(&gMusHPF, out);
        out = bq_step(&gMusLPF, out);
        if (gBassLevel > 0.01f) {
            out = bq_step(&gMusBass, out);
            out = bq_step(&gMusMid, out);
            out *= (1.0f / (1.0f + gBassLevel * 0.55f));
        }
        out *= gMusicVol;
    }
    return out;
}

// Procesor comun pentru buffer intercalat (AudioQueue)
static void process_interleaved_pcm(void *data, UInt32 numFrames, UInt32 chs,
                                    BOOL isFloat, UInt32 bits, double sr) {
    if (!data || numFrames == 0 || !gMasterEnable) return;
    if (chs == 0) chs = 1;
    if (sr < 8000.0 || sr > 96000.0) sr = 48000.0;

    gLiveSR    = sr;
    gLiveBits  = (int)bits;
    gLiveFloat = isFloat ? 1 : 0;
    gLiveCh    = (int)chs;

    update_dsp_filters_if_needed(sr);
    float fsr = (float)sr;

    if (isFloat && bits == 32) {
        float *p = (float *)data;
        for (UInt32 f = 0; f < numFrames; f++) {
            float micIn = p[f * chs];
            float out = soft_limit(process_voice_sample(micIn, fsr) + fetch_music_sample(sr) + synth_sfx_sample(fsr));
            for (UInt32 c = 0; c < chs; c++) p[f * chs + c] = out;
        }
    } else if (!isFloat && bits == 16) {
        int16_t *p = (int16_t *)data;
        for (UInt32 f = 0; f < numFrames; f++) {
            float micIn = (float)p[f * chs] / 32768.0f;
            float out = soft_limit(process_voice_sample(micIn, fsr) + fetch_music_sample(sr) + synth_sfx_sample(fsr));
            int32_t iv = (int32_t)(out * 32767.0f);
            if (iv > 32767) iv = 32767; else if (iv < -32768) iv = -32768;
            for (UInt32 c = 0; c < chs; c++) p[f * chs + c] = (int16_t)iv;
        }
    }
}

// ============================================================
//  4. ALL MICROPHONE HOOKS (AUDIOUNIT + AUDIOQUEUE)
// ============================================================

typedef OSStatus (*AudioUnitRender_t)(AudioUnit, AudioUnitRenderActionFlags *,
                                      const AudioTimeStamp *, UInt32, UInt32, AudioBufferList *);
typedef OSStatus (*AudioUnitSetProperty_t)(AudioUnit, AudioUnitPropertyID, AudioUnitScope,
                                           AudioUnitElement, const void *, UInt32);
typedef OSStatus (*AudioQueueNewInput_t)(const AudioStreamBasicDescription *, AudioQueueInputCallback,
                                         void *, CFRunLoopRef, CFStringRef, UInt32, AudioQueueRef *);
typedef OSStatus (*AudioQueueNewInputWithDQ_t)(AudioQueueRef *, const AudioStreamBasicDescription *,
                                               UInt32, dispatch_queue_t, AudioQueueInputCallbackBlock);

static AudioUnitRender_t          orig_AudioUnitRender = NULL;
static AudioUnitSetProperty_t     orig_AudioUnitSetProperty = NULL;
static AudioQueueNewInput_t       orig_AudioQueueNewInput = NULL;
static AudioQueueNewInputWithDQ_t orig_AudioQueueNewInputWithDQ = NULL;

// --- Hook 1: AudioUnitSetProperty (captureaza rata exacta cand o seteaza jocul) ---
static OSStatus hook_AudioUnitSetProperty(AudioUnit inUnit, AudioUnitPropertyID inID,
                                          AudioUnitScope inScope, AudioUnitElement inElement,
                                          const void *inData, UInt32 inDataSize) {
    if (inID == kAudioUnitProperty_StreamFormat && inScope == kAudioUnitScope_Output &&
        inElement == 1 && inData && inDataSize >= sizeof(AudioStreamBasicDescription)) {
        const AudioStreamBasicDescription *asbd = (const AudioStreamBasicDescription *)inData;
        if (asbd->mSampleRate >= 8000.0 && asbd->mSampleRate <= 96000.0) {
            gLastMicUnit = inUnit;
            gLiveSR      = asbd->mSampleRate;
            gLiveBits    = (int)asbd->mBitsPerChannel;
            gLiveFloat   = (asbd->mFormatFlags & kAudioFormatFlagIsFloat) ? 1 : 0;
            gLiveCh      = (asbd->mChannelsPerFrame > 0) ? (int)asbd->mChannelsPerFrame : 1;
        }
    }
    return orig_AudioUnitSetProperty(inUnit, inID, inScope, inElement, inData, inDataSize);
}

// --- Hook 2: AudioUnitRender (RemoteIO / VoiceProcessingIO — Bus 1) ---
static OSStatus hook_AudioUnitRender(AudioUnit inUnit, AudioUnitRenderActionFlags *ioActionFlags,
                                     const AudioTimeStamp *inTimeStamp, UInt32 inBusNumber,
                                     UInt32 inNumberFrames, AudioBufferList *ioData) {
    OSStatus st = orig_AudioUnitRender(inUnit, ioActionFlags, inTimeStamp, inBusNumber, inNumberFrames, ioData);
    if (st != noErr || !gMasterEnable || !ioData || ioData->mNumberBuffers == 0 || inNumberFrames == 0) {
        return st;
    }
    if (inBusNumber != 1) return st;

    gHookHits++;
    gHookSrc = 1;

    if (inUnit != gLastMicUnit || (++gFmtRefreshCnt >= 100)) {
        gLastMicUnit = inUnit;
        gFmtRefreshCnt = 0;
        AudioStreamBasicDescription asbd;
        UInt32 sz = sizeof(asbd);
        if (AudioUnitGetProperty(inUnit, kAudioUnitProperty_StreamFormat,
                                 kAudioUnitScope_Output, 1, &asbd, &sz) == noErr &&
            asbd.mSampleRate >= 8000.0 && asbd.mSampleRate <= 96000.0) {
            gLiveSR    = asbd.mSampleRate;
            gLiveBits  = (int)asbd.mBitsPerChannel;
            gLiveFloat = (asbd.mFormatFlags & kAudioFormatFlagIsFloat) ? 1 : 0;
            gLiveCh    = (asbd.mChannelsPerFrame > 0) ? (int)asbd.mChannelsPerFrame : 1;
        }
    }

    double sr = gLiveSR;
    update_dsp_filters_if_needed(sr);

    BOOL isFloat = (gLiveFloat != 0);
    BOOL isInt16 = (!isFloat && gLiveBits == 16);
    if (!isFloat && !isInt16) return st;

    UInt32 nBufs = ioData->mNumberBuffers;
    AudioBuffer *b0 = &ioData->mBuffers[0];
    if (!b0->mData) return st;
    UInt32 chInB0 = (b0->mNumberChannels > 0) ? b0->mNumberChannels : 1;
    float fsr = (float)sr;

    for (UInt32 f = 0; f < inNumberFrames; f++) {
        float micIn = 0.0f;
        if (isFloat) {
            micIn = ((float *)b0->mData)[f * chInB0];
        } else {
            micIn = (float)((int16_t *)b0->mData)[f * chInB0] / 32768.0f;
        }
        float finalS = soft_limit(process_voice_sample(micIn, fsr) + fetch_music_sample(sr) + synth_sfx_sample(fsr));

        for (UInt32 bi = 0; bi < nBufs; bi++) {
            AudioBuffer *ab = &ioData->mBuffers[bi];
            if (!ab->mData) continue;
            UInt32 chs = (ab->mNumberChannels > 0) ? ab->mNumberChannels : 1;
            if (isFloat) {
                float *p = (float *)ab->mData;
                for (UInt32 c = 0; c < chs; c++) p[f * chs + c] = finalS;
            } else {
                int16_t *p = (int16_t *)ab->mData;
                int32_t iv = (int32_t)(finalS * 32767.0f);
                if (iv > 32767) iv = 32767; else if (iv < -32768) iv = -32768;
                for (UInt32 c = 0; c < chs; c++) p[f * chs + c] = (int16_t)iv;
            }
        }
    }
    return st;
}

// --- Hook 3: AudioQueueNewInput (folosit de Photon / Unity Voice) ---
typedef struct {
    AudioQueueInputCallback origCb;
    void *origUserData;
    AudioStreamBasicDescription asbd;
} AQHookCtx;

static AQHookCtx gAQPool[16];
static atomic_int gAQPoolIdx = 0;

static void danut_aq_input_cb(void *inUserData, AudioQueueRef inAQ, AudioQueueBufferRef inBuffer,
                              const AudioTimeStamp *inStartTime, UInt32 inNumPackets,
                              const AudioStreamPacketDescription *inPacketDesc) {
    AQHookCtx *ctx = (AQHookCtx *)inUserData;
    if (!ctx) return;

    if (inBuffer && inBuffer->mAudioData && inBuffer->mAudioDataByteSize > 0) {
        gHookHits++;
        gHookSrc = 2;
        UInt32 chs  = (ctx->asbd.mChannelsPerFrame > 0) ? ctx->asbd.mChannelsPerFrame : 1;
        UInt32 bits = (ctx->asbd.mBitsPerChannel > 0) ? ctx->asbd.mBitsPerChannel : 16;
        BOOL isF    = (ctx->asbd.mFormatFlags & kAudioFormatFlagIsFloat) != 0;
        UInt32 bpf  = (ctx->asbd.mBytesPerFrame > 0) ? ctx->asbd.mBytesPerFrame : (chs * (bits / 8));
        if (bpf == 0) bpf = 2;
        UInt32 frames = inBuffer->mAudioDataByteSize / bpf;
        process_interleaved_pcm(inBuffer->mAudioData, frames, chs, isF, bits, ctx->asbd.mSampleRate);
    }

    if (ctx->origCb) {
        ctx->origCb(ctx->origUserData, inAQ, inBuffer, inStartTime, inNumPackets, inPacketDesc);
    }
}

static OSStatus hook_AudioQueueNewInput(const AudioStreamBasicDescription *inFormat,
                                        AudioQueueInputCallback inCallbackProc,
                                        void *inUserData,
                                        CFRunLoopRef inCallbackRunLoop,
                                        CFStringRef inCallbackRunLoopMode,
                                        UInt32 inFlags,
                                        AudioQueueRef *outAQ) {
    if (!inFormat || !inCallbackProc || inFormat->mFormatID != kAudioFormatLinearPCM) {
        return orig_AudioQueueNewInput(inFormat, inCallbackProc, inUserData,
                                       inCallbackRunLoop, inCallbackRunLoopMode, inFlags, outAQ);
    }
    int idx = atomic_fetch_add(&gAQPoolIdx, 1) & 15;
    AQHookCtx *ctx = &gAQPool[idx];
    ctx->origCb = inCallbackProc;
    ctx->origUserData = inUserData;
    ctx->asbd = *inFormat;
    return orig_AudioQueueNewInput(inFormat, danut_aq_input_cb, ctx,
                                   inCallbackRunLoop, inCallbackRunLoopMode, inFlags, outAQ);
}

// --- Hook 4: AudioQueueNewInputWithDispatchQueue ---
static OSStatus hook_AudioQueueNewInputWithDQ(AudioQueueRef *outAQ,
                                              const AudioStreamBasicDescription *inFormat,
                                              UInt32 inFlags,
                                              dispatch_queue_t inCallbackDispatchQueue,
                                              AudioQueueInputCallbackBlock inCallbackBlock) {
    if (!inFormat || !inCallbackBlock || inFormat->mFormatID != kAudioFormatLinearPCM) {
        return orig_AudioQueueNewInputWithDQ(outAQ, inFormat, inFlags, inCallbackDispatchQueue, inCallbackBlock);
    }
    AudioStreamBasicDescription fmtCopy = *inFormat;
    AudioQueueInputCallbackBlock origCopy = [inCallbackBlock copy];
    AudioQueueInputCallbackBlock wrapped = ^(AudioQueueRef inAQ, AudioQueueBufferRef inBuffer,
                                             const AudioTimeStamp *inStartTime, UInt32 inNumPackets,
                                             const AudioStreamPacketDescription *inPacketDesc) {
        if (inBuffer && inBuffer->mAudioData && inBuffer->mAudioDataByteSize > 0) {
            gHookHits++;
            gHookSrc = 3;
            UInt32 chs  = (fmtCopy.mChannelsPerFrame > 0) ? fmtCopy.mChannelsPerFrame : 1;
            UInt32 bits = (fmtCopy.mBitsPerChannel > 0) ? fmtCopy.mBitsPerChannel : 16;
            BOOL isF    = (fmtCopy.mFormatFlags & kAudioFormatFlagIsFloat) != 0;
            UInt32 bpf  = (fmtCopy.mBytesPerFrame > 0) ? fmtCopy.mBytesPerFrame : (chs * (bits / 8));
            if (bpf == 0) bpf = 2;
            UInt32 frames = inBuffer->mAudioDataByteSize / bpf;
            process_interleaved_pcm(inBuffer->mAudioData, frames, chs, isF, bits, fmtCopy.mSampleRate);
        }
        origCopy(inAQ, inBuffer, inStartTime, inNumPackets, inPacketDesc);
    };
    return orig_AudioQueueNewInputWithDQ(outAQ, inFormat, inFlags, inCallbackDispatchQueue, wrapped);
}

static DanutRebind gRebinds[4];
static void on_dyld_image_added(const struct mach_header *mh, intptr_t slide) {
    rebind_image_safe(mh, slide, gRebinds, 4);
}

// ============================================================
//  5. LOCAL MONITOR (PORNESTE DOAR CAND DAI PLAY LA MUZICA)
// ============================================================

static AudioQueueRef gMonQueue = NULL;
static AudioQueueBufferRef gMonBufs[3];
static double gMonCursor = 0.0;
static Biquad gMonHPF, gMonBass;
static float gMonLastBass = -1.0f;

static void monitor_aq_callback(void *inUserData, AudioQueueRef inAQ, AudioQueueBufferRef inBuf) {
    int16_t *dst = (int16_t *)inBuf->mAudioData;
    UInt32 frames = inBuf->mAudioDataBytesCapacity / sizeof(int16_t);
    memset(dst, 0, inBuf->mAudioDataBytesCapacity);

    if (gLocalMonitor && gMusicPlaying) {
        float b = gBassLevel;
        if (fabsf(b - gMonLastBass) > 0.01f) {
            bq_set_hpf(&gMonHPF, 44100.0f, 38.0f, 0.707f);
            bq_set_lowshelf(&gMonBass, 44100.0f, 95.0f, b * 13.5f);
            gMonLastBass = b;
        }
        int expected = 0;
        if (atomic_compare_exchange_strong(&gSongBusy, &expected, 1)) {
            float *pcm = gSongPCM;
            uint32_t total = gSongFrames;
            if (pcm && total > 2) {
                if (gHookHits > 0 && fabs(gMonCursor - gMusicCursor) > (gSongSR * 0.25)) {
                    gMonCursor = gMusicCursor;
                }
                double step = (gSongSR / 44100.0) * (double)gMusicSpeed;
                float vol = gMonitorVol * gMusicVol;
                for (UInt32 i = 0; i < frames; i++) {
                    if (gMonCursor >= (double)(total - 1)) {
                        if (gMusicLoop) gMonCursor = fmod(gMonCursor, (double)(total - 1));
                        else break;
                    }
                    uint32_t i0 = (uint32_t)gMonCursor;
                    uint32_t i1 = (i0 + 1 < total) ? (i0 + 1) : i0;
                    float frac = (float)(gMonCursor - (double)i0);
                    float s = pcm[i0] + frac * (pcm[i1] - pcm[i0]);
                    s = bq_step(&gMonHPF, s);
                    if (b > 0.01f) s = bq_step(&gMonBass, s) / (1.0f + b * 0.55f);
                    s = soft_limit(s * vol);
                    dst[i] = (int16_t)(s * 32767.0f);
                    gMonCursor += step;
                }
            }
            atomic_store(&gSongBusy, 0);
        }
    }
    inBuf->mAudioDataByteSize = frames * sizeof(int16_t);
    AudioQueueEnqueueBuffer(inAQ, inBuf, 0, NULL);
}

static void ensure_local_monitor_started(void) {
    if (gMonQueue) return;
    AudioStreamBasicDescription fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.mSampleRate = 44100.0;
    fmt.mFormatID = kAudioFormatLinearPCM;
    fmt.mFormatFlags = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked;
    fmt.mFramesPerPacket = 1;
    fmt.mChannelsPerFrame = 1;
    fmt.mBitsPerChannel = 16;
    fmt.mBytesPerFrame = 2;
    fmt.mBytesPerPacket = 2;

    if (AudioQueueNewOutput(&fmt, monitor_aq_callback, NULL, NULL, NULL, 0, &gMonQueue) == noErr) {
        for (int i = 0; i < 3; i++) {
            AudioQueueAllocateBuffer(gMonQueue, 2048 * sizeof(int16_t), &gMonBufs[i]);
            monitor_aq_callback(NULL, gMonQueue, gMonBufs[i]);
        }
        AudioQueueStart(gMonQueue, NULL);
    }
}

// ============================================================
//  6. LED NEON & UI CONTROLLER (MENIU DANUTXX VIP v8.1)
// ============================================================

static void apply_led_theme(CALayer *layer, int th, CGFloat rad) {
    [layer removeAnimationForKey:@"mbB"];
    [layer removeAnimationForKey:@"mbG"];
    layer.borderWidth = 1.6;
    layer.shadowOffset = CGSizeZero;
    layer.shadowOpacity = 0.95;
    layer.shadowRadius = rad;

    UIColor *c1, *c2;
    if (th == 1)      { c1 = [UIColor colorWithRed:0.85 green:0.08 blue:0.20 alpha:1]; c2 = [UIColor colorWithRed:1.00 green:0.32 blue:0.42 alpha:1]; }
    else if (th == 2) { c1 = [UIColor colorWithRed:0.05 green:0.65 blue:0.95 alpha:1]; c2 = [UIColor colorWithRed:0.35 green:0.95 blue:1.00 alpha:1]; }
    else if (th == 3) { c1 = [UIColor colorWithRed:0.88 green:0.65 blue:0.12 alpha:1]; c2 = [UIColor colorWithRed:1.00 green:0.88 blue:0.40 alpha:1]; }
    else              { c1 = [UIColor colorWithRed:0.55 green:0.10 blue:0.96 alpha:1]; c2 = [UIColor colorWithRed:0.93 green:0.32 blue:1.00 alpha:1]; }

    layer.borderColor = c1.CGColor;
    layer.shadowColor = c2.CGColor;

    CABasicAnimation *ba = [CABasicAnimation animationWithKeyPath:@"borderColor"];
    ba.fromValue = (__bridge id)c1.CGColor; ba.toValue = (__bridge id)c2.CGColor;
    ba.duration = 1.25; ba.autoreverses = YES; ba.repeatCount = HUGE_VALF; ba.removedOnCompletion = NO;
    [layer addAnimation:ba forKey:@"mbB"];

    CABasicAnimation *ga = [CABasicAnimation animationWithKeyPath:@"shadowRadius"];
    ga.fromValue = @(rad * 0.45); ga.toValue = @(rad * 1.25);
    ga.duration = 1.25; ga.autoreverses = YES; ga.repeatCount = HUGE_VALF; ga.removedOnCompletion = NO;
    [layer addAnimation:ga forKey:@"mbG"];
}

static UIColor *theme_acc(int th) {
    if (th == 1) return [UIColor colorWithRed:1.00 green:0.25 blue:0.38 alpha:1];
    if (th == 2) return [UIColor colorWithRed:0.20 green:0.88 blue:1.00 alpha:1];
    if (th == 3) return [UIColor colorWithRed:1.00 green:0.80 blue:0.25 alpha:1];
    return [UIColor colorWithRed:0.74 green:0.28 blue:1.00 alpha:1];
}

@interface MicBoostVIPMenu : NSObject <UIDocumentPickerDelegate>
@property (nonatomic, assign) int themeIdx, activeTab;
@property (nonatomic, strong) UIButton *floatBar;
@property (nonatomic, strong) UIView *panel;
@property (nonatomic, strong) UILabel *creditLbl;
@property (nonatomic, strong) CAGradientLayer *ledLine;
@property (nonatomic, strong) NSMutableArray<UIButton *> *tabBtns, *voiceBtns, *themeBtns;
@property (nonatomic, strong) NSMutableArray<UIScrollView *> *tabScrolls;

@property (nonatomic, strong) UILabel *songTitleLbl, *songInfoLbl, *musVolLbl, *musSpeedLbl, *bassLbl;
@property (nonatomic, strong) UIButton *playBtn;
@property (nonatomic, strong) UISlider *musVolSlider, *musSpeedSlider, *bassSlider;
@property (nonatomic, strong) UISwitch *muteMicSw, *monitorSw;
@property (nonatomic, strong) UIView *playlistBox;
@property (nonatomic, strong) NSArray<NSString *> *savedFiles;

@property (nonatomic, strong) UILabel *micGainLbl, *diagLbl;
@property (nonatomic, strong) UISlider *micGainSlider;
@property (nonatomic, strong) UISwitch *masterSw, *bassMicSw, *gateSw;
@property (nonatomic, strong) NSTimer *diagTimer;
@end

@implementation MicBoostVIPMenu

+ (instancetype)shared {
    static MicBoostVIPMenu *inst = nil;
    static dispatch_once_t t;
    dispatch_once(&t, ^{ inst = [[MicBoostVIPMenu alloc] init]; });
    return inst;
}

- (instancetype)init {
    if ((self = [super init])) {
        self.themeIdx = 0; self.activeTab = 0;
        self.tabBtns = [NSMutableArray array]; self.tabScrolls = [NSMutableArray array];
        self.voiceBtns = [NSMutableArray array]; self.themeBtns = [NSMutableArray array];
        self.savedFiles = @[];
        NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
        if ([ud objectForKey:@"MB8_Th"]) self.themeIdx = (int)[ud integerForKey:@"MB8_Th"];
    }
    return self;
}

- (NSString *)musicFolder {
    NSString *docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
    NSString *dir = [docs stringByAppendingPathComponent:@"DanutxxMusic"];
    [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
    return dir;
}

- (UIWindow *)activeWindow {
    for (UIScene *s in [UIApplication sharedApplication].connectedScenes) {
        if ([s isKindOfClass:[UIWindowScene class]]) {
            UIWindowScene *ws = (UIWindowScene *)s;
            for (UIWindow *w in ws.windows) if (w.isKeyWindow) return w;
            if (ws.windows.firstObject) return ws.windows.firstObject;
        }
    }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    return [UIApplication sharedApplication].keyWindow;
#pragma clang diagnostic pop
}

- (UIViewController *)topViewController {
    UIViewController *vc = [self activeWindow].rootViewController;
    while (vc.presentedViewController) vc = vc.presentedViewController;
    return vc;
}

- (UILabel *)lbl:(CGRect)f t:(NSString *)t sz:(CGFloat)sz b:(BOOL)b c:(UIColor *)c {
    UILabel *l = [[UILabel alloc] initWithFrame:f];
    l.text = t; l.textColor = c;
    l.font = b ? [UIFont boldSystemFontOfSize:sz] : [UIFont systemFontOfSize:sz];
    return l;
}

- (UIButton *)mkBtn:(CGRect)f t:(NSString *)t sel:(SEL)sel bg:(UIColor *)bg {
    UIButton *b = [UIButton buttonWithType:UIButtonTypeCustom];
    b.frame = f; b.backgroundColor = bg; b.layer.cornerRadius = 7;
    b.layer.borderWidth = 1.0; b.layer.borderColor = [UIColor colorWithWhite:1 alpha:0.18].CGColor;
    [b setTitle:t forState:UIControlStateNormal]; [b setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    b.titleLabel.font = [UIFont boldSystemFontOfSize:10.0];
    [b addTarget:self action:sel forControlEvents:UIControlEventTouchUpInside];
    return b;
}

- (void)attachToWindow {
    UIWindow *win = [self activeWindow];
    if (!win) return;

    if (!self.floatBar) {
        self.floatBar = [UIButton buttonWithType:UIButtonTypeCustom];
        self.floatBar.frame = CGRectMake(14, 62, 78, 23);
        self.floatBar.layer.cornerRadius = 11.5;
        self.floatBar.backgroundColor = [UIColor colorWithRed:0.06 green:0.03 blue:0.11 alpha:0.93];
        self.floatBar.titleLabel.font = [UIFont boldSystemFontOfSize:10.5];
        [self.floatBar setTitle:@"danutxx" forState:UIControlStateNormal];
        [self.floatBar setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
        [self.floatBar addTarget:self action:@selector(togglePanel) forControlEvents:UIControlEventTouchUpInside];
        [self.floatBar addGestureRecognizer:[[UIPanGestureRecognizer alloc] initWithTarget:self action:@selector(handlePan:)]];

        CGFloat pW = 296.0, pH = 310.0;
        self.panel = [[UIView alloc] initWithFrame:CGRectMake(0, 0, pW, pH)];
        self.panel.backgroundColor = [UIColor colorWithRed:0.05 green:0.03 blue:0.09 alpha:0.96];
        self.panel.layer.cornerRadius = 15; self.panel.hidden = YES;

        UIView *inner = [[UIView alloc] initWithFrame:self.panel.bounds];
        inner.layer.cornerRadius = 15; inner.clipsToBounds = YES; [self.panel addSubview:inner];

        [inner addSubview:[self lbl:CGRectMake(12, 7, 110, 16) t:@"DANUTXX" sz:13.5 b:YES c:[UIColor whiteColor]]];
        UILabel *bdg = [self lbl:CGRectMake(83, 8, 66, 14) t:@"AUDIO v8.1" sz:8.6 b:YES c:[UIColor blackColor]];
        bdg.textAlignment = NSTextAlignmentCenter; bdg.layer.cornerRadius = 4; bdg.clipsToBounds = YES; bdg.tag = 9001;
        [inner addSubview:bdg];

        self.creditLbl = [self lbl:CGRectMake(12, 23, 240, 13) t:@"made by danutxx • 18 Voci • Clean Bass" sz:9.0 b:YES c:[UIColor whiteColor]];
        [inner addSubview:self.creditLbl];

        UIButton *xBtn = [UIButton buttonWithType:UIButtonTypeSystem];
        xBtn.frame = CGRectMake(pW - 34, 6, 28, 28);
        [xBtn setTitle:@"✕" forState:UIControlStateNormal]; [xBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
        xBtn.titleLabel.font = [UIFont boldSystemFontOfSize:14];
        [xBtn addTarget:self action:@selector(togglePanel) forControlEvents:UIControlEventTouchUpInside];
        [inner addSubview:xBtn];

        self.ledLine = [CAGradientLayer layer];
        self.ledLine.frame = CGRectMake(0, 39, pW, 1.5);
        self.ledLine.startPoint = CGPointMake(0, 0.5); self.ledLine.endPoint = CGPointMake(1, 0.5);
        [inner.layer addSublayer:self.ledLine];

        NSArray *tN = @[@"VOCI (18)", @"MUZICA", @"FX", @"EQ / VIP"];
        CGFloat tW = (pW - 16.0 - 12.0) / 4.0;
        for (int i = 0; i < 4; i++) {
            UIButton *tb = [UIButton buttonWithType:UIButtonTypeCustom];
            tb.frame = CGRectMake(8.0 + i * (tW + 4.0), 44, tW, 24);
            tb.layer.cornerRadius = 6.5; tb.layer.borderWidth = 1; tb.tag = i;
            [tb setTitle:tN[i] forState:UIControlStateNormal]; [tb setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
            tb.titleLabel.font = [UIFont boldSystemFontOfSize:9.5];
            [tb addTarget:self action:@selector(tabTapped:) forControlEvents:UIControlEventTouchUpInside];
            [inner addSubview:tb]; [self.tabBtns addObject:tb];
        }

        CGRect scR = CGRectMake(0, 72, pW, pH - 72);
        for (int i = 0; i < 4; i++) {
            UIScrollView *sv = [[UIScrollView alloc] initWithFrame:scR];
            sv.showsVerticalScrollIndicator = YES; sv.indicatorStyle = UIScrollViewIndicatorStyleWhite;
            sv.alwaysBounceVertical = YES; sv.delaysContentTouches = NO; sv.hidden = (i != 0);
            [inner addSubview:sv]; [self.tabScrolls addObject:sv];
        }

        CGFloat pad = 10.0, fullW = pW - pad * 2;

        // ==================== TAB 0: 18 VOCI ====================
        UIScrollView *sV = self.tabScrolls[0]; CGFloat y = 6.0;
        CGFloat vGap = 5.0, vW = (fullW - vGap * 2) / 3.0;
        for (int i = 0; i < VOICE_COUNT; i++) {
            UIButton *vb = [self mkBtn:CGRectMake(pad + (i % 3) * (vW + vGap), y + (i / 3) * 31.0, vW, 26)
                                     t:[NSString stringWithUTF8String:kVoiceNames[i]]
                                   sel:@selector(voiceTapped:)
                                    bg:[UIColor colorWithWhite:1 alpha:0.08]];
            vb.tag = i; vb.titleLabel.font = [UIFont boldSystemFontOfSize:9.6];
            [sV addSubview:vb]; [self.voiceBtns addObject:vb];
        }
        sV.contentSize = CGSizeMake(pW, y + ((VOICE_COUNT + 2) / 3) * 31.0 + 12.0);

        // ==================== TAB 1: MUZICA + CLEAN BASS ====================
        UIScrollView *sM = self.tabScrolls[1]; y = 6.0;

        UIView *mCard = [[UIView alloc] initWithFrame:CGRectMake(pad, y, fullW, 44)];
        mCard.backgroundColor = [UIColor colorWithWhite:1 alpha:0.06];
        mCard.layer.cornerRadius = 8; mCard.layer.borderWidth = 1; mCard.layer.borderColor = [UIColor colorWithWhite:1 alpha:0.15].CGColor;
        [sM addSubview:mCard];
        self.songTitleLbl = [self lbl:CGRectMake(8, 4, fullW - 16, 16) t:@"Nicio melodie incarcata" sz:10.5 b:YES c:[UIColor whiteColor]];
        self.songInfoLbl  = [self lbl:CGRectMake(8, 22, fullW - 16, 15) t:@"Apasa 'Alege MP3' din Fisiere" sz:9.0 b:NO c:[UIColor lightGrayColor]];
        [mCard addSubview:self.songTitleLbl]; [mCard addSubview:self.songInfoLbl];
        y += 50.0;

        UIButton *pickBtn = [self mkBtn:CGRectMake(pad, y, (fullW - 8) * 0.44, 28) t:@"📂 Alege MP3" sel:@selector(pickSongTapped) bg:[UIColor colorWithRed:0.55 green:0.12 blue:0.95 alpha:0.55]];
        self.playBtn = [self mkBtn:CGRectMake(pad + (fullW - 8) * 0.44 + 4, y, (fullW - 8) * 0.32, 28) t:@"▶ PLAY" sel:@selector(playPauseTapped) bg:[UIColor colorWithRed:0.12 green:0.75 blue:0.40 alpha:0.55]];
        UIButton *stopBtn = [self mkBtn:CGRectMake(pad + (fullW - 8) * 0.76 + 8, y, (fullW - 8) * 0.24, 28) t:@"■ STOP" sel:@selector(stopSongTapped) bg:[UIColor colorWithRed:0.85 green:0.16 blue:0.30 alpha:0.45]];
        [sM addSubview:pickBtn]; [sM addSubview:self.playBtn]; [sM addSubview:stopBtn];
        y += 34.0;

        self.musVolLbl = [self lbl:CGRectMake(pad, y, fullW, 14) t:@"Volum Muzica: 72%" sz:9.8 b:YES c:[UIColor whiteColor]]; [sM addSubview:self.musVolLbl]; y += 15.0;
        self.musVolSlider = [[UISlider alloc] initWithFrame:CGRectMake(pad, y, fullW, 22)];
        self.musVolSlider.minimumValue = 0.0f; self.musVolSlider.maximumValue = 1.4f; self.musVolSlider.value = gMusicVol;
        [self.musVolSlider addTarget:self action:@selector(musVolChanged:) forControlEvents:UIControlEventValueChanged];
        [sM addSubview:self.musVolSlider]; y += 26.0;

        self.musSpeedLbl = [self lbl:CGRectMake(pad, y, 185, 14) t:@"Viteza: 1.00x (Normal)" sz:9.8 b:YES c:[UIColor whiteColor]]; [sM addSubview:self.musSpeedLbl];
        UIButton *rstSpd = [self mkBtn:CGRectMake(pad + fullW - 56, y - 2, 56, 18) t:@"1.00x" sel:@selector(resetSpeedTapped) bg:[UIColor colorWithWhite:1 alpha:0.12]];
        rstSpd.titleLabel.font = [UIFont boldSystemFontOfSize:8.8]; [sM addSubview:rstSpd]; y += 16.0;
        self.musSpeedSlider = [[UISlider alloc] initWithFrame:CGRectMake(pad, y, fullW, 22)];
        self.musSpeedSlider.minimumValue = 0.65f; self.musSpeedSlider.maximumValue = 1.45f; self.musSpeedSlider.value = 1.00f;
        [self.musSpeedSlider addTarget:self action:@selector(musSpeedChanged:) forControlEvents:UIControlEventValueChanged];
        [sM addSubview:self.musSpeedSlider]; y += 26.0;

        self.bassLbl = [self lbl:CGRectMake(pad, y, fullW, 14) t:@"Clean Bass Boost: 0% (Fara clipping)" sz:9.8 b:YES c:[UIColor colorWithRed:0.65 green:0.90 blue:1 alpha:1]]; [sM addSubview:self.bassLbl]; y += 15.0;
        self.bassSlider = [[UISlider alloc] initWithFrame:CGRectMake(pad, y, fullW, 22)];
        self.bassSlider.minimumValue = 0.0f; self.bassSlider.maximumValue = 1.0f; self.bassSlider.value = 0.0f;
        [self.bassSlider addTarget:self action:@selector(bassChanged:) forControlEvents:UIControlEventValueChanged];
        [sM addSubview:self.bassSlider]; y += 28.0;

        [sM addSubview:[self lbl:CGRectMake(pad, y, 195, 22) t:@"Doar Muzica (Opreste vocea mea)" sz:10.0 b:YES c:[UIColor whiteColor]]];
        self.muteMicSw = [[UISwitch alloc] initWithFrame:CGRectMake(pW - 56, y - 3, 0, 0)];
        self.muteMicSw.transform = CGAffineTransformMakeScale(0.68, 0.68);
        [self.muteMicSw addTarget:self action:@selector(muteMicChanged:) forControlEvents:UIControlEventValueChanged];
        [sM addSubview:self.muteMicSw]; y += 28.0;

        [sM addSubview:[self lbl:CGRectMake(pad, y, 195, 22) t:@"Auzi si tu muzica in casti/boxa" sz:10.0 b:YES c:[UIColor whiteColor]]];
        self.monitorSw = [[UISwitch alloc] initWithFrame:CGRectMake(pW - 56, y - 3, 0, 0)];
        self.monitorSw.transform = CGAffineTransformMakeScale(0.68, 0.68); self.monitorSw.on = YES;
        [self.monitorSw addTarget:self action:@selector(monitorChanged:) forControlEvents:UIControlEventValueChanged];
        [sM addSubview:self.monitorSw]; y += 30.0;

        [sM addSubview:[self lbl:CGRectMake(pad, y, fullW, 13) t:@"MELODII SALVATE (TAP PT PLAY):" sz:8.8 b:YES c:[UIColor lightGrayColor]]];
        y += 15.0;
        self.playlistBox = [[UIView alloc] initWithFrame:CGRectMake(pad, y, fullW, 120)];
        [sM addSubview:self.playlistBox];
        sM.contentSize = CGSizeMake(pW, y + 130.0);

        // ==================== TAB 2: SOUNDBOARD FX ====================
        UIScrollView *sF = self.tabScrolls[2]; y = 8.0;
        NSArray *fxN = @[@"🚨 Sirena Politie", @"📣 Airhorn", @"🚛 Claxon Tir", @"🤬 Bip Cenzura", @"💥 Vine Boom", @"🔫 Laser Pew"];
        CGFloat fW = (fullW - 6.0) / 2.0;
        for (int i = 0; i < 6; i++) {
            UIButton *fb = [self mkBtn:CGRectMake(pad + (i % 2) * (fW + 6.0), y + (i / 2) * 38.0, fW, 32)
                                     t:fxN[i] sel:@selector(sfxTapped:) bg:[UIColor colorWithWhite:1 alpha:0.09]];
            fb.tag = i + 1; [sF addSubview:fb];
        }
        y += 120.0;
        [sF addSubview:[self mkBtn:CGRectMake(pad, y, fullW, 28) t:@"■ Opreste Efect" sel:@selector(sfxStopTapped) bg:[UIColor colorWithRed:0.85 green:0.15 blue:0.30 alpha:0.45]]];
        sF.contentSize = CGSizeMake(pW, y + 40.0);

        // ==================== TAB 3: EQ / VIP ====================
        UIScrollView *sE = self.tabScrolls[3]; y = 6.0;

        [sE addSubview:[self lbl:CGRectMake(pad, y, 195, 22) t:@"MicBoost ACTIV (Master)" sz:10.5 b:YES c:[UIColor whiteColor]]];
        self.masterSw = [[UISwitch alloc] initWithFrame:CGRectMake(pW - 56, y - 3, 0, 0)];
        self.masterSw.transform = CGAffineTransformMakeScale(0.68, 0.68); self.masterSw.on = YES;
        [self.masterSw addTarget:self action:@selector(masterChanged:) forControlEvents:UIControlEventValueChanged];
        [sE addSubview:self.masterSw]; y += 28.0;

        self.micGainLbl = [self lbl:CGRectMake(pad, y, fullW, 14) t:@"Volum Voce (Mic Gain): 115%" sz:9.8 b:YES c:[UIColor whiteColor]]; [sE addSubview:self.micGainLbl]; y += 15.0;
        self.micGainSlider = [[UISlider alloc] initWithFrame:CGRectMake(pad, y, fullW, 22)];
        self.micGainSlider.minimumValue = 0.2f; self.micGainSlider.maximumValue = 2.8f; self.micGainSlider.value = gMicGain;
        [self.micGainSlider addTarget:self action:@selector(micGainChanged:) forControlEvents:UIControlEventValueChanged];
        [sE addSubview:self.micGainSlider]; y += 28.0;

        [sE addSubview:[self lbl:CGRectMake(pad, y, 195, 22) t:@"Bass Boost si pe Voce" sz:10.0 b:YES c:[UIColor whiteColor]]];
        self.bassMicSw = [[UISwitch alloc] initWithFrame:CGRectMake(pW - 56, y - 3, 0, 0)];
        self.bassMicSw.transform = CGAffineTransformMakeScale(0.68, 0.68); self.bassMicSw.on = NO;
        [self.bassMicSw addTarget:self action:@selector(bassMicChanged:) forControlEvents:UIControlEventValueChanged];
        [sE addSubview:self.bassMicSw]; y += 28.0;

        [sE addSubview:[self lbl:CGRectMake(pad, y, 195, 22) t:@"Noise Gate (Anti-Zgomot Lin)" sz:10.0 b:YES c:[UIColor whiteColor]]];
        self.gateSw = [[UISwitch alloc] initWithFrame:CGRectMake(pW - 56, y - 3, 0, 0)];
        self.gateSw.transform = CGAffineTransformMakeScale(0.68, 0.68); self.gateSw.on = NO;
        [self.gateSw addTarget:self action:@selector(gateChanged:) forControlEvents:UIControlEventValueChanged];
        [sE addSubview:self.gateSw]; y += 30.0;

        NSArray *thN = @[@"Mov VIP", @"Rosu", @"Cyan", @"Auriu"];
        CGFloat thW = (fullW - 12.0) / 4.0;
        for (int i = 0; i < 4; i++) {
            UIButton *tb = [self mkBtn:CGRectMake(pad + i * (thW + 4.0), y, thW, 24) t:thN[i] sel:@selector(themeTapped:) bg:[UIColor colorWithWhite:1 alpha:0.08]];
            tb.tag = i; tb.titleLabel.font = [UIFont boldSystemFontOfSize:9.2];
            [sE addSubview:tb]; [self.themeBtns addObject:tb];
        }
        y += 32.0;

        self.diagLbl = [self lbl:CGRectMake(pad, y, fullW, 28) t:@"Mic Hook: Astept intrarea pe harta..." sz:9.0 b:YES c:[UIColor lightGrayColor]];
        self.diagLbl.numberOfLines = 2;
        [sE addSubview:self.diagLbl];
        y += 34.0;
        sE.contentSize = CGSizeMake(pW, y);

        [self reloadPlaylistUI];
        [self applyThemeVisuals];

        if (!self.diagTimer) {
            self.diagTimer = [NSTimer scheduledTimerWithTimeInterval:1.2 target:self selector:@selector(updateDiag) userInfo:nil repeats:YES];
        }
    }

    if (self.floatBar.superview != win) {
        [win addSubview:self.floatBar];
        [win addSubview:self.panel];
    }
    [win bringSubviewToFront:self.floatBar];
    [win bringSubviewToFront:self.panel];
}

- (void)updateDiag {
    if (gHookHits > 0) {
        NSString *src = (gHookSrc == 1) ? @"AU" : ((gHookSrc == 2) ? @"AQ" : @"AQ-DQ");
        self.diagLbl.text = [NSString stringWithFormat:@"✅ MIC (%@): %.0f Hz • %d-bit %@ (%dch)\nResampling: %.0f Hz -> %.0f Hz",
                             src, gLiveSR, gLiveBits, gLiveFloat ? @"Float" : @"Int", gLiveCh, gSongSR, gLiveSR];
        self.diagLbl.textColor = [UIColor colorWithRed:0.30 green:1.0 blue:0.55 alpha:1];
    } else {
        self.diagLbl.text = @"⏳ Intra pe o harta cu microfonul pornit ca sa se lege hook-ul.";
        self.diagLbl.textColor = [UIColor systemYellowColor];
    }
}

// ============================================================
//  7. SONG LOADER (SECURITY SCOPED + NORMALIZARE + SALVARE)
// ============================================================

- (void)reloadPlaylistUI {
    for (UIView *v in self.playlistBox.subviews) [v removeFromSuperview];
    NSString *dir = [self musicFolder];
    NSArray<NSString *> *files = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:dir error:nil] ?: @[];
    NSMutableArray<NSString *> *audioFiles = [NSMutableArray array];
    for (NSString *f in files) {
        NSString *ext = [[f pathExtension] lowercaseString];
        if ([@[@"mp3", @"m4a", @"wav", @"aac", @"caf", @"flac"] containsObject:ext]) {
            [audioFiles addObject:f];
        }
    }
    self.savedFiles = audioFiles;

    CGFloat w = self.playlistBox.bounds.size.width;
    CGFloat py = 0.0;
    if (audioFiles.count == 0) {
        [self.playlistBox addSubview:[self lbl:CGRectMake(0, 4, w, 18) t:@"(Inca nu ai melodii salvate)" sz:9.2 b:NO c:[UIColor grayColor]]];
        py = 24.0;
    } else {
        for (NSUInteger i = 0; i < audioFiles.count; i++) {
            UIButton *b = [self mkBtn:CGRectMake(0, py, w - 30, 24) t:audioFiles[i] sel:@selector(savedSongTapped:) bg:[UIColor colorWithWhite:1 alpha:0.08]];
            b.tag = (NSInteger)i; b.contentHorizontalAlignment = UIControlContentHorizontalAlignmentLeft;
            b.contentEdgeInsets = UIEdgeInsetsMake(0, 8, 0, 6);
            b.titleLabel.font = [UIFont boldSystemFontOfSize:9.3];
            b.titleLabel.lineBreakMode = NSLineBreakByTruncatingTail;
            [self.playlistBox addSubview:b];

            UIButton *del = [self mkBtn:CGRectMake(w - 26, py, 26, 24) t:@"✕" sel:@selector(deleteSongTapped:) bg:[UIColor colorWithRed:0.85 green:0.15 blue:0.30 alpha:0.35]];
            del.tag = (NSInteger)i;
            [self.playlistBox addSubview:del];
            py += 28.0;
        }
    }
    CGRect pf = self.playlistBox.frame; pf.size.height = fmax(30.0, py); self.playlistBox.frame = pf;
    UIScrollView *sM = self.tabScrolls[1];
    sM.contentSize = CGSizeMake(sM.bounds.size.width, pf.origin.y + pf.size.height + 16.0);
}

- (void)loadSongFromURL:(NSURL *)url {
    self.songTitleLbl.text = @"Se incarca si se normalizeaza...";
    self.songInfoLbl.text = url.lastPathComponent ?: @"Audio";

    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        AVAudioFile *file = [[AVAudioFile alloc] initForReading:url error:&err];
        if (!file || err) {
            dispatch_async(dispatch_get_main_queue(), ^{
                self.songTitleLbl.text = @"Eroare citire fisier audio!";
                self.songInfoLbl.text = err.localizedDescription ?: @"Format nesuportat";
            });
            return;
        }

        double sr = file.processingFormat.sampleRate;
        if (sr < 8000.0) sr = 44100.0;
        AVAudioFrameCount maxFrames = (AVAudioFrameCount)file.length;
        if (maxFrames > (AVAudioFrameCount)(sr * 420.0)) maxFrames = (AVAudioFrameCount)(sr * 420.0);

        float *mono = (float *)calloc(maxFrames + 4, sizeof(float));
        if (!mono) return;

        AVAudioPCMBuffer *chunk = [[AVAudioPCMBuffer alloc] initWithPCMFormat:file.processingFormat frameCapacity:8192];
        uint32_t written = 0;
        float peak = 0.001f;

        while (written < maxFrames) {
            AVAudioFrameCount toRead = (maxFrames - written > 8192) ? 8192 : (maxFrames - written);
            chunk.frameLength = 0;
            NSError *rErr = nil;
            if (![file readIntoBuffer:chunk frameCount:toRead error:&rErr] || chunk.frameLength == 0) break;

            AVAudioChannelCount chs = file.processingFormat.channelCount;
            float *c0 = chunk.floatChannelData ? chunk.floatChannelData[0] : NULL;
            float *c1 = (chunk.floatChannelData && chs > 1) ? chunk.floatChannelData[1] : NULL;
            if (!c0) break;

            for (AVAudioFrameCount i = 0; i < chunk.frameLength && written < maxFrames; i++) {
                float s = c1 ? ((c0[i] + c1[i]) * 0.5f) : c0[i];
                float a = fabsf(s); if (a > peak) peak = a;
                mono[written++] = s;
            }
        }

        float norm = 0.85f / peak;
        for (uint32_t i = 0; i < written; i++) mono[i] *= norm;

        int exp = 0;
        while (!atomic_compare_exchange_weak(&gSongBusy, &exp, 1)) { exp = 0; }
        float *old = gSongPCM;
        gSongPCM = mono;
        gSongFrames = written;
        gSongSR = sr;
        gMusicCursor = 0.0;
        gMonCursor = 0.0;
        gMusicPlaying = 1;
        atomic_store(&gSongBusy, 0);
        if (old) free(old);

        int secs = (int)((double)written / sr);
        NSString *fname = url.lastPathComponent ?: @"Melodie";
        dispatch_async(dispatch_get_main_queue(), ^{
            if (gLocalMonitor) ensure_local_monitor_started();
            self.songTitleLbl.text = [NSString stringWithFormat:@"🎵 %@", fname];
            self.songInfoLbl.text  = [NSString stringWithFormat:@"%d:%02d • %.0f Hz → Auto-Sync %.0f Hz", secs / 60, secs % 60, sr, gLiveSR];
            [self.playBtn setTitle:@"⏸ PAUSE" forState:UIControlStateNormal];
        });
    });
}

- (void)pickSongTapped {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    UIDocumentPickerViewController *dp = [[UIDocumentPickerViewController alloc] initWithDocumentTypes:@[@"public.audio", @"public.mp3", @"public.mpeg-4-audio"]
                                                                                                inMode:UIDocumentPickerModeImport];
#pragma clang diagnostic pop
    dp.delegate = self;
    dp.allowsMultipleSelection = NO;
    UIViewController *vc = [self topViewController];
    if (vc) [vc presentViewController:dp animated:YES completion:nil];
}

- (void)documentPicker:(UIDocumentPickerViewController *)controller didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
    NSURL *src = urls.firstObject;
    if (!src) return;
    BOOL scoped = [src startAccessingSecurityScopedResource];
    NSString *dstPath = [[self musicFolder] stringByAppendingPathComponent:(src.lastPathComponent ?: @"song.mp3")];
    NSURL *dst = [NSURL fileURLWithPath:dstPath];
    [[NSFileManager defaultManager] removeItemAtURL:dst error:nil];
    BOOL copied = [[NSFileManager defaultManager] copyItemAtURL:src toURL:dst error:nil];
    if (scoped) [src stopAccessingSecurityScopedResource];
    [self reloadPlaylistUI];
    [self loadSongFromURL:(copied ? dst : src)];
}

- (void)savedSongTapped:(UIButton *)b {
    NSInteger idx = b.tag;
    if (idx < 0 || idx >= (NSInteger)self.savedFiles.count) return;
    NSURL *u = [NSURL fileURLWithPath:[[self musicFolder] stringByAppendingPathComponent:self.savedFiles[idx]]];
    [self loadSongFromURL:u];
}

- (void)deleteSongTapped:(UIButton *)b {
    NSInteger idx = b.tag;
    if (idx < 0 || idx >= (NSInteger)self.savedFiles.count) return;
    NSString *p = [[self musicFolder] stringByAppendingPathComponent:self.savedFiles[idx]];
    [[NSFileManager defaultManager] removeItemAtPath:p error:nil];
    [self reloadPlaylistUI];
}

// ============================================================
//  8. ACTIONS & NAVIGATION
// ============================================================

- (void)voiceTapped:(UIButton *)b { gVoiceIdx = (int)b.tag; [self applyThemeVisuals]; }

- (void)playPauseTapped {
    if (!gSongPCM || gSongFrames == 0) { [self pickSongTapped]; return; }
    gMusicPlaying = !gMusicPlaying;
    if (gMusicPlaying && gLocalMonitor) ensure_local_monitor_started();
    [self.playBtn setTitle:(gMusicPlaying ? @"⏸ PAUSE" : @"▶ PLAY") forState:UIControlStateNormal];
}

- (void)stopSongTapped {
    gMusicPlaying = 0; gMusicCursor = 0.0; gMonCursor = 0.0;
    [self.playBtn setTitle:@"▶ PLAY" forState:UIControlStateNormal];
}

- (void)musVolChanged:(UISlider *)s {
    gMusicVol = s.value;
    self.musVolLbl.text = [NSString stringWithFormat:@"Volum Muzica: %.0f%%", s.value * 100.0f];
}

- (void)musSpeedChanged:(UISlider *)s {
    gMusicSpeed = s.value;
    NSString *tag = (fabsf(s.value - 1.0f) < 0.03f) ? @"Normal" : (s.value > 1.0f ? @"Speed Up" : @"Slowed");
    self.musSpeedLbl.text = [NSString stringWithFormat:@"Viteza: %.2fx (%@)", s.value, tag];
}

- (void)resetSpeedTapped {
    self.musSpeedSlider.value = 1.00f;
    [self musSpeedChanged:self.musSpeedSlider];
}

- (void)bassChanged:(UISlider *)s {
    gBassLevel = s.value;
    self.bassLbl.text = [NSString stringWithFormat:@"Clean Bass Boost: %.0f%% (+%.1f dB)", s.value * 100.0f, s.value * 13.5f];
}

- (void)muteMicChanged:(UISwitch *)s  { gMuteMyMic = s.isOn ? 1 : 0; }
- (void)monitorChanged:(UISwitch *)s  { gLocalMonitor = s.isOn ? 1 : 0; if (gLocalMonitor && gMusicPlaying) ensure_local_monitor_started(); }
- (void)masterChanged:(UISwitch *)s   { gMasterEnable = s.isOn ? 1 : 0; }
- (void)bassMicChanged:(UISwitch *)s  { gBassOnMic = s.isOn ? 1 : 0; }
- (void)gateChanged:(UISwitch *)s     { gNoiseGateOn = s.isOn ? 1 : 0; }

- (void)micGainChanged:(UISlider *)s {
    gMicGain = s.value;
    self.micGainLbl.text = [NSString stringWithFormat:@"Volum Voce (Mic Gain): %.0f%%", s.value * 100.0f];
}

- (void)sfxTapped:(UIButton *)b {
    int t = (int)b.tag;
    float durs[7] = {0.0f, 2.2f, 1.15f, 1.35f, 0.70f, 1.25f, 0.55f};
    gOscPhase = 0.0f; gSfxTime = 0.0f;
    gSfxDur = (t >= 1 && t <= 6) ? durs[t] : 1.0f;
    gSfxType = t;
}

- (void)sfxStopTapped { gSfxType = 0; }
- (void)tabTapped:(UIButton *)b { self.activeTab = (int)b.tag; [self applyThemeVisuals]; }
- (void)themeTapped:(UIButton *)b {
    self.themeIdx = (int)b.tag;
    [[NSUserDefaults standardUserDefaults] setInteger:self.themeIdx forKey:@"MB8_Th"];
    [self applyThemeVisuals];
}

- (void)applyThemeVisuals {
    UIColor *acc = theme_acc(self.themeIdx);
    apply_led_theme(self.floatBar.layer, self.themeIdx, 7.5);
    apply_led_theme(self.panel.layer, self.themeIdx, 11.5);
    self.creditLbl.textColor = acc;
    self.ledLine.colors = @[(__bridge id)[acc colorWithAlphaComponent:0.15].CGColor,
                            (__bridge id)acc.CGColor,
                            (__bridge id)[acc colorWithAlphaComponent:0.15].CGColor];

    UIView *bdg = [self.panel viewWithTag:9001]; if (bdg) bdg.backgroundColor = acc;
    self.musVolSlider.minimumTrackTintColor = acc;
    self.musSpeedSlider.minimumTrackTintColor = acc;
    self.bassSlider.minimumTrackTintColor = acc;
    self.micGainSlider.minimumTrackTintColor = acc;
    self.muteMicSw.onTintColor = acc;
    self.monitorSw.onTintColor = acc;
    self.masterSw.onTintColor = acc;
    self.bassMicSw.onTintColor = acc;
    self.gateSw.onTintColor = acc;

    for (UIButton *tb in self.tabBtns) {
        BOOL s = (tb.tag == self.activeTab);
        tb.backgroundColor = s ? [acc colorWithAlphaComponent:0.78] : [UIColor colorWithWhite:1 alpha:0.07];
        tb.layer.borderColor = s ? acc.CGColor : [UIColor colorWithWhite:1 alpha:0.15].CGColor;
        self.tabScrolls[tb.tag].hidden = !s;
    }
    for (UIButton *vb in self.voiceBtns) {
        BOOL s = ((int)vb.tag == gVoiceIdx);
        vb.backgroundColor = s ? [acc colorWithAlphaComponent:0.84] : [UIColor colorWithWhite:1 alpha:0.08];
        vb.layer.borderColor = s ? [UIColor whiteColor].CGColor : [UIColor colorWithWhite:1 alpha:0.18].CGColor;
    }
    for (UIButton *tb in self.themeBtns) {
        BOOL s = (tb.tag == self.themeIdx);
        UIColor *tc = theme_acc((int)tb.tag);
        tb.backgroundColor = s ? [tc colorWithAlphaComponent:0.80] : [UIColor colorWithWhite:1 alpha:0.07];
        tb.layer.borderColor = s ? [UIColor whiteColor].CGColor : [tc colorWithAlphaComponent:0.55].CGColor;
    }
}

- (void)togglePanel {
    UIWindow *w = [self activeWindow];
    if (w) {
        self.panel.center = CGPointMake(w.bounds.size.width / 2.0, w.bounds.size.height / 2.0);
        [w bringSubviewToFront:self.panel];
        [w bringSubviewToFront:self.floatBar];
    }
    self.panel.hidden = !self.panel.hidden;
}

- (void)handlePan:(UIPanGestureRecognizer *)pan {
    UIView *v = pan.view, *sv = v.superview; if (!v || !sv) return;
    CGPoint t = [pan translationInView:sv];
    CGPoint c = CGPointMake(v.center.x + t.x, v.center.y + t.y);
    CGFloat hw = v.bounds.size.width / 2.0, hh = v.bounds.size.height / 2.0;
    if (c.x < hw) c.x = hw; if (c.x > sv.bounds.size.width - hw) c.x = sv.bounds.size.width - hw;
    if (c.y < hh) c.y = hh; if (c.y > sv.bounds.size.height - hh) c.y = sv.bounds.size.height - hh;
    v.center = c; [pan setTranslation:CGPointZero inView:sv];
}

@end

// ============================================================
//  9. CONSTRUCTOR (DYLD HOOKS + UI ATTACH)
// ============================================================

__attribute__((constructor))
static void init_micboost_v81(void) {
    orig_AudioUnitRender          = (AudioUnitRender_t)dlsym(RTLD_DEFAULT, "AudioUnitRender");
    orig_AudioUnitSetProperty     = (AudioUnitSetProperty_t)dlsym(RTLD_DEFAULT, "AudioUnitSetProperty");
    orig_AudioQueueNewInput       = (AudioQueueNewInput_t)dlsym(RTLD_DEFAULT, "AudioQueueNewInput");
    orig_AudioQueueNewInputWithDQ = (AudioQueueNewInputWithDQ_t)dlsym(RTLD_DEFAULT, "AudioQueueNewInputWithDispatchQueue");

    gRebinds[0] = (DanutRebind){ "AudioUnitRender", (void *)hook_AudioUnitRender, (void **)&orig_AudioUnitRender };
    gRebinds[1] = (DanutRebind){ "AudioUnitSetProperty", (void *)hook_AudioUnitSetProperty, (void **)&orig_AudioUnitSetProperty };
    gRebinds[2] = (DanutRebind){ "AudioQueueNewInput", (void *)hook_AudioQueueNewInput, (void **)&orig_AudioQueueNewInput };
    gRebinds[3] = (DanutRebind){ "AudioQueueNewInputWithDispatchQueue", (void *)hook_AudioQueueNewInputWithDQ, (void **)&orig_AudioQueueNewInputWithDQ };

    _dyld_register_func_for_add_image(on_dyld_image_added);

    [[NSNotificationCenter defaultCenter] addObserverForName:UIApplicationDidBecomeActiveNotification
                                                      object:nil
                                                       queue:[NSOperationQueue mainQueue]
                                                  usingBlock:^(NSNotification *note) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.5 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            [[MicBoostVIPMenu shared] attachToWindow];
        });
    }];
}
// END_MICBOOST_V8_1
