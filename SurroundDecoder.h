// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libswresample/swresample.h>
}

namespace android {

// One complete access unit in, one interleaved stereo PCM buffer out.
// A single access unit may contain multiple syncframes.
class SurroundDecoder {
public:
    static constexpr size_t kMaxInputBytes = 32768;

    explicit SurroundDecoder(AVCodecID id);
    ~SurroundDecoder();
    SurroundDecoder(const SurroundDecoder&) = delete;
    SurroundDecoder& operator=(const SurroundDecoder&) = delete;

    bool ready() const { return mContext != nullptr; }
    void flush();
    bool decode(const uint8_t* data, size_t size);
    const std::vector<int16_t>& pcm() const { return mPcm; }
    // A seek may leave only pre-sync TrueHD units and no output in this work.
    uint32_t timestampOffsetUs() const { return mTimestampOffsetUs; }
    int sampleRate() const { return mSampleRate; }

private:
    bool decodeTrueHd(const uint8_t* data, size_t size);
    bool decodeDts(const uint8_t* data, size_t size);
    bool decodePacket(const uint8_t* data, size_t size);
    bool appendFrame();

    AVCodecContext* mContext = nullptr;
    AVFrame* mFrame = nullptr;
    AVPacket* mPacket = nullptr;
    SwrContext* mConverter = nullptr;
    std::vector<int16_t> mPcm;
    int mSampleRate = 0;
    AVSampleFormat mFormat = AV_SAMPLE_FMT_NONE;
    bool mTrueHdSynced = false;
    uint32_t mTimestampOffsetUs = 0;
    uint64_t mChannelMask = 0;
};

}  // namespace android
