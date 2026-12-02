#import <UIKit/UIKit.h>
#import <Foundation/Foundation.h>
#import <AudioToolbox/AudioToolbox.h>
#include <stdint.h>
#include "fishhook.h"

static volatile float g_micGain = 8.0f;
static volatile int g_boostEnabled = 1;

static void boost_pcm_buffer(void *data, UInt32 byteSize, const AudioStreamBasicDescription *asbd) {
    if (!g_boostEnabled || !data || byteSize == 0 || !asbd) return;
    float gain = g_micGain;
    if (gain <= 1.01f) return;

    if ((asbd->mFormatFlags & kAudioFormatFlagIsFloat) && asbd->mBitsPerChannel == 32) {
        float *samples = (float *)data;
        UInt32 count = byteSize / sizeof(float);
        for (UInt32 j = 0; j < count; j++) {
            float s = samples[j] * gain;
            if (s > 1.0f) s = 1.0f;
            else if (s < -1.0f) s = -1.0f;
            samples[j] = s;
        }
    } else if ((asbd->mFormatFlags & kAudioFormatFlagIsSignedInteger) && asbd->mBitsPerChannel == 16) {
        int16_t *samples = (int16_t *)data;
        UInt32 count = byteSize / sizeof(int16_t);
        for (UInt32 j = 0; j < count; j++) {
            float s = (float)samples[j] * gain;
            if (s > 32767.0f) s = 32767.0f;
            else if (s < -32768.0f) s = -32768.0f;
            samples[j] = (int16_t)s;
        }
    }
}

// --- Hook 1: AudioUnitRender ---
static OSStatus (*orig_AudioUnitRender)(
    AudioUnit inUnit,
    AudioUnitRenderActionFlags *ioActionFlags,
    const AudioTimeStamp *inTimeStamp,
    UInt32 inOutputBusNumber,
    UInt32 inNumberFrames,
    AudioBufferList *ioData
);

static OSStatus hooked_AudioUnitRender(
    AudioUnit inUnit,
    AudioUnitRenderActionFlags *ioActionFlags,
    const AudioTimeStamp *inTimeStamp,
    UInt32 inOutputBusNumber,
    UInt32 inNumberFrames,
    AudioBufferList *ioData
) {
    OSStatus status = orig_AudioUnitRender(
        inUnit, ioActionFlags, inTimeStamp, inOutputBusNumber, inNumberFrames, ioData
    );

    if (status == noErr && inOutputBusNumber == 1 && ioData != NULL) {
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
        boost_pcm_buffer(inBuffer->mAudioData, inBuffer->mAudioDataByteSize, &ctx->format);
        if (ctx->origCallback) {
            ctx->origCallback(ctx->origUserData, inAQ, inBuffer, inStartTime, inNumPackets, inPacketDesc);
        }
    }
}

static OSStatus (*orig_AudioQueueNewInput)(
    const AudioStreamBasicDescription *inFormat,
    AudioQueueInputCallback inCallbackProc,
    void *inUserData,
    CFRunLoopRef inCallbackRunLoop,
    CFStringRef inCallbackRunLoopMode,
    UInt32 inFlags,
    AudioQueueRef *outAQ
);

