package com.lmf.lanmirror.tv;

final class AvcConfig {
    final byte[] sps, pps;
    final int width, height;

    AvcConfig(byte[] annexB) {
        sps = parameterSet(annexB, 7);
        pps = parameterSet(annexB, 8);
        Bits bits = new Bits(sps);
        int profile = bits.read(8);
        bits.read(16);
        bits.ue();
        int chroma = 1;
        switch (profile) {
            case 44: case 83: case 86: case 100: case 110: case 118: case 122:
            case 128: case 134: case 135: case 138: case 139: case 244:
                chroma = bits.ue();
                if (chroma > 3) throw new IllegalArgumentException("Invalid chroma format");
                boolean separate = chroma == 3 && bits.read(1) != 0;
                bits.ue();
                bits.ue();
                bits.read(1);
                if (bits.read(1) != 0) {
                    int count = chroma == 3 ? 12 : 8;
                    for (int index = 0; index < count; index++) {
                        if (bits.read(1) != 0) bits.skipScalingList(index < 6 ? 16 : 64);
                    }
                }
                if (separate) chroma = 0;
        }
        bits.ue();
        int order = bits.ue();
        if (order == 0) bits.ue();
        if (order == 1) {
            bits.read(1);
            bits.ue();
            bits.ue();
            int cycle = bits.ue();
            if (cycle > 255) throw new IllegalArgumentException("Invalid POC cycle");
            for (int index = 0; index < cycle; index++) bits.ue();
        }
        bits.ue();
        bits.read(1);
        int columns = bits.ue() + 1, rows = bits.ue() + 1;
        int fields = 2 - bits.read(1);
        if (fields == 2) bits.read(1);
        bits.read(1);
        int cropX = 0, cropY = 0;
        if (bits.read(1) != 0) {
            cropX = (bits.ue() + bits.ue()) * (chroma == 1 || chroma == 2 ? 2 : 1);
            cropY = (bits.ue() + bits.ue()) * (chroma == 1 ? 2 : 1) * fields;
        }
        width = columns * 16 - cropX;
        height = rows * 16 * fields - cropY;
        if (width <= 0 || height <= 0 || columns > 512 || rows * fields > 512) {
            throw new IllegalArgumentException("Invalid video size");
        }
    }

    private static byte[] parameterSet(byte[] data, int type) {
        int start = -1, zeros = 0;
        for (int offset = 0; offset < data.length; offset++) {
            if (data[offset] == 0) {
                zeros++;
                continue;
            }
            if (zeros >= 2 && data[offset] == 1) {
                if (start >= 0) return withPrefix(data, start, offset - zeros);
                if (offset + 1 < data.length && (data[offset + 1] & 31) == type) start = offset + 1;
            }
            zeros = 0;
        }
        if (start < 0) throw new IllegalArgumentException("Missing AVC parameter set");
        return withPrefix(data, start, data.length);
    }

    private static byte[] withPrefix(byte[] data, int start, int end) {
        byte[] result = new byte[4 + end - start];
        result[3] = 1;
        System.arraycopy(data, start, result, 4, end - start);
        return result;
    }

    private static final class Bits {
        final byte[] rbsp;
        int length, position;

        Bits(byte[] sps) {
            rbsp = new byte[sps.length];
            for (int index = 5; index < sps.length; index++) {
                if (sps[index] == 3 && sps[index - 1] == 0 && sps[index - 2] == 0) continue;
                rbsp[length++] = sps[index];
            }
        }

        int read(int count) {
            if (position + count > length * 8) throw new IllegalArgumentException("Truncated SPS");
            int value = 0;
            while (count-- > 0) {
                value = (value << 1) | ((rbsp[position / 8] >> (7 - position % 8)) & 1);
                position++;
            }
            return value;
        }

        int ue() {
            int zeros = 0;
            while (read(1) == 0) {
                if (++zeros > 20) throw new IllegalArgumentException("Invalid Exp-Golomb code");
            }
            return (1 << zeros) - 1 + read(zeros);
        }

        void skipScalingList(int size) {
            int scale = 8;
            for (int index = 0; index < size && scale != 0; index++) {
                int code = ue();
                int delta = (code & 1) == 0 ? -code / 2 : (code + 1) / 2;
                scale = (scale + delta) & 255;
            }
        }
    }
}
