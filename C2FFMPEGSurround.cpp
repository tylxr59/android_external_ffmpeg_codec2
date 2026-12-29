// SPDX-License-Identifier: Apache-2.0

#include "SurroundDecoder.h"
#include "C2FFMPEGComponentStore.h"

#include <cstring>
#include <utility>
#include <SimpleC2Component.h>
#include <SimpleC2Interface.h>
#include <media/stagefright/foundation/MediaDefs.h>

namespace android {
namespace {

struct Codec {
    const char* name;
    const char* mime;
    AVCodecID id;
    uint32_t minBitrate;
    uint32_t maxBitrate;
    uint32_t maxChannels;
    std::vector<uint32_t> rates;
    SurroundDecoder::DtsMode dtsMode = SurroundDecoder::DtsMode::Core;
};

const Codec kCodecs[] = {
    {"c2.ffmpeg.ac3.decoder", MEDIA_MIMETYPE_AUDIO_AC3, AV_CODEC_ID_AC3,
     32000, 640000, 6, {32000, 44100, 48000}},
    {"c2.ffmpeg.eac3.decoder", MEDIA_MIMETYPE_AUDIO_EAC3, AV_CODEC_ID_EAC3,
     32000, 6144000, 8, {16000, 22050, 24000, 32000, 44100, 48000}},
    {"c2.ffmpeg.truehd.decoder", MEDIA_MIMETYPE_AUDIO_DOLBY_TRUEHD, AV_CODEC_ID_TRUEHD,
     8000, 18000000, 8, {48000, 96000, 192000}},
    {"c2.ffmpeg.truehd.media3.decoder", "audio/true-hd", AV_CODEC_ID_TRUEHD,
     8000, 18000000, 8, {48000, 96000, 192000}},
    {"c2.ffmpeg.dts.decoder", MEDIA_MIMETYPE_AUDIO_DTS, AV_CODEC_ID_DTS,
     96000, 1524000, 6, {44100, 48000}},
    {"c2.ffmpeg.dts.hd.decoder", MEDIA_MIMETYPE_AUDIO_DTS_HD, AV_CODEC_ID_DTS,
     96000, 24500000, 8, {44100, 48000, 88200, 96000, 176400, 192000},
     SurroundDecoder::DtsMode::Hd},
};

class SurroundInterface final : public SimpleInterface<void>::BaseParams {
public:
    SurroundInterface(const Codec& codec, const std::shared_ptr<C2ReflectorHelper>& helper)
        : BaseParams(helper, codec.name, C2Component::KIND_DECODER,
                     C2Component::DOMAIN_AUDIO, codec.mime) {
        noPrivateBuffers();
        noInputReferences();
        noOutputReferences();
        noInputLatency();
        noOutputLatency();
        noPipelineLatency();
        noTimeStretch();
        setDerivedInstance(this);

        addParameter(DefineParam(mAttrib, C2_PARAMKEY_COMPONENT_ATTRIBUTES)
                .withConstValue(new C2ComponentAttributesSetting(C2Component::ATTRIB_IS_TEMPORAL))
                .build());
        addParameter(DefineParam(mInputSize, C2_PARAMKEY_INPUT_MAX_BUFFER_SIZE)
                .withConstValue(new C2StreamMaxBufferSizeInfo::input(
                        0u, SurroundDecoder::inputLimit(codec.dtsMode)))
                .build());
        if (codec.dtsMode == SurroundDecoder::DtsMode::Hd) {
            // This is a configuration hint. FFmpeg detects the actual profile
            // from the access unit, including for clients omitting KEY_PROFILE.
            addParameter(DefineParam(mProfileLevel, C2_PARAMKEY_PROFILE_LEVEL)
                    .withDefault(new C2StreamProfileLevelInfo::input(
                            0u, C2Config::PROFILE_DTS_HD_HRA, C2Config::LEVEL_UNUSED))
                    .withFields({
                        C2F(mProfileLevel, profile).oneOf({
                            C2Config::PROFILE_DTS_HD_HRA, C2Config::PROFILE_DTS_HD_MA}),
                        C2F(mProfileLevel, level).oneOf({C2Config::LEVEL_UNUSED})})
                    .withSetter(ProfileLevelSetter)
                    .build());
        }
        addParameter(DefineParam(mBitrate, C2_PARAMKEY_BITRATE)
                .withDefault(new C2StreamBitrateInfo::input(0u, 192000))
                .withFields({C2F(mBitrate, value).inRange(codec.minBitrate, codec.maxBitrate)})
                .withSetter(Setter<decltype(*mBitrate)>::NonStrictValueWithNoDeps)
                .build());
        addParameter(DefineParam(mRate, C2_PARAMKEY_SAMPLE_RATE)
                .withDefault(new C2StreamSampleRateInfo::output(0u, 48000))
                .withFields({C2F(mRate, value).oneOf(codec.rates)})
                .withSetter(Setter<decltype(*mRate)>::StrictValueWithNoDeps)
                .build());
        addParameter(DefineParam(mChannels, C2_PARAMKEY_CHANNEL_COUNT)
                .withDefault(new C2StreamChannelCountInfo::output(0u, 2))
                .withFields({C2F(mChannels, value).inRange(1, codec.maxChannels)})
                .withSetter(Setter<decltype(*mChannels)>::StrictValueWithNoDeps)
                .build());
        addParameter(DefineParam(mEncoding, C2_PARAMKEY_PCM_ENCODING)
                .withConstValue(new C2StreamPcmEncodingInfo::output(0u, C2Config::PCM_16))
                .build());
    }

