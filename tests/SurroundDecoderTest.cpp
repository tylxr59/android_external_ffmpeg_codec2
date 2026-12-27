// SPDX-License-Identifier: Apache-2.0
#include "SurroundDecoder.h"

#include <algorithm>
#include <cassert>
#include <fstream>
#include <iostream>
#include <iterator>

extern "C" {
#include <libavcodec/ac3_parser.h>
}

using android::SurroundDecoder;
using Bytes = std::vector<uint8_t>;

static Bytes readFile(const char* path) {
    std::ifstream file(path, std::ios::binary);
    assert(file);
    return Bytes(std::istreambuf_iterator<char>(file), {});
}

static Bytes readClip(const char* path, unsigned frames) {
    Bytes clip = readFile(path);
    // Some encoders append a padding frame on flush.
    size_t end = 0;
    for (unsigned i = 0; i < frames; ++i) {
        uint16_t length;
        uint8_t bsid;
        assert(end < clip.size());
        assert(av_ac3_parse_header(clip.data() + end, clip.size() - end, &bsid, &length) == 0);
        assert(length && length <= clip.size() - end);
        end += length;
    }
    clip.resize(end);
    return clip;
}

static void check(AVCodecID id, const Bytes& surround, const Bytes& stereo) {
    SurroundDecoder single(id), grouped(id);
    assert(single.ready() && grouped.ready());
    std::vector<int16_t> expected;
    for (size_t offset = 0; offset < surround.size();) {
        uint16_t length;
        uint8_t bsid;
        const auto* data = surround.data() + offset;
        assert(av_ac3_parse_header(data, surround.size() - offset, &bsid, &length) == 0);
        assert(length && length <= surround.size() - offset);
        assert(single.decode(data, length));
        assert(single.sampleRate() == 48000);
        expected.insert(expected.end(), single.pcm().begin(), single.pcm().end());
        offset += length;
    }
    assert(expected.size() == 4 * 1536 * 2);
    assert(std::any_of(expected.begin(), expected.end(), [](int16_t x) { return x > 100; }));
    assert(grouped.decode(surround.data(), surround.size()));
    assert(grouped.pcm() == expected);

    // A layout change at the same sample rate needs a fresh mixing matrix.
    assert(grouped.decode(stereo.data(), stereo.size()));
    assert(grouped.pcm().size() == 1536 * 2);
    grouped.flush();
    assert(grouped.pcm().empty());
    assert(!grouped.decode(nullptr, 0));
    assert(!grouped.decode(surround.data(), surround.size() - 1));
    Bytes oversized(SurroundDecoder::kMaxInputBytes + 1);
    assert(!grouped.decode(oversized.data(), oversized.size()));
    assert(!grouped.decode(oversized.data(), 128));
    assert(grouped.decode(surround.data(), surround.size()));
    assert(grouped.pcm().size() == expected.size());
    std::cout << avcodec_get_name(id) << " passed, " << expected.size() / 2
              << " stereo sample frames per grouped input\n";
}

static Bytes pack14(const Bytes& frame) {
    Bytes result;
    unsigned bits = 0, count = 0;
    for (uint8_t byte : frame) {
        bits = (bits << 8) | byte;
        count += 8;
        if (count >= 14) {
            count -= 14;
            unsigned word = (bits >> count) & 0x3fff;
            if (word & 0x2000) word |= 0xc000;
            result.push_back(word >> 8);
            result.push_back(word);
        }
    }
    if (count) {
        unsigned word = (bits << (14 - count)) & 0x3fff;
        result.push_back(word >> 8);
        result.push_back(word);
    }
    return result;
}

