// SPDX-License-Identifier: Apache-2.0
#include "SurroundDecoder.h"

#include <cstring>

extern "C" {
#include <libavcodec/ac3_parser.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/opt.h>
}

namespace android {

SurroundDecoder::SurroundDecoder(AVCodecID id) {
    if (id != AV_CODEC_ID_AC3 && id != AV_CODEC_ID_EAC3 &&
        id != AV_CODEC_ID_DTS && id != AV_CODEC_ID_TRUEHD) return;
    const AVCodec* codec = avcodec_find_decoder(id);
    // This synchronous component cannot associate delayed frames with later work.
    if (!codec || (codec->capabilities & AV_CODEC_CAP_DELAY)) return;
    mFrame = av_frame_alloc();
    mPacket = av_packet_alloc();
    mContext = avcodec_alloc_context3(codec);
    if (!mFrame || !mPacket || !mContext ||
        (id == AV_CODEC_ID_DTS && av_opt_set_int(mContext->priv_data, "core_only", 1, 0) < 0) ||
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
    if (!ready() || !data || !size || size > kMaxInputBytes) return false;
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

bool SurroundDecoder::decodeDts(const uint8_t* data, size_t size) {
    // FFmpeg's DCA decoder consumes the whole packet after one core. Split
    // grouped syncframes at FSIZE (bits 46..59 of the unpacked header).
    while (size) {
        if (size < 10) return false;
        const uint32_t sync = AV_RB32(data);
        const bool packed = sync == 0x1fffe800 || sync == 0xff1f00e8;
        const bool le = sync == 0xfe7f0180 || sync == 0xff1f00e8;
        if (!packed && sync != 0x7ffe8001 && sync != 0xfe7f0180) return false;
        auto word = [data, le](size_t i) -> uint32_t {
            return le ? AV_RL16(data + 2 * i) : AV_RB16(data + 2 * i);
        };
        const uint32_t field = packed ? (word(3) << 4) | ((word(4) & 0x3fff) >> 10)
                                      : (word(2) << 12) | (word(3) >> 4);
        size_t bytes = (field & 0x3fff) + 1;
        if (bytes < 96) return false;
        // Fourteen payload bits per 16-bit word, including the last partial word.
        if (packed) bytes = 2 * ((bytes * 8 + 13) / 14);
        if (bytes > size || !decodePacket(data, bytes)) return false;
        data += bytes;
        size -= bytes;

        // A_DTS may carry an aligned extension after the core. Skip only a
        // complete EXSS of the declared length. Never decode HD extensions.
        const size_t pad = (4 - bytes % 4) % 4;
        if (size >= pad + 10 && AV_RB32(data + pad) == 0x64582025) {
            const uint8_t* ext = data + pad;
            const bool wide = ext[5] & 0x20;
            const size_t length = 1 + (wide ? (AV_RB32(ext + 6) >> 5) & 0xfffff
                                            : (AV_RB32(ext + 6) >> 13) & 0xffff);
            if (length < 10 || length > size - pad) return false;
            data += pad + length;
            size -= pad + length;
        }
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

bool SurroundDecoder::appendFrame() {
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
    const int maxChannels = (id == AV_CODEC_ID_EAC3 || id == AV_CODEC_ID_TRUEHD) ? 8 : 6;
    if (id == AV_CODEC_ID_TRUEHD) {
        if ((rate != 48000 && rate != 96000 && rate != 192000) ||
            (format != AV_SAMPLE_FMT_S16 && format != AV_SAMPLE_FMT_S32)) return false;
    } else if (format != AV_SAMPLE_FMT_FLTP ||
               (id == AV_CODEC_ID_DTS && rate != 44100 && rate != 48000)) {
        return false;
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
