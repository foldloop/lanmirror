package com.lmf.lanmirror.tv;

import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioTrack;
import android.util.Log;

final class AudioPlayer implements AutoCloseable {
    private static final int RATE = 48000, FRAME_BYTES = 4, MAX_FRAMES = RATE / 10;
    private AudioTrack track;
    private int written;
    private boolean disabled;

    private void start() {
        int channels = AudioFormat.CHANNEL_OUT_STEREO;
        int encoding = AudioFormat.ENCODING_PCM_16BIT;
        int min = AudioTrack.getMinBufferSize(RATE, channels, encoding);
        track = new AudioTrack.Builder()
                .setAudioAttributes(new AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_MEDIA).build())
                .setAudioFormat(new AudioFormat.Builder().setSampleRate(RATE).setEncoding(encoding)
                        .setChannelMask(channels).build())
                .setTransferMode(AudioTrack.MODE_STREAM)
                .setBufferSizeInBytes(Math.max(min, MAX_FRAMES * FRAME_BYTES))
                .setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY).build();
        track.play();
    }

    void play(byte[] data) {
        if (disabled || data.length == 0 || data.length % FRAME_BYTES != 0) return;
        try {
            if (track == null) start();
            int size = Math.min(data.length, MAX_FRAMES * FRAME_BYTES);
            int pending = written - track.getPlaybackHeadPosition();
            if (pending + size / FRAME_BYTES > MAX_FRAMES) {
                track.pause();
                track.flush();
                written = 0;
                track.play();
            }
            int count = track.write(data, data.length - size, size, AudioTrack.WRITE_NON_BLOCKING);
            if (count < 0) throw new IllegalStateException("AudioTrack error " + count);
            written += count / FRAME_BYTES;
        } catch (RuntimeException error) {
            Log.w("TV-Audio", "Continuing without audio", error);
            disabled = true;
            close();
        }
    }

    @Override public void close() {
        if (track != null) {
            try { track.release(); } catch (RuntimeException ignored) { }
            track = null;
        }
    }
}