static void checkDts(const Bytes& surround, const Bytes& stereo) {
    SurroundDecoder single(AV_CODEC_ID_DTS), grouped(AV_CODEC_ID_DTS);
    assert(single.ready() && grouped.ready());
    const size_t bytes = surround.size() / 4;
    assert(bytes == 2012);
    const Bytes first(surround.begin(), surround.begin() + bytes);
    std::vector<int16_t> expected;
    for (size_t i = 0; i < 4; ++i) {
        assert(single.decode(surround.data() + i * bytes, bytes));
        assert(single.sampleRate() == 48000 && single.pcm().size() == 512 * 2);
        expected.insert(expected.end(), single.pcm().begin(), single.pcm().end());
    }
    assert(std::any_of(expected.begin(), expected.end(), [](int16_t x) { return x > 100; }));
    assert(grouped.decode(surround.data(), surround.size()));
    assert(grouped.pcm() == expected);
    SurroundDecoder hd(AV_CODEC_ID_DTS, SurroundDecoder::DtsMode::Hd);
    assert(hd.ready() && hd.decode(surround.data(), surround.size()));
    assert(hd.pcm().size() == expected.size());
    assert(hd.decode(stereo.data(), stereo.size()) && hd.sampleRate() == 44100);
    Bytes tooLarge(SurroundDecoder::inputLimit(SurroundDecoder::DtsMode::Hd) + 1);
    assert(!hd.decode(tooLarge.data(), tooLarge.size()));
    assert(grouped.decode(stereo.data(), stereo.size()));
    assert(grouped.sampleRate() == 44100 && grouped.pcm().size() == 2 * 512 * 2);
    for (auto frame : {first, pack14(first)}) {
        for (int endian = 0; endian < 2; ++endian) {
            SurroundDecoder decoder(AV_CODEC_ID_DTS);
            assert(decoder.decode(frame.data(), frame.size()));
            assert(decoder.pcm().size() == 512 * 2);
            assert(std::equal(decoder.pcm().begin(), decoder.pcm().end(), expected.begin()));
            for (size_t i = 0; i < frame.size(); i += 2) std::swap(frame[i], frame[i+1]);
        }
    }
    // Short and long EXSS size fields, both declaring 16 bytes to skip.
    for (bool wide : {false, true}) {
        Bytes ext(16);
        ext[0] = 0x64; ext[1] = 0x58; ext[2] = 0x20; ext[3] = 0x25;
        if (wide) ext[5] = 0x20;
        ext[wide ? 8 : 7] = 1;
        ext[wide ? 9 : 8] = 0xe0;
        assert(!grouped.decode(ext.data(), ext.size()));
        Bytes clip(first);
        clip.insert(clip.end(), ext.begin(), ext.end());
        assert(!hd.decode(clip.data(), clip.size() - 1));
        assert(hd.pcm().empty());
        assert(!grouped.decode(clip.data(), clip.size() - 1));
        assert(grouped.pcm().empty());
        clip.insert(clip.end(), first.begin(), first.end());
        assert(grouped.decode(clip.data(), clip.size()));
        assert(grouped.pcm().size() == 2 * 512 * 2);
    }
    for (size_t n = 0; n < bytes; ++n) assert(!grouped.decode(first.data(), n));
    assert(!grouped.decode(surround.data(), surround.size() - 1));
    assert(grouped.pcm().empty());
    assert(grouped.decode(surround.data(), surround.size()));
    assert(grouped.pcm().size() == expected.size());
    std::cout << "dts passed, 2048 stereo sample frames per grouped input\n";
}

