package com.lmf.lanmirror.tv;

import android.content.SharedPreferences;
import android.os.SystemClock;
import android.view.Surface;
import org.json.JSONException;
import org.json.JSONObject;
import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.Executors;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.TimeUnit;

final class TvClient extends Thread {
    interface Listener {
        void status(String message);
        void video(int width, int height);
        void ended(String message, boolean pairAgain);
    }

    private final String host;
    private final int port;
    private final SharedPreferences preferences;
    private final Surface surface;
    private final Listener listener;
    private String code;
    private boolean paired;
    private volatile boolean stopped;
    private volatile Connection current;

    TvClient(String host, int port, String code, SharedPreferences preferences, Surface surface, Listener listener) {
        super("TV-Receive");
        this.host = host;
        this.port = port;
        this.code = code;
        this.preferences = preferences;
        this.surface = surface;
        this.listener = listener;
    }

    static String tokenKey(String host, int port) {
        return "token:" + host + ":" + port;
    }

    void disconnect() {
        stopped = true;
        interrupt();
        Connection connection = current;
        if (connection != null) connection.closeSocket();
    }

    void control(JSONObject action) {
        Connection connection = current;
        if (connection != null && connection.ready) {
            connection.send(Wire.CONTROL, action.toString().getBytes(StandardCharsets.UTF_8));
        }
    }

    @Override public void run() {
        int delay = 1;
        while (!stopped) {
            Connection connection = new Connection();
            current = connection;
            try (Connection session = connection) {
                if (stopped) return;
                listener.status("正在连接 " + host + " …");
                session.receive();
            } catch (JSONException error) {
                listener.ended("手机返回了无效的配对信息", false);
                return;
            } catch (IOException error) {
                if (stopped) return;
                if (connection.decoderError != null) {
                    listener.ended(connection.decoderError, false);
                    return;
                }
                if (!paired) {
                    listener.ended("无法连接，请检查手机投屏状态和地址", false);
                    return;
                }
                if (connection.ready) delay = 1;
                listener.status("连接中断，" + delay + " 秒后重试  ·  返回取消");
                try { Thread.sleep(delay * 1000L); }
                catch (InterruptedException cancelled) { return; }
                delay = Math.min(4, delay * 2);
                continue;
            } finally {
                current = null;
            }
            return;
        }
    }

    private final class Connection implements AutoCloseable, VideoPlayer.Events {
        final Socket socket = new Socket();
        final ScheduledExecutorService writer = Executors.newSingleThreadScheduledExecutor();
        final AudioPlayer audio = new AudioPlayer();
        final VideoPlayer video = new VideoPlayer(surface, this);
        DataOutputStream output;
        volatile boolean ready;
        volatile String decoderError;
        private long lastRequest = -1000;

        void receive() throws IOException, JSONException {
            socket.setTcpNoDelay(true);
            socket.setReceiveBufferSize(65536);
            socket.setSendBufferSize(32768);
            socket.connect(new InetSocketAddress(host, port), 4000);
            socket.setSoTimeout(10000);
            DataInputStream input = new DataInputStream(new BufferedInputStream(socket.getInputStream()));
            output = new DataOutputStream(new BufferedOutputStream(socket.getOutputStream()));
            String key = tokenKey(host, port);
            boolean useToken = code.isEmpty();
            JSONObject hello = new JSONObject().put("version", 1).put("name", "Android TV");
            hello.put(useToken ? "token" : "code", useToken ? preferences.getString(key, "") : code);
            Wire.send(output, Wire.HELLO, hello.toString().getBytes(StandardCharsets.UTF_8));
            Wire response = new Wire(input);
            if (response.type != Wire.HELLO_OK && response.type != Wire.ERROR) throw new IOException();
            JSONObject info = new JSONObject(new String(response.payload, StandardCharsets.UTF_8));
            if (response.type == Wire.ERROR) {
                String message = info.optString("message");
                if ("busy".equals(message)) {
                    if (paired) throw new IOException("busy");
                    listener.ended("手机已连接其他客户端，请先断开", false);
                } else {
                    if (useToken) preferences.edit().remove(key).apply();
                    listener.ended(useToken ? "配对已失效，请重新输入配对码" : "配对码错误，请重新输入", true);
                }
                return;
            }
            if (!"h264".equals(info.optString("codec"))) {
                listener.ended("手机未提供 H.264 视频", false);
                return;
            }
            String token = info.optString("token");
            if (!token.isEmpty()) {
                preferences.edit().putString(key, token).putString("lastHost", host).apply();
                code = "";
            }
            paired = true;
            ready = true;
            listener.status("已连接，等待手机画面 …");
            socket.setSoTimeout(6000);
            writer.scheduleAtFixedRate(() -> write(Wire.PING,
                    ByteBuffer.allocate(8).putLong(System.nanoTime() / 1000).array()), 1, 1, TimeUnit.SECONDS);
            video.start();
            while (!stopped) {
                Wire frame = new Wire(input);
                switch (frame.type) {
                    case Wire.VIDEO_CONFIG:
                    case Wire.VIDEO_FRAME: video.offer(frame); break;
                    case Wire.AUDIO_FRAME: audio.play(frame.payload); break;
                    case Wire.PONG: break;
                    case Wire.ERROR: throw new IOException("手机已断开");
                    default: throw new IOException("未知帧类型");
                }
            }
        }

        void send(int type, byte[] payload) {
            try { writer.execute(() -> write(type, payload)); }
            catch (RejectedExecutionException closed) { }
        }

        private void write(int type, byte[] payload) {
            try { Wire.send(output, type, payload); }
            catch (IOException error) { closeSocket(); }
        }

        @Override public synchronized void requestKeyframe() {
            long now = SystemClock.elapsedRealtime();
            if (now - lastRequest < 500) return;
            lastRequest = now;
            send(Wire.REQUEST_KEYFRAME, new byte[0]);
        }

        @Override public void rendered(int width, int height) {
            if (ready && !socket.isClosed()) listener.video(width, height);
        }

        @Override public void failed(String message) {
            decoderError = message;
            closeSocket();
        }

        void closeSocket() {
            try { socket.close(); } catch (IOException ignored) { }
        }

        @Override public void close() {
            closeSocket();
            writer.shutdownNow();
            audio.close();
            video.close();
        }
    }
}
