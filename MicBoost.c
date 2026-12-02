#import <UIKit/UIKit.h>
#import <Foundation/Foundation.h>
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

static volatile float g_micGain = 35.0f;
static volatile int g_boostEnabled = 1;
static volatile int g_earrapeMode = 1; // 1 = microfon spart / distorsionat
static volatile int g_voiceMode = 0;   // 0=Normal, 1=Gros, 2=Subtire, 3=Robot

static volatile long g_auHits = 0;
static volatile long g_aqHits = 0;
static volatile long g_engHits = 0;
static volatile int g_gotHooks = 0;
static volatile int g_lastBits = 0;
static volatile int g_lastIsFloat = 0;

// Buffer intern pentru pitch shift / robot
#define RING_SIZE 4096
static float g_ring[RING_SIZE];
static int g_ringWrite = 0;
static float g_ringRead = 0.0f;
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

static inline float process_sample(float x, float gain, int earrape, int vmode) {
    // 1. Voice Changer
    if (vmode == 1 || vmode == 2) {
        // Pitch shift simplu prin ring buffer
        g_ring[g_ringWrite & (RING_SIZE - 1)] = x;
        float ratio = (vmode == 1) ? 0.68f : 1.48f; // 0.68 = Gros, 1.48 = Subtire
        int idx0 = ((int)g_ringRead) & (RING_SIZE - 1);
        int idx1 = (idx0 + 1) & (RING_SIZE - 1);
        float frac = g_ringRead - floorf(g_ringRead);
        x = g_ring[idx0] * (1.0f - frac) + g_ring[idx1] * frac;
        g_ringWrite++;
        g_ringRead += ratio;
        // Mentine distanta sigura intre read si write
        float diff = (float)g_ringWrite - g_ringRead;
        if (diff > 2048.0f || diff < 16.0f) {
            g_ringRead = (float)(g_ringWrite - 1024);
        }
    } else if (vmode == 3) {
        // Robot (Ring Modulator ~55 Hz la 48kHz)
        g_robotPhase += 0.0072f;
        if (g_robotPhase > 6.2831853f) g_robotPhase -= 6.2831853f;
        x = x * sinf(g_robotPhase) * 1.6f;
    }

    // 2. Amplificare + mod "Microfon Spart"
    if (gain > 1.01f) {
        x *= gain;
    }
    if (earrape) {
        // Hard clipping agresiv + saturatie pentru efect de mic spart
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
    if (gain <= 1.01f && !earrape && vmode == 0) return;

    if ((asbd->mFormatFlags & kAudioFormatFlagIsFloat) && asbd->mBitsPerChannel == 32) {
        float *samples = (float *)data;
        UInt32 count = byteSize / sizeof(float);
        for (UInt32 j = 0; j < count; j++) {
            samples[j] = process_sample(samples[j], gain, earrape, vmode);
        }
    } else if (asbd->mBitsPerChannel == 16) {
        int16_t *samples = (int16_t *)data;
        UInt32 count = byteSize / sizeof(int16_t);
        for (UInt32 j = 0; j < count; j++) {
            float norm = (float)samples[j] / 32768.0f;
            float out = process_sample(norm, gain, earrape, vmode);
            samples[j] = (int16_t)(out * 32767.0f);
        }
    } else if (asbd->mBitsPerChannel == 32) {
        int32_t *samples = (int32_t *)data;
        UInt32 count = byteSize / sizeof(int32_t);
        for (UInt32 j = 0; j < count; j++) {
            float norm = (float)((double)samples[j] / 2147483648.0);
            float out = process_sample(norm, gain, earrape, vmode);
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
            float gain = g_micGain;
            int earrape = g_earrapeMode;
            int vmode = g_voiceMode;
            if (buffer.floatChannelData) {
                g_lastBits = 32;
                g_lastIsFloat = 1;
                for (AVAudioChannelCount ch = 0; ch < chCount; ch++) {
                    float *samples = buffer.floatChannelData[ch];
                    for (AVAudioFrameCount i = 0; i < frames; i++) {
                        samples[i] = process_sample(samples[i], gain, earrape, vmode);
                    }
                }
            } else if (buffer.int16ChannelData) {
                g_lastBits = 16;
                g_lastIsFloat = 0;
                for (AVAudioChannelCount ch = 0; ch < chCount; ch++) {
                    int16_t *samples = buffer.int16ChannelData[ch];
                    for (AVAudioFrameCount i = 0; i < frames; i++) {
                        float norm = (float)samples[i] / 32768.0f;
                        samples[i] = (int16_t)(process_sample(norm, gain, earrape, vmode) * 32767.0f);
                    }
                }
            }
        }
        if (tapBlock) tapBlock(buffer, when);
    };
    [self mb_installTapOnBus:bus bufferSize:bufferSize format:format block:wrapped];
}
@end

// --- Meniu Plutitor ---
@interface MicBoostMenu : NSObject
@property (nonatomic, strong) UIButton *floatBtn;
@property (nonatomic, strong) UIView *panel;
@property (nonatomic, strong) UISwitch *toggleSwitch;
@property (nonatomic, strong) UISwitch *spartSwitch;
@property (nonatomic, strong) UISlider *slider;
@property (nonatomic, strong) UILabel *valueLabel;
@property (nonatomic, strong) UISegmentedControl *voiceSeg;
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
        NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
        if ([ud objectForKey:@"MicBoost_Gain"]) g_micGain = [ud floatForKey:@"MicBoost_Gain"];
        if ([ud objectForKey:@"MicBoost_Enabled"]) g_boostEnabled = [ud boolForKey:@"MicBoost_Enabled"] ? 1 : 0;
        if ([ud objectForKey:@"MicBoost_Spart"]) g_earrapeMode = [ud boolForKey:@"MicBoost_Spart"] ? 1 : 0;
        if ([ud objectForKey:@"MicBoost_Voice"]) g_voiceMode = (int)[ud integerForKey:@"MicBoost_Voice"];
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

    if (!self.floatBtn) {
        self.floatBtn = [UIButton buttonWithType:UIButtonTypeCustom];
        self.floatBtn.frame = CGRectMake(20, 100, 50, 50);
        self.floatBtn.layer.cornerRadius = 25;
        self.floatBtn.backgroundColor = [UIColor colorWithWhite:0.08 alpha:0.88];
        self.floatBtn.layer.borderWidth = 2.0;
        self.floatBtn.titleLabel.font = [UIFont boldSystemFontOfSize:13];
        [self.floatBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
        [self.floatBtn addTarget:self action:@selector(togglePanel) forControlEvents:UIControlEventTouchUpInside];

        UIPanGestureRecognizer *pan = [[UIPanGestureRecognizer alloc] initWithTarget:self action:@selector(handlePan:)];
        [self.floatBtn addGestureRecognizer:pan];

        self.panel = [[UIView alloc] initWithFrame:CGRectMake(0, 0, 285, 315)];
        self.panel.backgroundColor = [UIColor colorWithWhite:0.08 alpha:0.95];
        self.panel.layer.cornerRadius = 16;
        self.panel.layer.borderWidth = 1.2;
        self.panel.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.2].CGColor;
        self.panel.hidden = YES;

        UILabel *title = [[UILabel alloc] initWithFrame:CGRectMake(16, 12, 200, 24)];
        title.text = @"MicBoost v4 PRO";
        title.textColor = [UIColor whiteColor];
        title.font = [UIFont boldSystemFontOfSize:17];
        [self.panel addSubview:title];

        UIButton *closeBtn = [UIButton buttonWithType:UIButtonTypeSystem];
        closeBtn.frame = CGRectMake(245, 9, 30, 30);
        [closeBtn setTitle:@"✕" forState:UIControlStateNormal];
        [closeBtn setTitleColor:[UIColor lightGrayColor] forState:UIControlStateNormal];
        closeBtn.titleLabel.font = [UIFont boldSystemFontOfSize:16];
        [closeBtn addTarget:self action:@selector(togglePanel) forControlEvents:UIControlEventTouchUpInside];
        [self.panel addSubview:closeBtn];

        // Row 1: Boost activ
        UILabel *onLabel = [[UILabel alloc] initWithFrame:CGRectMake(16, 46, 170, 28)];
        onLabel.text = @"Boost activ";
        onLabel.textColor = [UIColor whiteColor];
        onLabel.font = [UIFont systemFontOfSize:14];
        [self.panel addSubview:onLabel];

        self.toggleSwitch = [[UISwitch alloc] initWithFrame:CGRectMake(220, 45, 0, 0)];
        self.toggleSwitch.on = (g_boostEnabled != 0);
        self.toggleSwitch.onTintColor = [UIColor systemGreenColor];
        [self.toggleSwitch addTarget:self action:@selector(switchChanged:) forControlEvents:UIControlEventValueChanged];
        [self.panel addSubview:self.toggleSwitch];

        // Row 2: Mod Microfon Spart
        UILabel *spartLabel = [[UILabel alloc] initWithFrame:CGRectMake(16, 82, 190, 28)];
        spartLabel.text = @"Mod Mic Spart (Distors)";
        spartLabel.textColor = [UIColor systemRedColor];
        spartLabel.font = [UIFont boldSystemFontOfSize:14];
        [self.panel addSubview:spartLabel];

        self.spartSwitch = [[UISwitch alloc] initWithFrame:CGRectMake(220, 81, 0, 0)];
        self.spartSwitch.on = (g_earrapeMode != 0);
        self.spartSwitch.onTintColor = [UIColor systemRedColor];
        [self.spartSwitch addTarget:self action:@selector(spartChanged:) forControlEvents:UIControlEventValueChanged];
        [self.panel addSubview:self.spartSwitch];

        // Row 3: Slider Putere 1x - 100x
        self.valueLabel = [[UILabel alloc] initWithFrame:CGRectMake(16, 118, 253, 20)];
        self.valueLabel.textColor = [UIColor whiteColor];
        self.valueLabel.font = [UIFont boldSystemFontOfSize:13.5];
        [self.panel addSubview:self.valueLabel];

        self.slider = [[UISlider alloc] initWithFrame:CGRectMake(16, 140, 253, 28)];
        self.slider.minimumValue = 1.0f;
        self.slider.maximumValue = 100.0f;
        self.slider.value = g_micGain;
        self.slider.minimumTrackTintColor = [UIColor systemRedColor];
        [self.slider addTarget:self action:@selector(sliderChanged:) forControlEvents:UIControlEventValueChanged];
        [self.panel addSubview:self.slider];

        // Row 4: Presets
        NSArray *presets = @[@1, @15, @45, @100];
        CGFloat btnW = 58.0;
        CGFloat gap = 7.0;
        for (NSInteger i = 0; i < 4; i++) {
            NSInteger val = [presets[i] integerValue];
            UIButton *pBtn = [UIButton buttonWithType:UIButtonTypeSystem];
            pBtn.frame = CGRectMake(16 + i * (btnW + gap), 174, btnW, 30);
            pBtn.backgroundColor = [UIColor colorWithWhite:1.0 alpha:0.13];
            pBtn.layer.cornerRadius = 8;
            pBtn.tag = val;
            [pBtn setTitle:[NSString stringWithFormat:@"%ldx", (long)val] forState:UIControlStateNormal];
            [pBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
            pBtn.titleLabel.font = [UIFont boldSystemFontOfSize:13];
            [pBtn addTarget:self action:@selector(presetTapped:) forControlEvents:UIControlEventTouchUpInside];
            [self.panel addSubview:pBtn];
        }

        // Row 5: Voice Changer
        UILabel *vcTitle = [[UILabel alloc] initWithFrame:CGRectMake(16, 212, 253, 18)];
        vcTitle.text = @"Voice Changer:";
        vcTitle.textColor = [UIColor lightGrayColor];
        vcTitle.font = [UIFont boldSystemFontOfSize:12.5];
        [self.panel addSubview:vcTitle];

        self.voiceSeg = [[UISegmentedControl alloc] initWithItems:@[@"Normal", @"Gros", @"Subtire", @"Robot"]];
        self.voiceSeg.frame = CGRectMake(16, 234, 253, 30);
        self.voiceSeg.selectedSegmentIndex = (g_voiceMode >= 0 && g_voiceMode <= 3) ? g_voiceMode : 0;
        self.voiceSeg.backgroundColor = [UIColor colorWithWhite:0.2 alpha:1.0];
        self.voiceSeg.selectedSegmentTintColor = [UIColor systemGreenColor];
        [self.voiceSeg setTitleTextAttributes:@{NSForegroundColorAttributeName: [UIColor whiteColor]} forState:UIControlStateNormal];
        [self.voiceSeg setTitleTextAttributes:@{NSForegroundColorAttributeName: [UIColor blackColor]} forState:UIControlStateSelected];
        [self.voiceSeg addTarget:self action:@selector(voiceChanged:) forControlEvents:UIControlEventValueChanged];
        [self.panel addSubview:self.voiceSeg];

        // Row 6: Status Live
        self.statusLabel = [[UILabel alloc] initWithFrame:CGRectMake(16, 276, 253, 22)];
        self.statusLabel.font = [UIFont monospacedSystemFontOfSize:11.5 weight:UIFontWeightMedium];
        self.statusLabel.textColor = [UIColor systemOrangeColor];
        self.statusLabel.text = @"H:0 | Astept microfon...";
        [self.panel addSubview:self.statusLabel];

        self.statusTimer = [NSTimer scheduledTimerWithTimeInterval:0.5
                                                            target:self
                                                          selector:@selector(updateStatus)
                                                          userInfo:nil
                                                           repeats:YES];

        [self refreshLabels];
    }

    if (self.floatBtn.superview != win) {
        [win addSubview:self.floatBtn];
        [win addSubview:self.panel];
    }
    [win bringSubviewToFront:self.floatBtn];
    [win bringSubviewToFront:self.panel];
}

- (void)updateStatus {
    if (self.panel.hidden) return;
    long total = g_auHits + g_aqHits + g_engHits;
    if (total == 0) {
        self.statusLabel.text = [NSString stringWithFormat:@"H:%d | Niciun semnal (0)", g_gotHooks];
        self.statusLabel.textColor = [UIColor systemOrangeColor];
    } else {
        NSString *src = g_auHits ? @"AU" : (g_aqHits ? @"AQ" : @"ENG");
        NSString *fmt = g_lastIsFloat ? @"f" : @"i";
        self.statusLabel.text = [NSString stringWithFormat:@"H:%d | PRINS %@ %db%@: %ld", g_gotHooks, src, g_lastBits, fmt, total];
        self.statusLabel.textColor = [UIColor systemGreenColor];
    }
    if (g_boostEnabled) {
        apply_hw_gain();
    }
}

- (void)refreshLabels {
    float v = g_micGain;
    NSString *tag = g_earrapeMode ? @"SPART" : (v <= 1.2f ? @"Normal" : (v < 20.0f ? @"Tare" : @"Extrem"));
    self.valueLabel.text = [NSString stringWithFormat:@"Putere: %.0fx (%@)", v, tag];
    self.floatBtn.layer.borderColor = g_boostEnabled
        ? (g_earrapeMode ? [UIColor systemRedColor].CGColor : [UIColor systemGreenColor].CGColor)
        : [UIColor systemGrayColor].CGColor;
    [self.floatBtn setTitle:(g_boostEnabled ? @"MIC" : @"OFF") forState:UIControlStateNormal];
}

- (void)togglePanel {
    UIWindow *win = [self activeWindow];
    if (win) {
        self.panel.center = CGPointMake(win.bounds.size.width / 2.0, win.bounds.size.height / 2.0);
        [win bringSubviewToFront:self.panel];
        [win bringSubviewToFront:self.floatBtn];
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

- (void)voiceChanged:(UISegmentedControl *)seg {
    g_voiceMode = (int)seg.selectedSegmentIndex;
    [[NSUserDefaults standardUserDefaults] setInteger:g_voiceMode forKey:@"MicBoost_Voice"];
}

- (void)handlePan:(UIPanGestureRecognizer *)pan {
    UIView *superview = self.floatBtn.superview;
    if (!superview) return;
    CGPoint t = [pan translationInView:superview];
    CGPoint c = CGPointMake(self.floatBtn.center.x + t.x, self.floatBtn.center.y + t.y);
    CGFloat hw = self.floatBtn.bounds.size.width / 2.0;
    CGFloat hh = self.floatBtn.bounds.size.height / 2.0;
    if (c.x < hw) c.x = hw;
    if (c.x > superview.bounds.size.width - hw) c.x = superview.bounds.size.width - hw;
    if (c.y < hh) c.y = hh;
    if (c.y > superview.bounds.size.height - hh) c.y = superview.bounds.size.height - hh;
    self.floatBtn.center = c;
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