static void checkTrueHd(const Bytes& clip, int rate) {
    SurroundDecoder single(AV_CODEC_ID_TRUEHD), grouped(AV_CODEC_ID_TRUEHD);
    assert(single.ready() && grouped.ready());
    std::vector<size_t> offsets{0};
    std::vector<int16_t> expected;
    const size_t samples = 2 * (rate / 1200);
    size_t restart = 0;
    for (size_t i = 0; i < 64; ++i) {
        const size_t pos = offsets.back();
        assert(pos + 8 <= clip.size());
        const auto* unit = clip.data() + pos;
        const size_t bytes = 2 * (((unit[0] & 15) << 8) | unit[1]);
        assert(bytes >= 8 && pos + bytes <= clip.size());
        if (i && !restart && unit[4] == 0xf8 && unit[5] == 0x72 &&
            unit[6] == 0x6f && unit[7] == 0xba) restart = i;
        assert(single.decode(unit, bytes));
        assert(single.sampleRate() == rate && single.pcm().size() == samples);
        expected.insert(expected.end(), single.pcm().begin(), single.pcm().end());
        offsets.push_back(pos + bytes);
    }
    assert(std::any_of(expected.begin(), expected.end(), [](int16_t x) { return x > 100; }));
    auto decode = [&](size_t first, size_t end) {
        return grouped.decode(clip.data() + offsets[first], offsets[end] - offsets[first]);
    };
    for (size_t i = 0; i < 64; i += 16) {
        assert(decode(i, i + 16));
        assert(grouped.outputTimestampUs(12345) == 12345);
        assert(grouped.pcm().size() == 16 * samples);
        assert(std::equal(grouped.pcm().begin(), grouped.pcm().end(), expected.begin() + i * samples));
    }

    // Seek into a run of minor units. Only the current group's skipped
    // units shift its presentation time, even after an empty work item.
    assert(restart >= 5 && restart + 13 < 64);
    grouped.flush();
    assert(decode(1, restart - 3) && grouped.pcm().empty());
    assert(decode(restart - 3, restart + 13));
    assert(grouped.outputTimestampUs(10000) == 12500);
    assert(grouped.outputTimestampUs(-2500) == 0);
    assert(grouped.outputTimestampUs(-3000) == -500);
    assert(grouped.outputTimestampUs(INT64_MAX - 2500) == INT64_MAX);
    assert(grouped.outputTimestampUs(INT64_MAX - 1) == INT64_MAX - 1);
    assert(grouped.pcm().size() == 13 * samples);
    assert(std::equal(grouped.pcm().begin(), grouped.pcm().end(),
                      expected.begin() + restart * samples));
    assert(decode(restart + 13, restart + 14));
    assert(grouped.outputTimestampUs(12345) == 12345);

    grouped.flush();
    assert(!grouped.decode(clip.data(), offsets[16] - 1));
    assert(grouped.pcm().empty());
    Bytes oversized(SurroundDecoder::kMaxInputBytes + 1);
    assert(!grouped.decode(oversized.data(), oversized.size()));
    Bytes invalid(8, 0);
    assert(!grouped.decode(invalid.data(), invalid.size()));
    Bytes tooMany(clip.begin(), clip.begin() + offsets[64]);
    tooMany.insert(tooMany.end(), clip.begin(), clip.begin() + offsets[1]);
    assert(!grouped.decode(tooMany.data(), tooMany.size()));
    assert(grouped.pcm().empty());
    assert(decode(0, 64) && grouped.pcm() == expected);
    std::cout << "truehd passed at " << rate << " Hz, single, grouped and seek\n";
}

static int expectedProfile = AV_PROFILE_DTS;
static unsigned checkedFrames;

namespace android {
void checkDecodedDtsProfile(int profile) {
    assert(profile == expectedProfile);
    ++checkedFrames;
}
}

static void checkHd(const Bytes& clip, const Bytes& reference, bool coreless) {
    SurroundDecoder hd(AV_CODEC_ID_DTS, SurroundDecoder::DtsMode::Hd);
    SurroundDecoder core(AV_CODEC_ID_DTS);
    assert(hd.ready() && clip.size() > 1);
    assert(!hd.decode(clip.data(), clip.size() - 1));
    assert(hd.pcm().empty());
    assert(hd.decode(clip.data(), clip.size()));
    const auto pcm = hd.pcm();
    assert(hd.sampleRate() == 48000 && pcm.size() == 3072 * 2);
    assert(reference.size() == pcm.size() * 2);
    int peak = 0;
    for (size_t i = 0; i < pcm.size(); ++i) {
        int16_t sample = reference[2 * i] | (reference[2 * i + 1] << 8);
        peak = std::max(peak, std::abs(pcm[i] - sample));
    }
    assert(peak <= 1);
    if (coreless) {
        assert(!core.decode(clip.data(), clip.size()));
    } else {
        assert(core.decode(clip.data(), clip.size()));
        assert(core.pcm().size() == pcm.size() && core.pcm() != pcm);
    }
    hd.flush();
    assert(hd.decode(clip.data(), clip.size()) && hd.pcm() == pcm);
    std::cout << "DTS-HD grouped input passed, peak PCM16 difference " << peak << "\n";
}

int main(int argc, char** argv) {
    assert(argc == 10 || argc == 18);
    for (int i = 10; i < argc; i += 2) {
        expectedProfile = i == 10 ? AV_PROFILE_DTS_HD_HRA : AV_PROFILE_DTS_HD_MA;
        checkedFrames = 0;
        checkHd(readFile(argv[i]), readFile(argv[i + 1]), i == 16);
        assert(checkedFrames > 0);
    }
    expectedProfile = AV_PROFILE_DTS;
    assert(!SurroundDecoder(AV_CODEC_ID_AAC).ready());
    for (int i = 0; i < 3; ++i) checkTrueHd(readFile(argv[7 + i]), 48000 << i);
    checkDts(readFile(argv[5]), readFile(argv[6]));
    check(AV_CODEC_ID_AC3, readClip(argv[1], 4), readClip(argv[2], 1));
    check(AV_CODEC_ID_EAC3, readClip(argv[3], 4), readClip(argv[4], 1));
}