    // Clients configure the source channel count. Report our stereo downmix
    // before handing off the first PCM, including after a format change.
    c2_status_t updateOutput(uint32_t rate, C2FrameData& out) {
        {
            auto guard = lock();
            if (mRate->value == rate && mChannels->value == 2) return C2_OK;
        }
        C2StreamSampleRateInfo::output sampleRate(0u, rate);
        C2StreamChannelCountInfo::output channels(0u, 2);
        std::vector<std::unique_ptr<C2SettingResult>> failures;
        c2_status_t result = config({&sampleRate, &channels}, C2_MAY_BLOCK, &failures);
        if (result != C2_OK) return result;
        out.configUpdate.push_back(C2Param::Copy(sampleRate));
        out.configUpdate.push_back(C2Param::Copy(channels));
        return C2_OK;
    }

private:
    using ProfileParam = C2P<C2StreamProfileLevelInfo::input>;
    static C2R ProfileLevelSetter(bool, const ProfileParam& old, ProfileParam& me) {
        // C2R::plus appends failures but keeps the left-hand status. Start
        // with BadValue for each invalid field so config returns C2_BAD_VALUE.
        C2R result = C2R::Ok();
        if (!me.F(me.v.profile).supportsAtAll(me.v.profile)) {
            result = C2SettingResultBuilder::BadValue(me.F(me.v.profile));
            me.set().profile = old.v.profile;
        }
        if (!me.F(me.v.level).supportsAtAll(me.v.level)) {
            result = C2R(C2SettingResultBuilder::BadValue(me.F(me.v.level)))
                    .plus(std::move(result));
            me.set().level = old.v.level;
        }
        return result;
    }

    std::shared_ptr<C2StreamProfileLevelInfo::input> mProfileLevel;
    std::shared_ptr<C2StreamMaxBufferSizeInfo::input> mInputSize;
    std::shared_ptr<C2StreamBitrateInfo::input> mBitrate;
    std::shared_ptr<C2StreamSampleRateInfo::output> mRate;
    std::shared_ptr<C2StreamChannelCountInfo::output> mChannels;
    std::shared_ptr<C2StreamPcmEncodingInfo::output> mEncoding;
};

class SurroundComponent final : public SimpleC2Component {
public:
    SurroundComponent(const Codec& codec, const std::shared_ptr<SurroundInterface>& intf)
        : SimpleC2Component(std::make_shared<SimpleInterface<SurroundInterface>>(codec.name, 0, intf)),
          mInterface(intf), mDecoder(codec.id, codec.dtsMode) {}

private:
    c2_status_t onInit() override { return mDecoder.ready() ? C2_OK : C2_NO_INIT; }
    c2_status_t onStop() override { return onFlush_sm(); }
    void onReset() override { onFlush_sm(); }
    void onRelease() override { onFlush_sm(); }
    c2_status_t onFlush_sm() override {
        mDecoder.flush();
        mEos = false;
        return C2_OK;
    }
    c2_status_t drain(uint32_t mode, const std::shared_ptr<C2BlockPool>&) override {
        // All PCM was returned with its input work, including the final frame.
        return mode == DRAIN_CHAIN ? C2_OMITTED : C2_OK;
    }

