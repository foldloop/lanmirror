package com.lmf.lanmirror.tv;

import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaCodecList;
import android.media.MediaFormat;
import android.os.Build;
import android.os.SystemClock;
import android.util.Log;
import android.view.Surface;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.TimeUnit;

final class VideoPlayer extends Thread implements AutoCloseable {
    interface Events {
        void requestKeyframe();
        void rendered(int width, int height);
        void failed(String message);
    }

    private final Surface surface;
    private final Events events;
    private final ArrayBlockingQueue<Wire> queue = new ArrayBlockingQueue<>(8);
    private final MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
    private Wire latestConfig;
    private boolean dropping;
    private volatile boolean closed;
    private AvcConfig config;
    private MediaCodec codec;
    private int failures;
    private boolean firstOutput;
    private long lastOutput;

    VideoPlayer(Surface surface, Events events) {
        super("TV-Video");
        this.surface = surface;
        this.events = events;
    }

    void offer(Wire frame) {
        if (frame.type == Wire.VIDEO_CONFIG) {
            latestConfig = frame;
            queue.clear();
            queue.offer(frame);
            dropping = false;
            return;
        }
        boolean key = (frame.flags & 1) != 0;
        if (dropping && !key) return;
        if (!queue.offer(frame)) {
            queue.clear();
            if (latestConfig != null) queue.offer(latestConfig);
            if (key) queue.offer(frame);
            else events.requestKeyframe();
            dropping = !key;
        } else {
            dropping = false;
        }
    }

    @Override public void run() {
        try {
            while (!closed) {
                Wire frame = codec == null ? queue.take() : queue.poll(8, TimeUnit.MILLISECONDS);
                try {
                    if (frame != null && frame.type == Wire.VIDEO_CONFIG) {
                        releaseCodec();
                        config = null;
                        config = new AvcConfig(frame.payload);
                    } else if (frame != null) {
                        decode(frame);
                    }
                    if (codec != null) drain();
                } catch (IOException | RuntimeException error) {
                    Log.w("TV-Video", "AVC decode failed", error);
                    releaseCodec();
                    events.requestKeyframe();
                    if (config == null || ++failures >= 3) {
                        events.failed(config == null ? "无法读取 H.264 视频配置" : "电视硬解失败，请降低手机画质后重试");
                        return;
                    }
                }
            }
        } catch (InterruptedException stopped) {
            interrupt();
        } finally {
            releaseCodec();
        }
    }

    private void startDecoder() throws IOException {
        String mime = MediaFormat.MIMETYPE_VIDEO_AVC;
        for (MediaCodecInfo decoder : new MediaCodecList(MediaCodecList.REGULAR_CODECS).getCodecInfos()) {
            if (decoder.isEncoder() || !decoder.isHardwareAccelerated() || decoder.isAlias()) continue;
            for (String type : decoder.getSupportedTypes()) {
                if (!mime.equalsIgnoreCase(type)) continue;
                try {
                    MediaFormat format = MediaFormat.createVideoFormat(mime, config.width, config.height);
                    format.setByteBuffer("csd-0", ByteBuffer.wrap(config.sps));
                    format.setByteBuffer("csd-1", ByteBuffer.wrap(config.pps));
                    format.setInteger(MediaFormat.KEY_PRIORITY, 0);
                    if (Build.VERSION.SDK_INT >= 30 && decoder.getCapabilitiesForType(type)
                            .isFeatureSupported(MediaCodecInfo.CodecCapabilities.FEATURE_LowLatency)) {
                        format.setInteger(MediaFormat.KEY_LOW_LATENCY, 1);
                    }
                    codec = MediaCodec.createByCodecName(decoder.getName());
                    codec.configure(format, surface, null, 0);
                    codec.start();
                    firstOutput = true;
                    lastOutput = SystemClock.elapsedRealtime();
                    return;
                } catch (IOException | RuntimeException error) {
                    Log.w("TV-Video", decoder.getName(), error);
                    releaseCodec();
                }
            }
        }
        throw new IOException("No usable AVC hardware decoder");
    }

    private void decode(Wire frame) throws IOException {
        boolean key = (frame.flags & 1) != 0;
        if (codec == null) {
            if (!key || config == null) {
                events.requestKeyframe();
                return;
            }
            startDecoder();
        }
        drain();
        int index = codec.dequeueInputBuffer(15000);
        if (index < 0) throw new IOException("AVC input stalled");
        ByteBuffer input = codec.getInputBuffer(index);
        if (input == null || input.capacity() < frame.payload.length) throw new IOException("AVC input too large");
        input.clear();
        input.put(frame.payload);
        codec.queueInputBuffer(index, 0, frame.payload.length, frame.timestamp,
                key ? MediaCodec.BUFFER_FLAG_KEY_FRAME : 0);
    }

    private void drain() throws IOException {
        int latest = -1;
        while (true) {
            int index = codec.dequeueOutputBuffer(info, 0);
            if (index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) continue;
            if (index < 0) break;
            if (latest >= 0) codec.releaseOutputBuffer(latest, false);
            latest = index;
        }
        if (latest >= 0) {
            codec.releaseOutputBuffer(latest, true);
            lastOutput = SystemClock.elapsedRealtime();
            failures = 0;
            if (firstOutput) events.rendered(config.width, config.height);
            firstOutput = false;
        } else if (firstOutput && SystemClock.elapsedRealtime() - lastOutput > 2500) {
            throw new IOException("No decoded picture");
        }
    }

    private void releaseCodec() {
        if (codec == null) return;
        try { codec.release(); } catch (RuntimeException ignored) { }
        codec = null;
    }

    @Override public void close() {
        closed = true;
        interrupt();
        try { join(500); } catch (InterruptedException cancelled) { Thread.currentThread().interrupt(); }
    }
}
