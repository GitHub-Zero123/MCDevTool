// 安卓的 AAudio，只实现引擎里的 FMOD 用到的部分：它用 dlopen 打开 libaaudio.so，格式、采样率和
// 声道数都不指定，照我们给的来。声音由系统的默认输出单元播放，用户换了输出设备它会自己跟过去。
#include "../symbols.hpp"

#include <atomic>
#include <memory>

#include <AudioToolbox/AudioToolbox.h>

#include "burst_buffer.hpp"

namespace runtime {
    namespace {
        constexpr int SampleRate = 48000;
        constexpr int Channels   = 2;
        constexpr int Burst      = 512; // 每次回调要的帧数
        constexpr int Capacity   = Burst * 4;

        // aaudio/AAudio.h 里的值。
        constexpr int Ok            = 0;
        constexpr int Unavailable   = -889;
        constexpr int Unimplemented = -890;
        constexpr int PcmFloat      = 2;
        enum State { Open = 2, Starting = 3, Started = 4, Stopped = 10 };

        struct Stream;
        using DataCallback = int (*)(Stream* stream, void* user, void* audio, int frames);

        struct Builder {
            bool         input    = false;
            DataCallback callback = nullptr;
            void*        user     = nullptr;
        };

        struct Stream {
            explicit Stream(const Builder& builder)
            : buffer(Burst * Channels, [this, builder](std::span<float> audio) {
                  builder.callback(this, builder.user, audio.data(), Burst);
              }) {}

            ~Stream() {
                if (unit == nullptr) return;
                ::AudioOutputUnitStop(unit);
                ::AudioUnitUninitialize(unit);
                ::AudioComponentInstanceDispose(unit);
            }

            bool open() {
                constexpr AudioComponentDescription output{
                    .componentType         = kAudioUnitType_Output,
                    .componentSubType      = kAudioUnitSubType_DefaultOutput,
                    .componentManufacturer = kAudioUnitManufacturer_Apple,
                    .componentFlags        = 0,
                    .componentFlagsMask    = 0
                };
                constexpr AudioStreamBasicDescription format{
                    .mSampleRate       = SampleRate,
                    .mFormatID         = kAudioFormatLinearPCM,
                    .mFormatFlags      = kAudioFormatFlagsNativeFloatPacked,
                    .mBytesPerPacket   = Channels * sizeof(float),
                    .mFramesPerPacket  = 1,
                    .mBytesPerFrame    = Channels * sizeof(float),
                    .mChannelsPerFrame = Channels,
                    .mBitsPerChannel   = 32,
                    .mReserved         = 0
                };
                const auto component = ::AudioComponentFindNext(nullptr, &output);
                return component != nullptr && ::AudioComponentInstanceNew(component, &unit) == noErr
                    && set(kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, format)
                    && set(kAudioUnitProperty_SetRenderCallback,
                           kAudioUnitScope_Input,
                           AURenderCallbackStruct{render, this})
                    // 有的设备一次要得很多，超过这个上限就没有声音了。
                    && set(kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, UInt32{4096})
                    && ::AudioUnitInitialize(unit) == noErr;
            }

            template <class Value>
            bool set(AudioUnitPropertyID property, AudioUnitScope scope, const Value& value) {
                return ::AudioUnitSetProperty(unit, property, scope, 0, &value, sizeof(value)) == noErr;
            }

            // 系统的实时线程。
            static OSStatus render(
                void* context,
                AudioUnitRenderActionFlags*,
                const AudioTimeStamp*,
                UInt32,
                UInt32           frames,
                AudioBufferList* output
            ) {
                auto& stream = *static_cast<Stream*>(context);
                stream.state = Started;
                stream.buffer.read({static_cast<float*>(output->mBuffers[0].mData), frames * std::size_t{Channels}});
                return noErr;
            }

            BurstBuffer      buffer;
            AudioUnit        unit = nullptr;
            std::atomic<int> state{Open}; // FMOD 发现 Started 之后一秒没有回调就会重新打开，所以等真的开始了再改
        };

        int openStream(Builder* builder, Stream** opened) {
            if (builder->input) return Unavailable; // 没有录音
            auto stream = std::make_unique<Stream>(*builder);
            if (!stream->open()) return Unavailable;
            *opened = stream.release();
            return Ok;
        }

        int requestStart(Stream* stream) {
            stream->state = Starting;
            return ::AudioOutputUnitStart(stream->unit) == noErr ? Ok : Unavailable;
        }

        int requestStop(Stream* stream) {
            ::AudioOutputUnitStop(stream->unit);
            stream->state = Stopped;
            return Ok;
        }

        void ignore() {}
    } // namespace

    // 没有 setDeviceId、getDeviceId、setUsage 和 setInputPreset：FMOD 找不到它们时会跳过，也就不会
    // 再经 Java 去问设备的名字。
    Symbols audioSymbols() {
        return {
            {"AAudio_createStreamBuilder", address(+[](Builder** builder) {
                 *builder = new Builder;
                 return Ok;
             })},
            {"AAudioStreamBuilder_delete", address(+[](Builder* builder) {
                 delete builder;
                 return Ok;
             })},
            {"AAudioStreamBuilder_setDirection",
             address(+[](Builder* builder, int direction) { builder->input = direction != 0; })},
            {"AAudioStreamBuilder_setDataCallback", address(+[](Builder* builder, DataCallback callback, void* user) {
                 builder->callback = callback;
                 builder->user     = user;
             })},
            {"AAudioStreamBuilder_setErrorCallback", address(ignore)}, // 输出设备换了也不会中断
            {"AAudioStreamBuilder_setPerformanceMode", address(ignore)},
            {"AAudioStreamBuilder_setBufferCapacityInFrames", address(ignore)},
            {"AAudioStreamBuilder_openStream", address(openStream)},
            {"AAudioStream_requestStart", address(requestStart)},
            {"AAudioStream_requestStop", address(requestStop)},
            {"AAudioStream_close", address(+[](Stream* stream) {
                 delete stream;
                 return Ok;
             })},
            {"AAudioStream_read", address(+[] { return Unimplemented; })},
            {"AAudioStream_getState", address(+[](Stream* stream) { return stream->state.load(); })},
            {"AAudioStream_getFormat", address(+[] { return PcmFloat; })},
            {"AAudioStream_getSampleRate", address(+[] { return SampleRate; })},
            {"AAudioStream_getChannelCount", address(+[] { return Channels; })},
            {"AAudioStream_getFramesPerBurst", address(+[] { return Burst; })},
            {"AAudioStream_getBufferSizeInFrames", address(+[] { return Burst * 2; })},
            {"AAudioStream_setBufferSizeInFrames",
             address(+[](Stream*, int frames) { return std::min(frames, Capacity); })},
            {"AAudioStream_getBufferCapacityInFrames", address(+[] { return Capacity; })},
            {"AAudioStream_getXRunCount", address(+[] { return 0; })},
        };
    }
} // namespace runtime