    void process(const std::unique_ptr<C2Work>& work,
                 const std::shared_ptr<C2BlockPool>& pool) override {
        auto& out = work->worklets.front()->output;
        const auto& in = work->input;
        out.ordinal = in.ordinal;
        out.buffers.clear();
        out.flags = static_cast<C2FrameData::flags_t>(in.flags & C2FrameData::FLAG_END_OF_STREAM);
        work->workletsProcessed = 1u;
        work->result = C2_OK;
        if (mEos) {
            work->result = C2_BAD_VALUE;
            return;
        }
        mEos = out.flags != 0;
        // These syncframes are self-describing.
        if (in.buffers.empty() || (in.flags & C2FrameData::FLAG_CODEC_CONFIG)) return;
        if (in.buffers.size() != 1 || !in.buffers.front() ||
            in.buffers.front()->data().linearBlocks().size() != 1) {
            work->result = C2_BAD_VALUE;
            return;
        }
        C2ReadView input = in.buffers.front()->data().linearBlocks().front().map().get();
        if (input.error() != C2_OK) {
            work->result = input.error();
            return;
        }
        if (!input.capacity()) return;
        if (!mDecoder.decode(input.data(), input.capacity())) {
            work->result = C2_CORRUPTED;
            return;
        }

        if (mDecoder.pcm().empty()) return;
        out.ordinal.timestamp = mDecoder.outputTimestampUs(in.ordinal.timestamp.peekll());

        work->result = mInterface->updateOutput(mDecoder.sampleRate(), out);
        if (work->result != C2_OK) return;
        const auto& pcm = mDecoder.pcm();
        const size_t size = pcm.size() * sizeof(int16_t);
        std::shared_ptr<C2LinearBlock> block;
        work->result = pool->fetchLinearBlock(
                size, {C2MemoryUsage::CPU_READ, C2MemoryUsage::CPU_WRITE}, &block);
        if (work->result != C2_OK) return;
        C2WriteView output = block->map().get();
        if (output.error() != C2_OK || output.capacity() < size) {
            work->result = C2_CORRUPTED;
            return;
        }
        std::memcpy(output.data(), pcm.data(), size);
        out.buffers.push_back(createLinearBuffer(block, 0, size));
    }

    std::shared_ptr<SurroundInterface> mInterface;
    SurroundDecoder mDecoder;
    bool mEos = false;
};

}  // namespace

c2_status_t C2FFMPEGComponentStore::createComponent(
        C2String name, std::shared_ptr<C2Component>* component) {
    component->reset();
    for (const auto& codec : kCodecs) {
        if (name == codec.name) {
            *component = std::make_shared<SurroundComponent>(
                    codec, std::make_shared<SurroundInterface>(codec, mReflectorHelper));
            return C2_OK;
        }
    }
    return C2_NOT_FOUND;
}

c2_status_t C2FFMPEGComponentStore::createInterface(
        C2String name, std::shared_ptr<C2ComponentInterface>* interface) {
    interface->reset();
    for (const auto& codec : kCodecs) {
        if (name == codec.name) {
            *interface = std::make_shared<SimpleInterface<SurroundInterface>>(
                    codec.name, 0, std::make_shared<SurroundInterface>(codec, mReflectorHelper));
            return C2_OK;
        }
    }
    return C2_NOT_FOUND;
}

std::vector<std::shared_ptr<const C2Component::Traits>> C2FFMPEGComponentStore::listComponents() {
    std::vector<std::shared_ptr<const C2Component::Traits>> result;
    for (const auto& codec : kCodecs) {
        auto traits = std::make_shared<C2Component::Traits>();
        traits->name = codec.name;
        traits->domain = C2Component::DOMAIN_AUDIO;
        traits->kind = C2Component::KIND_DECODER;
        traits->mediaType = codec.mime;
        traits->rank = 0x200;
        result.push_back(traits);
    }
    return result;
}

}  // namespace android
