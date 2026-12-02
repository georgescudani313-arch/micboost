#import <UIKit/UIKit.h>
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <AudioToolbox/AudioToolbox.h>
#import <AVFoundation/AVFoundation.h>
#import <objc/runtime.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include "fishhook.h"

static volatile float g_micGain = 15.0f;
static volatile int g_boostEnabled = 1;
static volatile int g_earrapeMode = 0;  // 1 = mic spart
static volatile int g_voiceMode = 0;    // 0=Normal, 1=Femeie, 2=Fata, 3=Barbat, 4=Demon, 5=Politie, 6=Robot, 7=Ecou
static volatile float g_pitchRatio = 1.0f;

static volatile long g_auHits = 0;
static volatile long g_aqHits = 0;
static volatile long g_engHits = 0;
static volatile int g_gotHooks = 0;
static volatile int g_lastBits = 0;
static volatile int g_lastIsFloat = 0;

// --- DSP State (Dual-Tap Hann Pitch Shifter + EQ + Echo + Robot) ---
#define PITCH_BUF_SIZE 4096
#define PITCH_MASK (PITCH_BUF_SIZE - 1)
static float g_pitchBuf[PITCH_BUF_SIZE];
static int g_pWrite = 0;
static float g_pPhase = 0.0f;

#define ECHO_SIZE 16384
#define ECHO_MASK (ECHO_SIZE - 1)
static float g_echoBuf[ECHO_SIZE];
static int g_echoIdx = 0;

static float g_hpX = 0.0f;
static float g_hpY = 0.0f;
static float g_lpY = 0.0f;
static float g_robotPhase = 0.0f;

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

