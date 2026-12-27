// SPDX-License-Identifier: Apache-2.0
#include "SurroundDecoder.h"

#include <cstring>

extern "C" {
#include <libavcodec/ac3_parser.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/opt.h>
}

namespace android {

SurroundDecoder::SurroundDecoder(AVCodecID id, DtsMode mode) : mDtsMode(mode) {
    if (mode == DtsMode::Hd && id != AV_CODEC_ID_DTS) return;
    if (id != AV_CODEC_ID_AC3 && id != AV_CODEC_ID_EAC3 &&
        id != AV_CODEC_ID_DTS && id != AV_CODEC_ID_TRUEHD) return;
    const AVCodec* codec = avcodec_find_decoder(id);
    // This synchronous component cannot associate delayed frames with later work.
    if (!codec || (codec->capabilities & AV_CODEC_CAP_DELAY)) return;
    mFrame = av_frame_alloc();
    mPacket = av_packet_alloc();
    mContext = avcodec_alloc_context3(codec);
    if (mContext && mode == DtsMode::Hd) {
        mContext->flags |= AV_CODEC_FLAG_BITEXACT;
        mContext->err_recognition |= AV_EF_EXPLODE;
    }
    if (!mFrame || !mPacket || !mContext ||
        (id == AV_CODEC_ID_DTS &&
         av_opt_set_int(mContext->priv_data, "core_only", mode == DtsMode::Core, 0) < 0) ||
        avcodec_open2(mContext, codec, nullptr) < 0) {
        avcodec_free_context(&mContext);
    }
}

SurroundDecoder::~SurroundDecoder() {
    swr_free(&mConverter);
    av_frame_free(&mFrame);
    av_packet_free(&mPacket);
    avcodec_free_context(&mContext);
}

void SurroundDecoder::flush() {
    if (mContext) avcodec_flush_buffers(mContext);
    if (mFrame) av_frame_unref(mFrame);
    swr_free(&mConverter);
    mPcm.clear();
    mSampleRate = 0;
    mTrueHdSynced = false;
    mTimestampOffsetUs = 0;
}

bool SurroundDecoder::decode(const uint8_t* data, size_t size) {
    mPcm.clear();
    mTimestampOffsetUs = 0;
    if (!ready() || !data || !size || size > inputLimit(mDtsMode)) return false;
    if (mContext->codec_id == AV_CODEC_ID_TRUEHD) {
        if (decodeTrueHd(data, size)) return true;
        flush();
        return false;
    }
    if (mContext->codec_id == AV_CODEC_ID_DTS) {
        if (decodeDts(data, size)) return true;
        flush();
        return false;
    }

    // Verify boundaries without separating dependent E-AC-3 substreams from
    // their parent. The decoder consumes each group from the same AVPacket.
    for (size_t offset = 0; offset < size;) {
        uint8_t bsid;
        uint16_t bytes;
        if (av_ac3_parse_header(data + offset, size - offset, &bsid, &bytes) < 0 ||
            bytes < 7 || bytes > size - offset ||
            (bsid > 10 && mContext->codec_id == AV_CODEC_ID_AC3)) {
            return false;
        }
        offset += bytes;
    }
    if (decodePacket(data, size)) return true;
    flush();
    return false;
}

bool SurroundDecoder::decodeTrueHd(const uint8_t* data, size_t size) {
    // Media3 batches 16 units. Each length includes its header, in 16-bit words.
    constexpr unsigned kMaxUnits = 64;
    unsigned skipped = 0;
    for (unsigned i = 0; size; ++i) {
        if (i == kMaxUnits || size < 6) return false;
        const size_t bytes = 2 * (AV_RB16(data) & 0xfff);
        if (bytes < 6 || bytes > size) return false;

        // After a flush FFmpeg needs the next major sync to restore parameters.
        // Only skip leading units. Once synced, require PCM for every unit.
        if (!mTrueHdSynced && (bytes < 8 || AV_RB32(data + 4) != 0xf8726fba)) {
            ++skipped;
        } else {
            if (!decodePacket(data, bytes)) return false;
            mTrueHdSynced = true;
        }
        data += bytes;
        size -= bytes;
    }
    // 40 samples at 48 kHz, 80 at 96 kHz or 160 at 192 kHz. Each work
    // carries its own timestamp, so only account for skips within this group.
    if (!mPcm.empty()) mTimestampOffsetUs = (skipped * 1000000u + 600) / 1200;
    return true;
}

// FSIZE occupies bits 46..59 of the unpacked DTS core header.
static size_t coreSize(const uint8_t* data, size_t size) {
    if (size < 10) return 0;
    const uint32_t sync = AV_RB32(data);
    const bool packed = sync == 0x1fffe800 || sync == 0xff1f00e8;
    const bool le = sync == 0xfe7f0180 || sync == 0xff1f00e8;
    if (!packed && sync != 0x7ffe8001 && sync != 0xfe7f0180) return 0;
    auto word = [data, le](size_t i) -> uint32_t {
        return le ? AV_RL16(data + 2 * i) : AV_RB16(data + 2 * i);
    };
    const uint32_t field = packed ? (word(3) << 4) | ((word(4) & 0x3fff) >> 10)
                                  : (word(2) << 12) | (word(3) >> 4);
    size_t bytes = (field & 0x3fff) + 1;
    if (bytes < 96) return 0;
    // Fourteen payload bits per 16-bit word, including the last partial word.
    if (packed) bytes = 2 * ((bytes * 8 + 13) / 14);
    return bytes;
}

bool SurroundDecoder::decodeDts(const uint8_t* data, size_t size) {
    constexpr uint32_t kExss = 0x64582025;
    const bool hd = mDtsMode == DtsMode::Hd;
    while (size) {
        if (size < 10) return false;
        const bool coreless = AV_RB32(data) == kExss;
        const size_t core = coreless ? 0 : coreSize(data, size);
        if (coreless ? !hd : (!core || core > size)) return false;

        // A core and its aligned EXSS form one DCA packet. FFmpeg consumes
        // the entire packet, so never include the next independent frame.
        size_t bytes = core;
        const size_t offset = (core + 3) & ~size_t(3);
        if (size >= offset + 10 && AV_RB32(data + offset) == kExss) {
            const uint8_t* ext = data + offset;
            const bool wide = ext[5] & 0x20;
            const size_t length = 1 + (wide ? (AV_RB32(ext + 6) >> 5) & 0xfffff
                                            : (AV_RB32(ext + 6) >> 13) & 0xffff);
            if (length < 10 || length > size - offset) return false;
            bytes = offset + length;
        }
        if (!decodePacket(data, hd ? bytes : core)) return false;
        data += bytes;
        size -= bytes;
    }
    return true;
}

bool SurroundDecoder::decodePacket(const uint8_t* data, size_t size) {
    // FFmpeg requires zero padding past the input. A C2 mapping may end exactly
    // at the last byte of the packet.
    if (av_new_packet(mPacket, size) < 0) return false;
    std::memcpy(mPacket->data, data, size);
    const size_t before = mPcm.size();
    int result = avcodec_send_packet(mContext, mPacket);
    av_packet_unref(mPacket);
    if (result >= 0) {
        while ((result = avcodec_receive_frame(mContext, mFrame)) == 0) {
            if (!appendFrame()) break;
        }
        if (result == AVERROR(EAGAIN) && mPcm.size() > before) return true;
    }
    return false;
}

#ifdef SURROUND_HOST_TEST
void checkDecodedDtsProfile(int profile);
#endif

bool SurroundDecoder::appendFrame() {
#ifdef SURROUND_HOST_TEST
    if (mDtsMode == DtsMode::Hd) checkDecodedDtsProfile(mContext->profile);
#endif
    // Bound expansion even for many small, low-bitrate frames in one input.
    constexpr size_t kMaxSamplesPerChannel = 32 * 1536;
    const int rate = mFrame->sample_rate;
    const int count = mFrame->nb_samples;
    if (mFrame->decode_error_flags || count <= 0 || rate <= 0 ||
        mPcm.size() / 2 + count > kMaxSamplesPerChannel ||
        (!mPcm.empty() && mSampleRate != rate)) return false;

    // This only changes layout and sample format. No rate conversion or
    // delayed samples are allowed, including on the last packet before EOS.
    AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
    const auto format = static_cast<AVSampleFormat>(mFrame->format);
    const auto id = mContext->codec_id;
    const bool hd = mDtsMode == DtsMode::Hd;
    const int maxChannels = (hd || id == AV_CODEC_ID_EAC3 || id == AV_CODEC_ID_TRUEHD) ? 8 : 6;
    if (id == AV_CODEC_ID_TRUEHD) {
        if ((rate != 48000 && rate != 96000 && rate != 192000) ||
            (format != AV_SAMPLE_FMT_S16 && format != AV_SAMPLE_FMT_S32)) return false;
    } else {
        if (id == AV_CODEC_ID_DTS && rate != 44100 && rate != 48000 &&
            !(hd && (rate == 88200 || rate == 96000 || rate == 176400 || rate == 192000))) return false;
        if (format != AV_SAMPLE_FMT_FLTP &&
            !(hd && (format == AV_SAMPLE_FMT_S16P || format == AV_SAMPLE_FMT_S32P))) return false;
    }
    if (mFrame->ch_layout.nb_channels > maxChannels ||
        mFrame->ch_layout.order != AV_CHANNEL_ORDER_NATIVE) return false;
    if (!mConverter || mSampleRate != rate || mFormat != format ||
        mChannelMask != mFrame->ch_layout.u.mask) {
        swr_free(&mConverter);
        if (swr_alloc_set_opts2(&mConverter, &stereo, AV_SAMPLE_FMT_S16, rate,
                &mFrame->ch_layout, format,
                rate, 0, nullptr) < 0 || swr_init(mConverter) < 0) return false;
        mFormat = format;
        mSampleRate = rate;
        mChannelMask = mFrame->ch_layout.u.mask;
    }
    const size_t start = mPcm.size();
    mPcm.resize(start + 2 * count);
    uint8_t* out = reinterpret_cast<uint8_t*>(mPcm.data() + start);
    return swr_convert(mConverter, &out, count, mFrame->extended_data, count) == count;
}

}  // namespace android
