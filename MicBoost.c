#include <AudioToolbox/AudioToolbox.h>
#include <stdint.h>
#include "fishhook.h"

// Nivelul de amplificare (3.0f = tare si clar, 15.0f-30.0f = boost extrem)
static const float MIC_GAIN = 8.0f;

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

    // Bus 1 este microfonul (Bus 0 e sunetul jocului)
    if (status == noErr && inOutputBusNumber == 1 && ioData != NULL) {
        AudioStreamBasicDescription asbd;
        UInt32 size = sizeof(asbd);
        if (AudioUnitGetProperty(inUnit, kAudioUnitProperty_StreamFormat,
                                 kAudioUnitScope_Output, inOutputBusNumber,
                                 &asbd, &size) == noErr) {
            for (UInt32 i = 0; i < ioData->mNumberBuffers; i++) {
                AudioBuffer *buf = &ioData->mBuffers[i];
                if (!buf->mData || buf->mDataByteSize == 0) continue;

                if ((asbd.mFormatFlags & kAudioFormatFlagIsFloat) && asbd.mBitsPerChannel == 32) {
                    float *samples = (float *)buf->mData;
                    UInt32 count = buf->mDataByteSize / sizeof(float);
                    for (UInt32 j = 0; j < count; j++) {
                        float s = samples[j] * MIC_GAIN;
                        if (s > 1.0f) s = 1.0f;
                        else if (s < -1.0f) s = -1.0f;
                        samples[j] = s;
                    }
                } else if ((asbd.mFormatFlags & kAudioFormatFlagIsSignedInteger) && asbd.mBitsPerChannel == 16) {
                    int16_t *samples = (int16_t *)buf->mData;
                    UInt32 count = buf->mDataByteSize / sizeof(int16_t);
                    for (UInt32 j = 0; j < count; j++) {
                        float s = (float)samples[j] * MIC_GAIN;
                        if (s > 32767.0f) s = 32767.0f;
                        else if (s < -32768.0f) s = -32768.0f;
                        samples[j] = (int16_t)s;
                    }
                }
            }
        }
    }
    return status;
}

__attribute__((constructor))
static void init_mic_boost(void) {
    struct rebinding rebindings[] = {
        {"AudioUnitRender", (void *)hooked_AudioUnitRender, (void **)&orig_AudioUnitRender}
    };
    rebind_symbols(rebindings, 1);
}