static inline float process_sample(float x, float sr, float gain, int earrape, int vmode, float pitch) {
    if (sr < 8000.0f) sr = 48000.0f;

    // 1. Dual-Tap Hann-Windowed Pitch Shifter (fara pocnituri)
    g_pitchBuf[g_pWrite] = x;
    if (fabsf(pitch - 1.0f) > 0.015f) {
        float winLen = sr * 0.036f; // ~36ms fereastra optima pt voce umana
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

    // 2. Modelare timbru / EQ pentru realism
    if (vmode == 1) {
        // Femeie: taie rezonanta groasa de piept (<235 Hz) pt timbru feminin clar
        x = apply_hpf(x, 235.0f, sr) * 1.18f;
    } else if (vmode == 2) {
        // Fata: mai subtire si mai aerisita (<290 Hz)
        x = apply_hpf(x, 290.0f, sr) * 1.22f;
    } else if (vmode == 3) {
        // Barbat gros: caldura pe joase, taie zgomotul metalic
        x = apply_lpf(x, 3400.0f, sr) * 1.15f;
    } else if (vmode == 4) {
        // Demon: foarte gros + usoara saturatie intunecata
        x = apply_lpf(x, 2200.0f, sr);
        x = tanhf(x * 1.75f);
    } else if (vmode == 5) {
        // Statie Politie: bandpass 480-2500 Hz + compresie radio
        x = apply_hpf(x, 480.0f, sr);
        x = apply_lpf(x, 2500.0f, sr);
        x = tanhf(x * 2.8f);
    } else if (vmode == 6) {
        // Robot: ring modulator 58 Hz mixat inteligent ca sa se inteleaga cuvintele
        g_robotPhase += (6.2831853f * 58.0f) / sr;
        if (g_robotPhase > 6.2831853f) g_robotPhase -= 6.2831853f;
        float mod = x * sinf(g_robotPhase) * 1.5f;
        x = x * 0.25f + mod * 0.75f;
    } else if (vmode == 7) {
        // Ecou / Hala (~220ms)
        int dSamp = (int)(sr * 0.22f);
        if (dSamp < 64) dSamp = 64;
        if (dSamp >= ECHO_SIZE) dSamp = ECHO_SIZE - 1;
        float delayed = g_echoBuf[(g_echoIdx - dSamp) & ECHO_MASK];
        g_echoBuf[g_echoIdx] = x + delayed * 0.45f;
        g_echoIdx = (g_echoIdx + 1) & ECHO_MASK;
        x = x + delayed * 0.55f;
    }

    // 3. Amplificare + mod "Mic Spart"
    if (gain > 1.01f) {
        x *= gain;
    }
    if (earrape) {
        if (x > 0.35f) x = 1.0f;
        else if (x < -0.35f) x = -1.0f;
        else x *= 2.85f;
    }

    if (x > 1.0f) x = 1.0f;
    else if (x < -1.0f) x = -1.0f;
    return x;
}

static void boost_pcm_buffer(void *data, UInt32 byteSize, const AudioStreamBasicDescription *asbd) {
    if (!data || byteSize == 0 || !asbd) return;
    g_lastBits = (int)asbd->mBitsPerChannel;
    g_lastIsFloat = (asbd->mFormatFlags & kAudioFormatFlagIsFloat) ? 1 : 0;

    if (!g_boostEnabled) return;
    float gain = g_micGain;
    int earrape = g_earrapeMode;
    int vmode = g_voiceMode;
    float pitch = g_pitchRatio;
    float sr = (float)asbd->mSampleRate;

    if (gain <= 1.01f && !earrape && vmode == 0 && fabsf(pitch - 1.0f) <= 0.015f) return;

    if ((asbd->mFormatFlags & kAudioFormatFlagIsFloat) && asbd->mBitsPerChannel == 32) {
        float *samples = (float *)data;
        UInt32 count = byteSize / sizeof(float);
        for (UInt32 j = 0; j < count; j++) {
            samples[j] = process_sample(samples[j], sr, gain, earrape, vmode, pitch);
        }
    } else if (asbd->mBitsPerChannel == 16) {
        int16_t *samples = (int16_t *)data;
        UInt32 count = byteSize / sizeof(int16_t);
        for (UInt32 j = 0; j < count; j++) {
            float norm = (float)samples[j] / 32768.0f;
            float out = process_sample(norm, sr, gain, earrape, vmode, pitch);
            samples[j] = (int16_t)(out * 32767.0f);
        }
    } else if (asbd->mBitsPerChannel == 32) {
        int32_t *samples = (int32_t *)data;
        UInt32 count = byteSize / sizeof(int32_t);
        for (UInt32 j = 0; j < count; j++) {
            float norm = (float)((double)samples[j] / 2147483648.0);
            float out = process_sample(norm, sr, gain, earrape, vmode, pitch);
            samples[j] = (int32_t)((double)out * 2147483647.0);
        }
    }
}

// --- Hook 1: AudioUnitRender ---
typedef OSStatus (*AudioUnitRender_t)(
    AudioUnit inUnit,
    AudioUnitRenderActionFlags *ioActionFlags,
    const AudioTimeStamp *inTimeStamp,
    UInt32 inOutputBusNumber,
    UInt32 inNumberFrames,
    AudioBufferList *ioData
);

static AudioUnitRender_t orig_AudioUnitRender = NULL;

static OSStatus hooked_AudioUnitRender(
    AudioUnit inUnit,
    AudioUnitRenderActionFlags *ioActionFlags,
    const AudioTimeStamp *inTimeStamp,
    UInt32 inOutputBusNumber,
    UInt32 inNumberFrames,
    AudioBufferList *ioData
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

// --- Hook 2: AudioQueueNewInput ---
typedef OSStatus (*AudioQueueNewInput_t)(
    const AudioStreamBasicDescription *inFormat,
    AudioQueueInputCallback inCallbackProc,
    void *inUserData,
    CFRunLoopRef inCallbackRunLoop,
    CFStringRef inCallbackRunLoopMode,
    UInt32 inFlags,
    AudioQueueRef *outAQ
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
    void *inUserData,
    AudioQueueRef inAQ,
    AudioQueueBufferRef inBuffer,
    const AudioTimeStamp *inStartTime,
    UInt32 inNumPackets,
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
    const AudioStreamBasicDescription *inFormat,
    AudioQueueInputCallback inCallbackProc,
    void *inUserData,
    CFRunLoopRef inCallbackRunLoop,
    CFStringRef inCallbackRunLoopMode,
    UInt32 inFlags,
    AudioQueueRef *outAQ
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

// --- Direct GOT Patcher ---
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

// --- Hook 3: AVAudioEngine ---
@implementation AVAudioNode (MicBoostSwizzle)
- (void)mb_installTapOnBus:(AVAudioNodeBus)bus
                bufferSize:(AVAudioFrameCount)bufferSize
                    format:(AVAudioFormat *)format
                     block:(AVAudioNodeTapBlock)tapBlock {
    AVAudioNodeTapBlock wrapped = ^(AVAudioPCMBuffer *buffer, AVAudioTime *when) {
        __sync_fetch_and_add(&g_engHits, 1);
        if (buffer && g_boostEnabled) {
            AVAudioChannelCount chCount = buffer.format.channelCount;
            AVAudioFrameCount frames = buffer.frameLength;
            float sr = (float)buffer.format.sampleRate;
            float gain = g_micGain;
            int earrape = g_earrapeMode;
            int vmode = g_voiceMode;
            float pitch = g_pitchRatio;
            if (buffer.floatChannelData) {
                g_lastBits = 32;
                g_lastIsFloat = 1;
                for (AVAudioChannelCount ch = 0; ch < chCount; ch++) {
                    float *samples = buffer.floatChannelData[ch];
                    for (AVAudioFrameCount i = 0; i < frames; i++) {
                        samples[i] = process_sample(samples[i], sr, gain, earrape, vmode, pitch);
                    }
                }
            } else if (buffer.int16ChannelData) {
                g_lastBits = 16;
                g_lastIsFloat = 0;
                for (AVAudioChannelCount ch = 0; ch < chCount; ch++) {
                    int16_t *samples = buffer.int16ChannelData[ch];
                    for (AVAudioFrameCount i = 0; i < frames; i++) {
                        float norm = (float)samples[i] / 32768.0f;
                        samples[i] = (int16_t)(process_sample(norm, sr, gain, earrape, vmode, pitch) * 32767.0f);
                    }
                }
            } else if (buffer.int32ChannelData) {
                g_lastBits = 32;
                g_lastIsFloat = 0;
                for (AVAudioChannelCount ch = 0; ch < chCount; ch++) {
                    int32_t *samples = buffer.int32ChannelData[ch];
                    for (AVAudioFrameCount i = 0; i < frames; i++) {
                        float norm = (float)((double)samples[i] / 2147483648.0);
                        samples[i] = (int32_t)((double)process_sample(norm, sr, gain, earrape, vmode, pitch) * 2147483647.0);
                    }
                }
            }
        }
        if (tapBlock) tapBlock(buffer, when);
    };
    [self mb_installTapOnBus:bus bufferSize:bufferSize format:format block:wrapped];
}
@end

// --- Helper LED Mov Animat ---
static void apply_purple_led(CALayer *layer, CGFloat radius) {
    UIColor *c1 = [UIColor colorWithRed:0.55 green:0.10 blue:0.95 alpha:1.0];
    UIColor *c2 = [UIColor colorWithRed:0.92 green:0.30 blue:1.00 alpha:1.0];

    layer.borderWidth = 1.6;
    layer.borderColor = c1.CGColor;
    layer.shadowColor = c2.CGColor;
    layer.shadowOffset = CGSizeZero;
    layer.shadowOpacity = 0.92;
    layer.shadowRadius = radius;

    CABasicAnimation *borderAnim = [CABasicAnimation animationWithKeyPath:@"borderColor"];
    borderAnim.fromValue = (__bridge id)c1.CGColor;
    borderAnim.toValue = (__bridge id)c2.CGColor;
    borderAnim.duration = 1.25;
    borderAnim.autoreverses = YES;
    borderAnim.repeatCount = HUGE_VALF;
    borderAnim.removedOnCompletion = NO;
    [layer addAnimation:borderAnim forKey:@"purpleBorderLED"];

    CABasicAnimation *glowAnim = [CABasicAnimation animationWithKeyPath:@"shadowRadius"];
    glowAnim.fromValue = @(radius * 0.45);
    glowAnim.toValue = @(radius * 1.25);
    glowAnim.duration = 1.25;
    glowAnim.autoreverses = YES;
    glowAnim.repeatCount = HUGE_VALF;
    glowAnim.removedOnCompletion = NO;
    [layer addAnimation:glowAnim forKey:@"purpleGlowLED"];
}

// --- Meniu Compact cu Scroll & LED Mov ---
@interface MicBoostMenu : NSObject
@property (nonatomic, strong) UIButton *floatBar;
@property (nonatomic, strong) UIView *panel;
@property (nonatomic, strong) UISwitch *toggleSwitch;
@property (nonatomic, strong) UISwitch *spartSwitch;
@property (nonatomic, strong) UISlider *slider;
@property (nonatomic, strong) UILabel *valueLabel;
@property (nonatomic, strong) UISlider *pitchSlider;
@property (nonatomic, strong) UILabel *pitchLabel;
@property (nonatomic, strong) NSMutableArray<UIButton *> *voiceButtons;
@property (nonatomic, strong) UILabel *statusLabel;
@property (nonatomic, strong) NSTimer *statusTimer;
@end

@implementation MicBoostMenu

+ (instancetype)shared {
    static MicBoostMenu *instance = nil;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        instance = [[MicBoostMenu alloc] init];
    });
    return instance;
}

- (instancetype)init {
    self = [super init];
    if (self) {
        self.voiceButtons = [NSMutableArray array];
        NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
        if ([ud objectForKey:@"MicBoost_Gain"]) g_micGain = [ud floatForKey:@"MicBoost_Gain"];
        if ([ud objectForKey:@"MicBoost_Enabled"]) g_boostEnabled = [ud boolForKey:@"MicBoost_Enabled"] ? 1 : 0;
        if ([ud objectForKey:@"MicBoost_Spart"]) g_earrapeMode = [ud boolForKey:@"MicBoost_Spart"] ? 1 : 0;
        if ([ud objectForKey:@"MicBoost_Voice"]) g_voiceMode = (int)[ud integerForKey:@"MicBoost_Voice"];
        if ([ud objectForKey:@"MicBoost_Pitch"]) g_pitchRatio = [ud floatForKey:@"MicBoost_Pitch"];
    }
    return self;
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

- (void)attachToWindow {
    patch_got_all();

    UIWindow *win = [self activeWindow];
    if (!win) return;

    UIColor *purpleMain = [UIColor colorWithRed:0.68 green:0.25 blue:1.0 alpha:1.0];
    UIColor *purpleNeon = [UIColor colorWithRed:0.86 green:0.45 blue:1.0 alpha:1.0];
    UIColor *bgDark = [UIColor colorWithRed:0.06 green:0.04 blue:0.10 alpha:0.94];

    if (!self.floatBar) {
        // Bara plutitoare mica cu LED mov
        self.floatBar = [UIButton buttonWithType:UIButtonTypeCustom];
        self.floatBar.frame = CGRectMake(18, 86, 78, 26);
        self.floatBar.layer.cornerRadius = 13;
        self.floatBar.backgroundColor = [UIColor colorWithRed:0.07 green:0.04 blue:0.12 alpha:0.92];
        self.floatBar.titleLabel.font = [UIFont boldSystemFontOfSize:11];
        [self.floatBar setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
        [self.floatBar addTarget:self action:@selector(togglePanel) forControlEvents:UIControlEventTouchUpInside];
        apply_purple_led(self.floatBar.layer, 7.0);

        UIPanGestureRecognizer *pan = [[UIPanGestureRecognizer alloc] initWithTarget:self action:@selector(handlePan:)];
        [self.floatBar addGestureRecognizer:pan];

        // Panou exterior (pentru glow LED mov vizibil in afara)
        CGFloat panelW = 240.0;
        CGFloat panelH = 215.0;
        self.panel = [[UIView alloc] initWithFrame:CGRectMake(0, 0, panelW, panelH)];
        self.panel.backgroundColor = bgDark;
        self.panel.layer.cornerRadius = 14;
        self.panel.clipsToBounds = NO;
        self.panel.hidden = YES;
        apply_purple_led(self.panel.layer, 11.0);

        // Container interior rotunjit (pentru scroll)
        UIView *inner = [[UIView alloc] initWithFrame:self.panel.bounds];
        inner.backgroundColor = [UIColor clearColor];
        inner.layer.cornerRadius = 14;
        inner.clipsToBounds = YES;
        [self.panel addSubview:inner];

        // Header fix sus
        UILabel *title = [[UILabel alloc] initWithFrame:CGRectMake(12, 7, 180, 17)];
        title.text = @"MicBoost v5";
        title.textColor = [UIColor whiteColor];
        title.font = [UIFont boldSystemFontOfSize:14];
        [inner addSubview:title];

        UILabel *credit = [[UILabel alloc] initWithFrame:CGRectMake(12, 23, 180, 14)];
        credit.text = @"made by danutxx";
        credit.textColor = purpleNeon;
        credit.font = [UIFont boldSystemFontOfSize:10.5];
        [inner addSubview:credit];

        UIButton *closeBtn = [UIButton buttonWithType:UIButtonTypeSystem];
        closeBtn.frame = CGRectMake(panelW - 34, 6, 28, 28);
        [closeBtn setTitle:@"✕" forState:UIControlStateNormal];
        [closeBtn setTitleColor:purpleNeon forState:UIControlStateNormal];
        closeBtn.titleLabel.font = [UIFont boldSystemFontOfSize:14];
        [closeBtn addTarget:self action:@selector(togglePanel) forControlEvents:UIControlEventTouchUpInside];
        [inner addSubview:closeBtn];

        // Linie LED mov sub header
        CAGradientLayer *ledLine = [CAGradientLayer layer];
        ledLine.frame = CGRectMake(0, 41, panelW, 1.5);
        ledLine.colors = @[
            (__bridge id)[UIColor colorWithRed:0.45 green:0.05 blue:0.85 alpha:0.2].CGColor,
            (__bridge id)purpleNeon.CGColor,
            (__bridge id)[UIColor colorWithRed:0.45 green:0.05 blue:0.85 alpha:0.2].CGColor
        ];
        ledLine.startPoint = CGPointMake(0, 0.5);
        ledLine.endPoint = CGPointMake(1, 0.5);
        [inner.layer addSublayer:ledLine];

        // ScrollView pentru toate optiunile
        UIScrollView *scroll = [[UIScrollView alloc] initWithFrame:CGRectMake(0, 43, panelW, panelH - 43)];
        scroll.showsVerticalScrollIndicator = YES;
        scroll.indicatorStyle = UIScrollViewIndicatorStyleWhite;
        scroll.alwaysBounceVertical = YES;
        scroll.delaysContentTouches = NO;
        [inner addSubview:scroll];

        CGFloat pad = 12.0;
        CGFloat fullW = panelW - pad * 2;
        CGFloat y = 8.0;

        // Row 1: Mod Activ
        UILabel *onLabel = [[UILabel alloc] initWithFrame:CGRectMake(pad, y, 150, 24)];
        onLabel.text = @"Mod Activ";
        onLabel.textColor = [UIColor whiteColor];
        onLabel.font = [UIFont boldSystemFontOfSize:13];
        [scroll addSubview:onLabel];

        self.toggleSwitch = [[UISwitch alloc] initWithFrame:CGRectMake(panelW - 58, y - 3, 0, 0)];
        self.toggleSwitch.transform = CGAffineTransformMakeScale(0.76, 0.76);
        self.toggleSwitch.on = (g_boostEnabled != 0);
        self.toggleSwitch.onTintColor = purpleMain;
        [self.toggleSwitch addTarget:self action:@selector(switchChanged:) forControlEvents:UIControlEventValueChanged];
        [scroll addSubview:self.toggleSwitch];
        y += 32.0;

        // Row 2: Mic Spart
        UILabel *spartLabel = [[UILabel alloc] initWithFrame:CGRectMake(pad, y, 155, 24)];
        spartLabel.text = @"Mic Spart (Distors)";
        spartLabel.textColor = [UIColor colorWithRed:1.0 green:0.40 blue:0.75 alpha:1.0];
        spartLabel.font = [UIFont boldSystemFontOfSize:12.5];
        [scroll addSubview:spartLabel];

        self.spartSwitch = [[UISwitch alloc] initWithFrame:CGRectMake(panelW - 58, y - 3, 0, 0)];
        self.spartSwitch.transform = CGAffineTransformMakeScale(0.76, 0.76);
        self.spartSwitch.on = (g_earrapeMode != 0);
        self.spartSwitch.onTintColor = [UIColor systemPinkColor];
        [self.spartSwitch addTarget:self action:@selector(spartChanged:) forControlEvents:UIControlEventValueChanged];
        [scroll addSubview:self.spartSwitch];
        y += 34.0;

        // Row 3: Slider Putere
        self.valueLabel = [[UILabel alloc] initWithFrame:CGRectMake(pad, y, fullW, 18)];
        self.valueLabel.textColor = [UIColor whiteColor];
        self.valueLabel.font = [UIFont boldSystemFontOfSize:12];
        [scroll addSubview:self.valueLabel];
        y += 20.0;

        self.slider = [[UISlider alloc] initWithFrame:CGRectMake(pad, y, fullW, 24)];
        self.slider.minimumValue = 1.0f;
        self.slider.maximumValue = 100.0f;
        self.slider.value = g_micGain;
        self.slider.minimumTrackTintColor = purpleMain;
        self.slider.thumbTintColor = purpleNeon;
        [self.slider addTarget:self action:@selector(sliderChanged:) forControlEvents:UIControlEventValueChanged];
        [scroll addSubview:self.slider];
        y += 30.0;

        // Row 4: Presets putere
        NSArray *presets = @[@1, @10, @40, @100];
        CGFloat pGap = 6.0;
        CGFloat pW = (fullW - pGap * 3) / 4.0;
        for (NSInteger i = 0; i < 4; i++) {
            NSInteger val = [presets[i] integerValue];
            UIButton *pBtn = [UIButton buttonWithType:UIButtonTypeSystem];
            pBtn.frame = CGRectMake(pad + i * (pW + pGap), y, pW, 26);
            pBtn.backgroundColor = [UIColor colorWithRed:0.65 green:0.20 blue:1.0 alpha:0.20];
            pBtn.layer.cornerRadius = 7;
            pBtn.layer.borderWidth = 1.0;
            pBtn.layer.borderColor = [UIColor colorWithRed:0.75 green:0.35 blue:1.0 alpha:0.45].CGColor;
            pBtn.tag = val;
            [pBtn setTitle:[NSString stringWithFormat:@"%ldx", (long)val] forState:UIControlStateNormal];
            [pBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
            pBtn.titleLabel.font = [UIFont boldSystemFontOfSize:11.5];
            [pBtn addTarget:self action:@selector(presetTapped:) forControlEvents:UIControlEventTouchUpInside];
            [scroll addSubview:pBtn];
        }
        y += 36.0;

        // Row 5: Voice Changer (8 voci in grila 2x4)
        UILabel *vcHeader = [[UILabel alloc] initWithFrame:CGRectMake(pad, y, fullW, 18)];
        vcHeader.text = @"Voice Changer (8 voci):";
        vcHeader.textColor = purpleNeon;
        vcHeader.font = [UIFont boldSystemFontOfSize:12];
        [scroll addSubview:vcHeader];
        y += 22.0;

        NSArray *voiceNames = @[@"Normal", @"Femeie", @"Fata", @"Barbat", @"Demon", @"Politie", @"Robot", @"Ecou"];
        CGFloat vGapX = 8.0;
        CGFloat vGapY = 6.0;
        CGFloat vW = (fullW - vGapX) / 2.0;
        CGFloat vH = 28.0;
        for (NSInteger i = 0; i < 8; i++) {
            NSInteger row = i / 2;
            NSInteger col = i % 2;
            UIButton *vBtn = [UIButton buttonWithType:UIButtonTypeCustom];
            vBtn.frame = CGRectMake(pad + col * (vW + vGapX), y + row * (vH + vGapY), vW, vH);
            vBtn.layer.cornerRadius = 8;
            vBtn.layer.borderWidth = 1.0;
            vBtn.tag = i;
            [vBtn setTitle:voiceNames[i] forState:UIControlStateNormal];
            [vBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
            vBtn.titleLabel.font = [UIFont boldSystemFontOfSize:11.5];
            [vBtn addTarget:self action:@selector(voiceBtnTapped:) forControlEvents:UIControlEventTouchUpInside];
            [scroll addSubview:vBtn];
            [self.voiceButtons addObject:vBtn];
        }
        y += 4 * (vH + vGapY) + 6.0;

        // Row 6: Reglaj fin ton (Pitch)
        self.pitchLabel = [[UILabel alloc] initWithFrame:CGRectMake(pad, y, fullW, 18)];
        self.pitchLabel.textColor = [UIColor whiteColor];
        self.pitchLabel.font = [UIFont boldSystemFontOfSize:11.5];
        [scroll addSubview:self.pitchLabel];
        y += 20.0;

        self.pitchSlider = [[UISlider alloc] initWithFrame:CGRectMake(pad, y, fullW, 24)];
        self.pitchSlider.minimumValue = 0.60f;
        self.pitchSlider.maximumValue = 1.65f;
        self.pitchSlider.value = g_pitchRatio;
        self.pitchSlider.minimumTrackTintColor = purpleNeon;
        self.pitchSlider.thumbTintColor = [UIColor whiteColor];
        [self.pitchSlider addTarget:self action:@selector(pitchSliderChanged:) forControlEvents:UIControlEventValueChanged];
        [scroll addSubview:self.pitchSlider];
        y += 32.0;

        // Row 7: Status Live
        self.statusLabel = [[UILabel alloc] initWithFrame:CGRectMake(pad, y, fullW, 18)];
        self.statusLabel.font = [UIFont monospacedSystemFontOfSize:10.5 weight:UIFontWeightMedium];
        self.statusLabel.textColor = [UIColor systemOrangeColor];
        self.statusLabel.text = @"H:0 | Astept microfon...";
        [scroll addSubview:self.statusLabel];
        y += 22.0;

        // Footer Credit
        UILabel *footer = [[UILabel alloc] initWithFrame:CGRectMake(pad, y, fullW, 18)];
        footer.text = @"made by danutxx";
        footer.textAlignment = NSTextAlignmentCenter;
        footer.textColor = purpleNeon;
        footer.font = [UIFont boldSystemFontOfSize:11];
        [scroll addSubview:footer];
        y += 24.0;

        scroll.contentSize = CGSizeMake(panelW, y);

        self.statusTimer = [NSTimer scheduledTimerWithTimeInterval:0.5
                                                            target:self
                                                          selector:@selector(updateStatus)
                                                          userInfo:nil
                                                           repeats:YES];

        [self refreshLabels];
    }

    if (self.floatBar.superview != win) {
        [win addSubview:self.floatBar];
        [win addSubview:self.panel];
    }
    [win bringSubviewToFront:self.floatBar];
    [win bringSubviewToFront:self.panel];
}

- (void)updateStatus {
    if (self.panel.hidden) return;
    long total = g_auHits + g_aqHits + g_engHits;
    if (total == 0) {
        self.statusLabel.text = [NSString stringWithFormat:@"H:%d | Fara semnal (0)", g_gotHooks];
        self.statusLabel.textColor = [UIColor systemOrangeColor];
    } else {
        NSString *src = g_auHits ? @"AU" : (g_aqHits ? @"AQ" : @"ENG");
        NSString *fmt = g_lastIsFloat ? @"f" : @"i";
        self.statusLabel.text = [NSString stringWithFormat:@"H:%d | PRINS %@ %db%@:%ld", g_gotHooks, src, g_lastBits, fmt, total];
        self.statusLabel.textColor = [UIColor colorWithRed:0.78 green:0.45 blue:1.0 alpha:1.0];
    }
    if (g_boostEnabled) {
        apply_hw_gain();
    }
}

- (void)refreshLabels {
    float v = g_micGain;
    NSString *tag = g_earrapeMode ? @"SPART" : (v <= 1.2f ? @"Normal" : (v < 20.0f ? @"Tare" : @"Extrem"));
    self.valueLabel.text = [NSString stringWithFormat:@"Putere Mic: %.0fx (%@)", v, tag];
    self.pitchLabel.text = [NSString stringWithFormat:@"Ton Voce (fin): %.2fx", g_pitchRatio];

    [self.floatBar setTitle:(g_boostEnabled ? @"danutxx" : @"OFF") forState:UIControlStateNormal];
    self.floatBar.alpha = g_boostEnabled ? 1.0 : 0.65;

    for (UIButton *btn in self.voiceButtons) {
        if (btn.tag == g_voiceMode) {
            btn.backgroundColor = [UIColor colorWithRed:0.65 green:0.18 blue:0.98 alpha:0.85];
            btn.layer.borderColor = [UIColor colorWithRed:0.95 green:0.55 blue:1.0 alpha:1.0].CGColor;
        } else {
            btn.backgroundColor = [UIColor colorWithWhite:1.0 alpha:0.08];
            btn.layer.borderColor = [UIColor colorWithRed:0.65 green:0.25 blue:1.0 alpha:0.35].CGColor;
        }
    }
}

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
        [self updateStatus];
    }
}

- (void)switchChanged:(UISwitch *)sw {
    g_boostEnabled = sw.isOn ? 1 : 0;
    [[NSUserDefaults standardUserDefaults] setBool:sw.isOn forKey:@"MicBoost_Enabled"];
    apply_hw_gain();
    [self refreshLabels];
}

- (void)spartChanged:(UISwitch *)sw {
    g_earrapeMode = sw.isOn ? 1 : 0;
    [[NSUserDefaults standardUserDefaults] setBool:sw.isOn forKey:@"MicBoost_Spart"];
    [self refreshLabels];
}

- (void)sliderChanged:(UISlider *)sl {
    g_micGain = sl.value;
    [[NSUserDefaults standardUserDefaults] setFloat:sl.value forKey:@"MicBoost_Gain"];
    [self refreshLabels];
}

- (void)presetTapped:(UIButton *)btn {
    float val = (float)btn.tag;
    self.slider.value = val;
    g_micGain = val;
    if (!self.toggleSwitch.isOn && val > 1.0f) {
        self.toggleSwitch.on = YES;
        g_boostEnabled = 1;
        [[NSUserDefaults standardUserDefaults] setBool:YES forKey:@"MicBoost_Enabled"];
    }
    [[NSUserDefaults standardUserDefaults] setFloat:val forKey:@"MicBoost_Gain"];
    apply_hw_gain();
    [self refreshLabels];
}

- (void)voiceBtnTapped:(UIButton *)btn {
    int mode = (int)btn.tag;
    g_voiceMode = mode;

    // Seteaza automat tonul ideal pentru fiecare voce
    static const float defaultPitches[8] = {
        1.00f, // 0: Normal
        1.32f, // 1: Femeie
        1.48f, // 2: Fata
        0.80f, // 3: Barbat gros
        0.64f, // 4: Demon
        1.00f, // 5: Politie
        1.00f, // 6: Robot
        1.00f  // 7: Ecou
    };
    g_pitchRatio = defaultPitches[mode];
    self.pitchSlider.value = g_pitchRatio;

    // Daca alegi o voce realista, asigura-te ca modul e activ
    if (!self.toggleSwitch.isOn && mode != 0) {
        self.toggleSwitch.on = YES;
        g_boostEnabled = 1;
        [[NSUserDefaults standardUserDefaults] setBool:YES forKey:@"MicBoost_Enabled"];
    }

    NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
    [ud setInteger:g_voiceMode forKey:@"MicBoost_Voice"];
    [ud setFloat:g_pitchRatio forKey:@"MicBoost_Pitch"];
    [self refreshLabels];
}

- (void)pitchSliderChanged:(UISlider *)sl {
    g_pitchRatio = sl.value;
    [[NSUserDefaults standardUserDefaults] setFloat:g_pitchRatio forKey:@"MicBoost_Pitch"];
    [self refreshLabels];
}

- (void)handlePan:(UIPanGestureRecognizer *)pan {
    UIView *superview = self.floatBar.superview;
    if (!superview) return;
    CGPoint t = [pan translationInView:superview];
    CGPoint c = CGPointMake(self.floatBar.center.x + t.x, self.floatBar.center.y + t.y);
    CGFloat hw = self.floatBar.bounds.size.width / 2.0;
    CGFloat hh = self.floatBar.bounds.size.height / 2.0;
    if (c.x < hw) c.x = hw;
    if (c.x > superview.bounds.size.width - hw) c.x = superview.bounds.size.width - hw;
    if (c.y < hh) c.y = hh;
    if (c.y > superview.bounds.size.height - hh) c.y = superview.bounds.size.height - hh;
    self.floatBar.center = c;
    [pan setTranslation:CGPointZero inView:superview];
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
            [[MicBoostMenu shared] attachToWindow];
        });
    }];
}
