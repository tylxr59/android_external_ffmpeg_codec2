// SPDX-License-Identifier: Apache-2.0
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaCodecInfo.CodecCapabilities;
import android.media.MediaCodecInfo.CodecProfileLevel;
import android.media.MediaCodecList;
import android.media.MediaFormat;
import java.util.Arrays;
import java.util.HashSet;
import java.util.Set;

/** Run with app_process on the SM-P613. No arguments reports the baseline. */
public final class HdDiscovery {
    static final String HD = "audio/vnd.dts.hd";
    static final String CORE = "audio/vnd.dts";
    static final String NAME = "c2.ffmpeg.dts.hd.decoder";
    static final int HRA = CodecProfileLevel.DTS_HDProfileHRA;
    static final int MA = CodecProfileLevel.DTS_HDProfileMA;
    static final int LBR = CodecProfileLevel.DTS_HDProfileLBR;
    static final MediaCodecList regular = new MediaCodecList(MediaCodecList.REGULAR_CODECS);
    static int failures;

    static void check(boolean pass, String detail) {
        if (!pass) {
            System.out.println("MISMATCH " + detail);
            failures++;
        }
    }

    static void inventory(MediaCodecList list) {
        boolean found = false;
        for (MediaCodecInfo info : list.getCodecInfos()) {
            if (info.isEncoder()) continue;
            for (String mime : info.getSupportedTypes()) {
                if (!mime.startsWith("audio/") && !mime.equals("video/avc")) continue;
                CodecCapabilities caps = info.getCapabilitiesForType(mime);
                System.out.printf("%s canonical=%s alias=%s %s vendor=%s sw=%s hw=%s%n",
                        info.getName(), info.getCanonicalName(), info.isAlias(), mime,
                        info.isVendor(), info.isSoftwareOnly(), info.isHardwareAccelerated());
                if (caps.getAudioCapabilities() != null) {
                    MediaCodecInfo.AudioCapabilities a = caps.getAudioCapabilities();
                    System.out.println("channels=" + a.getMaxInputChannelCount() + " rates="
                            + Arrays.toString(a.getSupportedSampleRateRanges())
                            + " bitrate=" + a.getBitrateRange());
                }
                Set<Integer> profiles = new HashSet<>();
                for (CodecProfileLevel pl : caps.profileLevels) {
                    System.out.println("profile=" + pl.profile + " level=" + pl.level);
                    profiles.add(pl.profile);
                    if (NAME.equals(info.getName())) check(pl.level == 0, "HD level");
                }
                if (NAME.equals(info.getName()) && HD.equals(mime)) {
                    found = true;
                    check(caps.profileLevels.length == 2 && profiles.contains(HRA)
                            && profiles.contains(MA), "HD profile set");
                }
            }
        }
        check(found, "missing HD entry");
    }

    static void query(String mime, int rate, int channels, int profile, int bitrate,
                      String expected) {
        MediaFormat f = new MediaFormat();
        f.setString(MediaFormat.KEY_MIME, mime);
        if (rate > 0) f.setInteger(MediaFormat.KEY_SAMPLE_RATE, rate);
        if (channels > 0) f.setInteger(MediaFormat.KEY_CHANNEL_COUNT, channels);
        if (profile > 0) f.setInteger(MediaFormat.KEY_PROFILE, profile);
        if (bitrate > 0) f.setInteger(MediaFormat.KEY_BIT_RATE, bitrate);
        String selected = regular.findDecoderForFormat(f);
        System.out.println(f + " selected=" + selected);
        for (MediaCodecInfo info : regular.getCodecInfos()) {
            if (info.isEncoder() || !Arrays.asList(info.getSupportedTypes()).contains(mime)) continue;
            boolean supported = info.getCapabilitiesForType(mime).isFormatSupported(f);
            System.out.println(info.getName() + " supported=" + supported);
            if (info.getName().startsWith("c2.ffmpeg.dts")) {
                check(supported == info.getName().equals(expected), "DTS capability " + f);
            }
        }
        if (expected == null) {
            check(selected == null || !selected.startsWith("c2.ffmpeg.dts"), "negative " + f);
            return;
        }
        check(expected.equals(selected), "selection " + f);
        if (!HD.equals(mime) || channels == 0 || selected == null) return;
        MediaCodec codec = null;
        try {
            codec = MediaCodec.createByCodecName(selected);
            codec.configure(f, null, null, 0);
            codec.start();
            MediaFormat input = codec.getInputFormat();
            System.out.println(codec.getName() + " input=" + input);
            if (profile > 0) check(input.getInteger(MediaFormat.KEY_PROFILE, -1) == profile,
                    "profile readback " + f);
        } catch (Exception ex) {
            check(false, "configure " + ex);
        } finally {
            if (codec != null) codec.release();
        }
    }

    public static void main(String[] args) {
        System.out.println("REGULAR");
        inventory(regular);
        System.out.println("ALL");
        inventory(new MediaCodecList(MediaCodecList.ALL_CODECS));
        query(HD, 0, 0, 0, 0, NAME);
        for (int n : new int[]{6, 8}) {
            for (int profile : new int[]{0, HRA, MA}) query(HD, 48000, n, profile, 0, NAME);
        }
        for (int bad : new int[]{LBR, 128}) query(HD, 48000, 6, bad, 0, null);
        query(HD, 48000, 9, MA, 0, null);
        query(HD, 32000, 6, MA, 0, null);
        for (int b : new int[]{95999, 24500001}) query(HD, 48000, 6, MA, b, null);
        for (int n : new int[]{2, 6}) query(CORE, 48000, n, 0, 0, "c2.ffmpeg.dts.decoder");
        query(CORE, 48000, 6, MA, 0, null);
        query("audio/vnd.dts.uhd", 48000, 6, 0, 0, null);
        query("audio/vnd.dolby.mlp", 48000, 8, 0, 0, "c2.ffmpeg.truehd.decoder");
        query("audio/true-hd", 48000, 8, 0, 0, "c2.ffmpeg.truehd.media3.decoder");
        query("audio/ac3", 48000, 6, 0, 0, "c2.ffmpeg.ac3.decoder");
        query("audio/eac3", 48000, 6, 0, 0, "c2.ffmpeg.eac3.decoder");
        for (String mime : new String[]{"audio/mp4a-latm", "video/avc"}) {
            MediaFormat f = mime.startsWith("video") ? MediaFormat.createVideoFormat(mime,1280,720)
                    : MediaFormat.createAudioFormat(mime,48000,2);
            String name = regular.findDecoderForFormat(f);
            System.out.println(mime + " selected=" + name);
            check(name != null && !name.startsWith("c2.ffmpeg."), mime);
        }
        System.out.println("mismatches=" + failures);
        if (args.length > 0 && "--strict".equals(args[0]) && failures > 0) {
            throw new AssertionError("discovery failures");
        }
    }
}