static OSStatus hooked_AudioQueueNewInput(
    const AudioStreamBasicDescription *inFormat,
    AudioQueueInputCallback inCallbackProc,
    void *inUserData,
    CFRunLoopRef inCallbackRunLoop,
    CFStringRef inCallbackRunLoopMode,
    UInt32 inFlags,
    AudioQueueRef *outAQ
) {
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

// --- Meniu Plutitor ---
@interface MicBoostMenu : NSObject
@property (nonatomic, strong) UIButton *floatBtn;
@property (nonatomic, strong) UIView *panel;
@property (nonatomic, strong) UISwitch *toggleSwitch;
@property (nonatomic, strong) UISlider *slider;
@property (nonatomic, strong) UILabel *valueLabel;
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
        if ([ud objectForKey:@"MicBoost_Gain"]) {
            g_micGain = [ud floatForKey:@"MicBoost_Gain"];
        }
        if ([ud objectForKey:@"MicBoost_Enabled"]) {
            g_boostEnabled = [ud boolForKey:@"MicBoost_Enabled"] ? 1 : 0;
        }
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
    UIWindow *win = [self activeWindow];
    if (!win) return;

    if (!self.floatBtn) {
        self.floatBtn = [UIButton buttonWithType:UIButtonTypeCustom];
        self.floatBtn.frame = CGRectMake(20, 100, 48, 48);
        self.floatBtn.layer.cornerRadius = 24;
        self.floatBtn.backgroundColor = [UIColor colorWithWhite:0.08 alpha:0.85];
        self.floatBtn.layer.borderWidth = 2.0;
        self.floatBtn.titleLabel.font = [UIFont boldSystemFontOfSize:13];
        [self.floatBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
        [self.floatBtn addTarget:self action:@selector(togglePanel) forControlEvents:UIControlEventTouchUpInside];

        UIPanGestureRecognizer *pan = [[UIPanGestureRecognizer alloc] initWithTarget:self action:@selector(handlePan:)];
        [self.floatBtn addGestureRecognizer:pan];

        self.panel = [[UIView alloc] initWithFrame:CGRectMake(0, 0, 270, 205)];
        self.panel.backgroundColor = [UIColor colorWithWhite:0.08 alpha:0.93];
        self.panel.layer.cornerRadius = 16;
        self.panel.layer.borderWidth = 1.2;
        self.panel.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.18].CGColor;
        self.panel.hidden = YES;

        UILabel *title = [[UILabel alloc] initWithFrame:CGRectMake(16, 12, 180, 26)];
        title.text = @"MicBoost";
        title.textColor = [UIColor whiteColor];
        title.font = [UIFont boldSystemFontOfSize:17];
        [self.panel addSubview:title];

        UIButton *closeBtn = [UIButton buttonWithType:UIButtonTypeSystem];
        closeBtn.frame = CGRectMake(230, 10, 30, 30);
        [closeBtn setTitle:@"✕" forState:UIControlStateNormal];
        [closeBtn setTitleColor:[UIColor lightGrayColor] forState:UIControlStateNormal];
        closeBtn.titleLabel.font = [UIFont boldSystemFontOfSize:16];
        [closeBtn addTarget:self action:@selector(togglePanel) forControlEvents:UIControlEventTouchUpInside];
        [self.panel addSubview:closeBtn];

        UILabel *onLabel = [[UILabel alloc] initWithFrame:CGRectMake(16, 50, 150, 30)];
        onLabel.text = @"Boost activ";
        onLabel.textColor = [UIColor colorWithWhite:0.9 alpha:1.0];
        onLabel.font = [UIFont systemFontOfSize:15];
        [self.panel addSubview:onLabel];

        self.toggleSwitch = [[UISwitch alloc] initWithFrame:CGRectMake(205, 50, 0, 0)];
        self.toggleSwitch.on = (g_boostEnabled != 0);
        self.toggleSwitch.onTintColor = [UIColor systemGreenColor];
        [self.toggleSwitch addTarget:self action:@selector(switchChanged:) forControlEvents:UIControlEventValueChanged];
        [self.panel addSubview:self.toggleSwitch];

        self.valueLabel = [[UILabel alloc] initWithFrame:CGRectMake(16, 92, 238, 22)];
        self.valueLabel.textColor = [UIColor whiteColor];
        self.valueLabel.font = [UIFont boldSystemFontOfSize:14];
        [self.panel addSubview:self.valueLabel];

        self.slider = [[UISlider alloc] initWithFrame:CGRectMake(16, 118, 238, 30)];
        self.slider.minimumValue = 1.0f;
        self.slider.maximumValue = 40.0f;
        self.slider.value = g_micGain;
        self.slider.minimumTrackTintColor = [UIColor systemGreenColor];
        [self.slider addTarget:self action:@selector(sliderChanged:) forControlEvents:UIControlEventValueChanged];
        [self.panel addSubview:self.slider];

        NSArray *presets = @[@1, @5, @15, @35];
        CGFloat btnW = 54.0;
        CGFloat gap = 7.0;
        for (NSInteger i = 0; i < 4; i++) {
            NSInteger val = [presets[i] integerValue];
            UIButton *pBtn = [UIButton buttonWithType:UIButtonTypeSystem];
            pBtn.frame = CGRectMake(16 + i * (btnW + gap), 158, btnW, 32);
            pBtn.backgroundColor = [UIColor colorWithWhite:1.0 alpha:0.12];
            pBtn.layer.cornerRadius = 8;
            pBtn.tag = val;
            [pBtn setTitle:[NSString stringWithFormat:@"%ldx", (long)val] forState:UIControlStateNormal];
            [pBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
            pBtn.titleLabel.font = [UIFont boldSystemFontOfSize:13];
            [pBtn addTarget:self action:@selector(presetTapped:) forControlEvents:UIControlEventTouchUpInside];
            [self.panel addSubview:pBtn];
        }

        [self refreshLabels];
    }

    if (self.floatBtn.superview != win) {
        [win addSubview:self.floatBtn];
        [win addSubview:self.panel];
    }
    [win bringSubviewToFront:self.floatBtn];
    [win bringSubviewToFront:self.panel];
}

- (void)refreshLabels {
    float v = g_micGain;
    NSString *tag = (v <= 1.2f) ? @"Normal" : (v < 8.0f ? @"Tare" : (v < 20.0f ? @"Foarte tare" : @"Maxim"));
    self.valueLabel.text = [NSString stringWithFormat:@"Putere: %.1fx (%@)", v, tag];
    self.floatBtn.layer.borderColor = g_boostEnabled ? [UIColor systemGreenColor].CGColor : [UIColor systemGrayColor].CGColor;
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
}

- (void)switchChanged:(UISwitch *)sw {
    g_boostEnabled = sw.isOn ? 1 : 0;
    [[NSUserDefaults standardUserDefaults] setBool:sw.isOn forKey:@"MicBoost_Enabled"];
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
    [self refreshLabels];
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
    struct rebinding rebindings[] = {
        {"AudioUnitRender", (void *)hooked_AudioUnitRender, (void **)&orig_AudioUnitRender},
        {"AudioQueueNewInput", (void *)hooked_AudioQueueNewInput, (void **)&orig_AudioQueueNewInput}
    };
    rebind_symbols(rebindings, 2);

    [[NSNotificationCenter defaultCenter] addObserverForName:UIApplicationDidBecomeActiveNotification
                                                      object:nil
                                                       queue:[NSOperationQueue mainQueue]
                                                  usingBlock:^(NSNotification *note) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.5 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            [[MicBoostMenu shared] attachToWindow];
        });
    }];
}
